#include "text_editor.h"
#include <cstring>
#include <algorithm>

// --- Text buffer ---
static char textBuffer[TEXT_BUFFER_SIZE];
static size_t textLength = 0;
static int cursorPosition = 0;

// --- Selection + clipboard ---
// selectionAnchor < 0 means no selection. When >= 0, the selection is the range
// between it and cursorPosition (empty if they coincide). The clipboard is a
// separate buffer that persists across notes (never cleared on load/clear).
static int selectionAnchor = -1;
static char clipboard[TEXT_BUFFER_SIZE];
static size_t clipboardLen = 0;

// Set when a newline is inserted; consumed by the autosave (paragraph-break flush).
static bool paragraphBreakPending = false;

// --- File metadata ---
static char currentFile[MAX_FILENAME_LEN] = "";
static char currentTitle[MAX_TITLE_LEN] = "Untitled";
static bool unsavedChanges = false;
static bool noteFull = false;  // last insert did not fit; cleared by any edit or load

// --- Line management ---
static uint16_t linePositions[MAX_LINES];  // Index into textBuffer for start of each line
static int lineCount = 0;
static int cursorLine = 0;
static int cursorCol = 0;
static int viewportStartLine = 0;
static int wrapWidthPx = 460;
static int wrapFontKey = 0;
static int (*glyphAdvance)(uint32_t cp) = nullptr;
static int16_t asciiAdvance[128];  // per-font table: keeps a full re-wrap cheap per keystroke
static int storedVisibleLines = 20;  // Updated by renderer each frame
static bool lineBreaksDirty = true;  // Only recompute line breaks when buffer/wrap changes

// Forward declaration
static void ensureCursorVisible(int visibleLines);

static bool isUtf8ContinuationByte(unsigned char c) {
  return (c & 0xC0) == 0x80;
}

static int utf8CharLenAt(int pos) {
  if (pos < 0 || pos >= (int)textLength) return 0;
  unsigned char c = static_cast<unsigned char>(textBuffer[pos]);
  int len = 1;
  if (c < 0x80) len = 1;
  else if ((c >> 5) == 0x6) len = 2;
  else if ((c >> 4) == 0xE) len = 3;
  else if ((c >> 3) == 0x1E) len = 4;
  if (pos + len > (int)textLength) return 1;
  return len;
}

static int utf8NextPos(int pos) {
  if (pos >= (int)textLength) return (int)textLength;
  int next = pos + utf8CharLenAt(pos);
  return std::min(next, (int)textLength);
}

static int utf8PrevPos(int pos) {
  if (pos <= 0) return 0;
  pos--;
  while (pos > 0 && isUtf8ContinuationByte(static_cast<unsigned char>(textBuffer[pos]))) {
    pos--;
  }
  return pos;
}

static int utf8CountChars(int start, int end) {
  start = std::max(0, start);
  end = std::min(end, (int)textLength);
  int count = 0;
  for (int i = start; i < end; i = utf8NextPos(i)) {
    count++;
  }
  return count;
}

// Pixel advance of the character at pos (len = its UTF-8 length).
static int advanceAt(int pos, int len) {
  const unsigned char* s = reinterpret_cast<const unsigned char*>(textBuffer) + pos;
  if (s[0] < 0x80) return asciiAdvance[s[0]];
  uint32_t cp = s[0];
  if (len > 1) {
    cp &= 0x7F >> len;
    for (int k = 1; k < len; k++) cp = (cp << 6) | (s[k] & 0x3F);
  }
  return glyphAdvance ? glyphAdvance(cp) : 0;
}

// Last caret position that still belongs to this line. The next line's start is
// never it (a caret there renders on the next line), so step back one character:
// over the newline, over a wrap's trailing space, or before the last glyph of a
// mid-word wrap.
static int lineContentEnd(int lineIndex) {
  if (lineIndex + 1 >= lineCount) return (int)textLength;
  int lineEnd = linePositions[lineIndex + 1];
  return lineEnd > linePositions[lineIndex] ? utf8PrevPos(lineEnd) : lineEnd;
}

static int byteOffsetForColumn(int lineStart, int lineEnd, int col) {
  int pos = lineStart;
  for (int i = 0; i < col && pos < lineEnd; i++) {
    pos = utf8NextPos(pos);
  }
  return std::min(pos, lineEnd);
}

static void deleteByteRange(int start, int end) {
  if (start < 0 || end <= start || start >= (int)textLength) return;
  end = std::min(end, (int)textLength);

  memmove(textBuffer + start, textBuffer + end, textLength - end);
  textLength -= (end - start);
  cursorPosition = start;
  selectionAnchor = -1;  // any edit ends the selection, else an empty one goes stale
  textBuffer[textLength] = '\0';
  unsavedChanges = true;
  noteFull = false;
  lineBreaksDirty = true;

  editorRecalculateLines();
  ensureCursorVisible(storedVisibleLines);
}

// Recalculate line breaks (word wrap) and cursor position.
// The O(textLength) line break loop only runs when the buffer or charsPerLine changed.
// Cursor line/col is always recomputed (cheap O(cursorLine) with early exit).
void editorRecalculateLines() {
  if (lineBreaksDirty) {
    lineCount = 0;
    linePositions[0] = 0;
    lineCount = 1;

    int lineW = 0;
    int lastSpace = -1;

    for (int i = 0; i < (int)textLength && lineCount < MAX_LINES;) {
      if (textBuffer[i] == '\n') {
        // Hard line break
        linePositions[lineCount++] = i + 1;
        lineW = 0;
        lastSpace = -1;
        i++;
        continue;
      }

      int len = utf8CharLenAt(i);
      int w = advanceAt(i, len);
      bool space = textBuffer[i] == ' ';
      int lineStart = linePositions[lineCount - 1];
      bool overflow = lineW + w > wrapWidthPx && i > lineStart;
      if (overflow && !space) {
        int breakPos = (lastSpace >= lineStart) ? lastSpace + 1 : i;  // after the space, else mid-word
        linePositions[lineCount++] = breakPos;
        lineW = 0;
        for (int j = breakPos; j < i; j += utf8CharLenAt(j)) lineW += advanceAt(j, utf8CharLenAt(j));
        lastSpace = -1;
        if (lineW + w > wrapWidthPx && breakPos < i && lineCount < MAX_LINES) {  // word itself too wide
          linePositions[lineCount++] = i;
          lineW = 0;
        }
      }
      if (space) lastSpace = i;
      lineW += w;
      i += len;
      if (overflow && space) {  // an overflowing space hangs at the line end; break after it
        linePositions[lineCount++] = i;
        lineW = 0;
        lastSpace = -1;
      }
    }
    lineBreaksDirty = false;
  }

  // Compute cursor line and column (always — cheap O(cursorLine) with early exit)
  cursorLine = 0;
  for (int i = 1; i < lineCount; i++) {
    if (cursorPosition >= linePositions[i]) {
      cursorLine = i;
    } else {
      break;
    }
  }
  cursorCol = utf8CountChars(linePositions[cursorLine], cursorPosition);
}

// Ensure cursor is visible by adjusting viewport
static void ensureCursorVisible(int visibleLines) {
  if (visibleLines <= 0) visibleLines = 20; // fallback

  if (cursorLine < viewportStartLine) {
    viewportStartLine = cursorLine;
  } else if (cursorLine >= viewportStartLine + visibleLines) {
    viewportStartLine = cursorLine - visibleLines + 1;
  }

  if (viewportStartLine < 0) viewportStartLine = 0;
  if (viewportStartLine >= lineCount) viewportStartLine = std::max(0, lineCount - 1);
}

void editorInit() {
  memset(textBuffer, 0, TEXT_BUFFER_SIZE);
  textLength = 0;
  cursorPosition = 0;
  selectionAnchor = -1;
  currentFile[0] = '\0';
  strncpy(currentTitle, "Untitled", MAX_TITLE_LEN - 1);
  unsavedChanges = false;
  noteFull = false;
  viewportStartLine = 0;
  lineBreaksDirty = true;
  editorRecalculateLines();
}

void editorClear() {
  memset(textBuffer, 0, TEXT_BUFFER_SIZE);
  textLength = 0;
  cursorPosition = 0;
  selectionAnchor = -1;
  unsavedChanges = false;
  noteFull = false;
  viewportStartLine = 0;
  lineBreaksDirty = true;
  editorRecalculateLines();
}

void editorLoadBuffer(size_t length) {
  // Notes made on a PC: drop a UTF-8 BOM (drew as a missing-glyph box) and fold CRLF /
  // lone CR into LF (a CR is an invisible extra caret stop at every line end).
  size_t r = (length >= 3 && memcmp(textBuffer, "\xEF\xBB\xBF", 3) == 0) ? 3 : 0;
  size_t w = 0;
  for (; r < length; r++) {
    char c = textBuffer[r];
    if (c == '\r') {
      if (r + 1 < length && textBuffer[r + 1] == '\n') continue;
      c = '\n';
    }
    textBuffer[w++] = c;
  }
  textLength = w;
  textBuffer[textLength] = '\0';
  cursorPosition = (int)textLength;  // Start at end
  selectionAnchor = -1;
  noteFull = false;
  viewportStartLine = 0;
  lineBreaksDirty = true;
  editorRecalculateLines();
  // Scroll to show cursor
  ensureCursorVisible(storedVisibleLines);
}

char* editorGetBuffer() { return textBuffer; }
size_t editorGetLength() { return textLength; }
int editorGetCursorPosition() { return cursorPosition; }

int editorGetWordCount() {
  int count = 0;
  bool inWord = false;
  for (size_t i = 0; i < textLength; i++) {
    char c = textBuffer[i];
    if (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
      inWord = false;
    } else {
      if (!inWord) { count++; inWord = true; }
    }
  }
  return count;
}

void editorInsertChar(char c) {
  char text[2] = {c, '\0'};
  editorInsertText(text);
}

void editorInsertText(const char* text) {
  if (!text || text[0] == '\0') return;
  // Typing over a selection replaces it; check the fit first so a refused insert keeps it.
  int lo, hi;
  const bool sel = editorGetSelectionRange(&lo, &hi);
  size_t insertLen = strlen(text);
  if (textLength - (sel ? hi - lo : 0) + insertLen >= TEXT_BUFFER_SIZE) {
    noteFull = true;
    return;
  }
  if (sel) deleteByteRange(lo, hi);  // cursor now at lo
  if (strchr(text, '\n')) paragraphBreakPending = true;  // flag paragraph breaks for autosave

  // Shift text right
  memmove(textBuffer + cursorPosition + insertLen,
          textBuffer + cursorPosition,
          textLength - cursorPosition);
  memcpy(textBuffer + cursorPosition, text, insertLen);
  cursorPosition += insertLen;
  selectionAnchor = -1;
  textLength += insertLen;
  textBuffer[textLength] = '\0';
  unsavedChanges = true;
  noteFull = false;
  lineBreaksDirty = true;

  editorRecalculateLines();
  ensureCursorVisible(storedVisibleLines);
}

void editorDeleteChar() {
  if (editorHasSelection()) {
    int lo, hi;
    editorGetSelectionRange(&lo, &hi);
    selectionAnchor = -1;
    deleteByteRange(lo, hi);
    return;
  }
  if (cursorPosition <= 0 || textLength == 0) return;

  int start = utf8PrevPos(cursorPosition);
  deleteByteRange(start, cursorPosition);
}

void editorDeleteForward() {
  if (editorHasSelection()) {
    int lo, hi;
    editorGetSelectionRange(&lo, &hi);
    selectionAnchor = -1;
    deleteByteRange(lo, hi);
    return;
  }
  if (cursorPosition >= (int)textLength) return;

  int end = utf8NextPos(cursorPosition);
  deleteByteRange(cursorPosition, end);
}

// Called at the start of a cursor move: extend=true arms/keeps the selection
// anchor; extend=false drops any selection.
static void updateSelectionAnchor(bool extend) {
  if (extend) {
    if (selectionAnchor < 0) selectionAnchor = cursorPosition;
  } else {
    selectionAnchor = -1;
  }
}

void editorMoveCursorLeft(bool extend) {
  // Plain Left with a selection collapses to its left edge, without moving further.
  if (!extend && editorHasSelection()) {
    int lo, hi;
    editorGetSelectionRange(&lo, &hi);
    selectionAnchor = -1;
    cursorPosition = lo;
    editorRecalculateLines();
    ensureCursorVisible(storedVisibleLines);
    return;
  }
  updateSelectionAnchor(extend);
  if (cursorPosition > 0) {
    cursorPosition = utf8PrevPos(cursorPosition);
    editorRecalculateLines();
    ensureCursorVisible(storedVisibleLines);
  }
}

void editorMoveCursorRight(bool extend) {
  if (!extend && editorHasSelection()) {
    int lo, hi;
    editorGetSelectionRange(&lo, &hi);
    selectionAnchor = -1;
    cursorPosition = hi;
    editorRecalculateLines();
    ensureCursorVisible(storedVisibleLines);
    return;
  }
  updateSelectionAnchor(extend);
  if (cursorPosition < (int)textLength) {
    cursorPosition = utf8NextPos(cursorPosition);
    editorRecalculateLines();
    ensureCursorVisible(storedVisibleLines);
  }
}

void editorMoveCursorUp(bool extend) {
  updateSelectionAnchor(extend);
  // cursorLine/cursorCol are already valid from the previous operation
  if (cursorLine <= 0) return;

  int targetLine = cursorLine - 1;
  int lineStart = linePositions[targetLine];
  int lineEnd = lineContentEnd(targetLine);

  cursorPosition = byteOffsetForColumn(lineStart, lineEnd, cursorCol);
  editorRecalculateLines();
  ensureCursorVisible(storedVisibleLines);
}

void editorMoveCursorDown(bool extend) {
  updateSelectionAnchor(extend);
  if (cursorLine >= lineCount - 1) return;

  int targetLine = cursorLine + 1;
  int lineStart = linePositions[targetLine];
  int lineEnd = lineContentEnd(targetLine);

  cursorPosition = byteOffsetForColumn(lineStart, lineEnd, cursorCol);
  editorRecalculateLines();
  ensureCursorVisible(storedVisibleLines);
}

void editorMoveCursorHome(bool extend) {
  updateSelectionAnchor(extend);
  cursorPosition = linePositions[cursorLine];
  editorRecalculateLines();
  ensureCursorVisible(storedVisibleLines);
}

void editorMoveCursorEnd(bool extend) {
  updateSelectionAnchor(extend);
  cursorPosition = lineContentEnd(cursorLine);
  editorRecalculateLines();
  ensureCursorVisible(storedVisibleLines);
}

// --- Selection + clipboard ---

bool editorHasSelection() {
  return selectionAnchor >= 0 && selectionAnchor != cursorPosition;
}

bool editorGetSelectionRange(int* lo, int* hi) {
  if (!editorHasSelection()) return false;
  int a = selectionAnchor;
  int b = cursorPosition;
  if (a > b) { int t = a; a = b; b = t; }
  if (lo) *lo = a;
  if (hi) *hi = b;
  return true;
}

void editorSelectAll() {
  if (textLength == 0) return;
  selectionAnchor = 0;
  cursorPosition = (int)textLength;
  editorRecalculateLines();
  ensureCursorVisible(storedVisibleLines);
}

void editorCopy() {
  int lo, hi;
  if (!editorGetSelectionRange(&lo, &hi)) return;
  size_t n = (size_t)(hi - lo);
  if (n >= TEXT_BUFFER_SIZE) n = TEXT_BUFFER_SIZE - 1;
  memcpy(clipboard, textBuffer + lo, n);
  clipboard[n] = '\0';
  clipboardLen = n;
}

void editorCut() {
  int lo, hi;
  if (!editorGetSelectionRange(&lo, &hi)) return;
  editorCopy();
  selectionAnchor = -1;
  deleteByteRange(lo, hi);  // sets cursor = lo, recalculates
}

void editorPaste() {
  if (clipboardLen == 0) return;
  editorInsertText(clipboard);  // replaces a selection; nothing changes if it would not fit
}

// Lower-cased code point at s (*len = its byte length) for the layouts' letters:
// ASCII, Latin-1 (DE umlauts) and Cyrillic (RU). Their upper and lower forms have the
// same UTF-8 length, so a case-insensitive hit spans exactly the query's bytes.
static uint32_t foldedAt(const char* s, int* len) {
  unsigned char c = static_cast<unsigned char>(s[0]);
  *len = 1;
  if (c < 0x80) return (c >= 'A' && c <= 'Z') ? c + 32 : c;
  if ((c & 0xE0) != 0xC0 || (static_cast<unsigned char>(s[1]) & 0xC0) != 0x80) return c;  // other bytes: exact
  *len = 2;
  uint32_t cp = ((c & 0x1F) << 6) | (s[1] & 0x3F);
  if ((cp >= 0xC0 && cp <= 0xDE && cp != 0xD7) || (cp >= 0x410 && cp <= 0x42F)) return cp + 0x20;
  if (cp >= 0x400 && cp <= 0x40F) return cp + 0x50;  // Ё etc.
  return cp;
}

static bool findMatchAt(int i, const char* query, int qlen) {
  for (int k = 0; k < qlen;) {
    int a, b;
    if (foldedAt(textBuffer + i + k, &a) != foldedAt(query + k, &b) || a != b) return false;
    k += a;
  }
  return true;
}

bool editorFindNext(const char* query) {
  if (!query || query[0] == '\0' || textLength == 0) return false;
  int qlen = (int)strlen(query);
  if (qlen > (int)textLength) return false;

  // Search forward from the caret, then wrap to the start. UTF-8 safe: the query's
  // characters only match whole characters in the buffer.
  int from = cursorPosition;
  int match = -1;
  for (int i = from; i + qlen <= (int)textLength; i++) {
    if (findMatchAt(i, query, qlen)) { match = i; break; }
  }
  if (match < 0) {
    for (int i = 0; i < from && i + qlen <= (int)textLength; i++) {  // incl. matches straddling the caret
      if (findMatchAt(i, query, qlen)) { match = i; break; }
    }
  }
  if (match < 0) return false;

  selectionAnchor = match;             // highlight the hit via the selection renderer
  cursorPosition = match + qlen;       // caret past the match so Enter finds the next
  editorRecalculateLines();
  ensureCursorVisible(storedVisibleLines);
  return true;
}

bool editorHasParagraphBreakPending() { return paragraphBreakPending; }
void editorClearParagraphBreak() { paragraphBreakPending = false; }

void editorSetWrap(int widthPx, int fontKey, int (*advance)(uint32_t cp)) {
  if (widthPx != wrapWidthPx || fontKey != wrapFontKey || advance != glyphAdvance) {
    wrapWidthPx = widthPx;
    wrapFontKey = fontKey;
    glyphAdvance = advance;
    for (int c = 0; c < 128; c++) asciiAdvance[c] = (int16_t)advance(c);
    asciiAdvance['\t'] = asciiAdvance[' '];  // tabs (PC-made notes) draw as a blank, see ui_renderer
    lineBreaksDirty = true;
  }
  editorRecalculateLines();
}

void editorSetVisibleLines(int n) {
  if (n <= 0 || n == storedVisibleLines) return;
  storedVisibleLines = n;
  // The count changed (font, orientation, writing/clean mode, find bar), so the
  // viewport placed with the old count may leave the cursor off screen.
  ensureCursorVisible(n);
}

int editorGetStoredVisibleLines() {
  return storedVisibleLines;
}

int editorGetVisibleLines(int lineHeight, int textAreaHeight) {
  if (lineHeight <= 0) return 20;
  return textAreaHeight / lineHeight;
}

int editorGetViewportStart() { return viewportStartLine; }
int editorGetCursorLine() { return cursorLine; }
int editorGetCursorCol() { return cursorCol; }
int editorGetLineCount() { return lineCount; }

int editorGetLinePosition(int lineIndex) {
  if (lineIndex < 0 || lineIndex >= lineCount) return 0;
  return linePositions[lineIndex];
}

void editorSetCurrentFile(const char* filename) {
  strncpy(currentFile, filename, MAX_FILENAME_LEN - 1);
  currentFile[MAX_FILENAME_LEN - 1] = '\0';
}

void editorSetCurrentTitle(const char* title) {
  strncpy(currentTitle, title, MAX_TITLE_LEN - 1);
  currentTitle[MAX_TITLE_LEN - 1] = '\0';
}

const char* editorGetCurrentFile() { return currentFile; }
const char* editorGetCurrentTitle() { return currentTitle; }
bool editorHasUnsavedChanges() { return unsavedChanges; }
void editorSetUnsavedChanges(bool v) { unsavedChanges = v; }
bool editorIsFull() { return noteFull; }
