#include "file_manager.h"
#include "text_editor.h"
#include <Arduino.h>
#include <SDCardManager.h>
#include <Preferences.h>
#include <cstring>
#include <ctime>
#include <sys/time.h>

// --- File list ---
static FileInfo fileList[MAX_FILES];
static int fileCount = 0;

// Shared state
extern UIState currentState;
extern int selectedFileIndex;

// --- Monotonic clock for file timestamps ---------------------------------
// The X4 has no RTC, so without this every file would get SdFat's identical
// default stamp and the browser couldn't tell new notes from old. We keep a
// coarse clock seeded from a persisted epoch that only ever moves forward:
// every save stamps the file with time(nullptr) and persists it, so after a
// reboot the clock resumes just past the last save. That makes each newly
// saved note strictly newer than everything before it — enough to sort by.
static Preferences clockPrefs;
// Seed is a pure relative-ordering sentinel (no UI shows dates). It must sit
// ABOVE any plausible firmware build date, because legacy notes written by
// older builds carry that build's compile-date stamp (~2026) — if the seed
// were lower, those old files would outrank fresh saves and stick to the top.
static constexpr unsigned long CLOCK_DEFAULT_EPOCH = 1900000000UL;  // ~2030-03

// SdFat calls this whenever it creates or syncs a file's directory entry.
static void sdDateTimeCallback(uint16_t* date, uint16_t* timeOut) {
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  *date = FS_DATE(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
  *timeOut = FS_TIME(t.tm_hour, t.tm_min, t.tm_sec);
}

static void clockInit() {
  clockPrefs.begin("clock", false);
  unsigned long base = clockPrefs.getULong("base", CLOCK_DEFAULT_EPOCH);
  if (base < CLOCK_DEFAULT_EPOCH) base = CLOCK_DEFAULT_EPOCH;
  struct timeval tv = { (time_t)base, 0 };
  settimeofday(&tv, nullptr);
  FsDateTime::setCallback(sdDateTimeCallback);
}

// Persist the advancing clock so timestamps stay monotonic across reboots.
static void clockPersist() {
  clockPrefs.putULong("base", (unsigned long)time(nullptr));
}

// Never let the clock sit behind a note already on the card. With the persisted
// epoch gone (NVS wiped by a firmware flash, or a card from another device) it
// restarts at the seed, and saves stamped older than the existing notes sort
// last, or drop out of the newest MAX_FILES and are not listed at all.
static constexpr int CLOCK_MAX_YEAR = 2036;  // ignore bogus far-future stamps: time_t ends in 2038

static void clockCatchUp(uint16_t date, uint16_t fatTime) {
  if (!date) return;
  struct tm t = {};
  t.tm_year = FS_YEAR(date) - 1900;
  t.tm_mon = FS_MONTH(date) - 1;
  t.tm_mday = FS_DAY(date);
  t.tm_hour = FS_HOUR(fatTime);
  t.tm_min = FS_MINUTE(fatTime);
  t.tm_sec = FS_SECOND(fatTime);
  time_t next = mktime(&t) + 2;  // FAT stamps tick in 2 s steps
  if (time(nullptr) < next) {
    struct timeval tv = { next, 0 };
    settimeofday(&tv, nullptr);
  }
}

// Convert filename to a readable display title.
// "my_note_2.txt" -> "My Note 2"
static void filenameToTitle(const char* filename, char* out, int maxLen) {
  int j = 0;
  bool capitalizeNext = true;
  const char* ext = strrchr(filename, '.');   // last dot only: "v1.2 plan.txt" -> "V1.2 Plan"
  int end = ext ? (int)(ext - filename) : (int)strlen(filename);
  int i = 0;
  for (; i < end && j < maxLen - 1; i++) {
    char c = filename[i];
    if (c == '_') {
      if (j > 0) out[j++] = ' ';
      capitalizeNext = true;
    } else {
      if (capitalizeNext && c >= 'a' && c <= 'z') c -= 32;
      capitalizeNext = false;
      out[j++] = c;
    }
  }
  if (i < end && (filename[i] & 0xC0) == 0x80) {   // cut inside a UTF-8 letter: drop its lead bytes too
    while (j > 0 && (out[j - 1] & 0xC0) == 0x80) j--;
    if (j > 0) j--;
  }
  out[j] = '\0';
  if (j == 0) strncpy(out, "Untitled", maxLen - 1);
}

// Convert a title to a valid FAT filename (lowercase, spaces->underscores,
// other ASCII punctuation stripped, UTF-8 kept, ".txt" appended).
static void titleToFilename(const char* title, char* out, int maxLen) {
  int maxBase = maxLen - 5; // room for ".txt" + null
  int j = 0;
  for (int i = 0; title[i] != '\0' && j < maxBase; i++) {
    char c = title[i];
    if (c >= 'A' && c <= 'Z') c += 32;
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (c & 0x80)) {   // keep UTF-8 (PC-made titles)
      out[j++] = c;
    } else if (c == ' ' || c == '_' || c == '-') {
      if (j > 0 && out[j - 1] != '_') out[j++] = '_';
    }
  }
  while (j > 0 && out[j - 1] == '_') j--;
  if (j == 0) { strncpy(out, "note", maxLen - 1); j = 4; }
  strcpy(out + j, ".txt");
}

// Derive a unique /notes/ filename from a title, handling collisions with _2, _3 suffix.
void deriveUniqueFilename(const char* title, char* out, int maxLen) {
  titleToFilename(title, out, maxLen);

  char path[320];
  snprintf(path, sizeof(path), "/notes/%s", out);
  if (!SdMan.exists(path)) return;

  // Collision — strip .txt, try _2, _3 ...
  char base[MAX_FILENAME_LEN];
  strncpy(base, out, maxLen - 1);
  base[strlen(base) - 4] = '\0';

  // No cap: stopping at _99 returned base_99.txt, which exists, so a 100th
  // "Untitled" note overwrote it.
  int suffix = 2;
  while (SdMan.exists(path)) {
    snprintf(out, maxLen, "%s_%d.txt", base, suffix++);
    snprintf(path, sizeof(path), "/notes/%s", out);
  }
}

void fileManagerSetup() {
  if (!SdMan.begin()) {
    DBG_PRINTLN("SD Card mount failed!");
    return;
  }

  clockInit();          // seed monotonic clock + register SdFat timestamp callback

  if (!SdMan.exists("/notes")) {
    SdMan.mkdir("/notes");
  }

  recoverTempFiles();   // reconcile any .tmp left by a crash mid-save

  DBG_PRINTLN("SD Card initialized");
  refreshFileList();
}

void recoverTempFiles() {
  if (!SdMan.exists("/notes")) return;
  auto root = SdMan.open("/notes");
  if (!root || !root.isDirectory()) { if (root) root.close(); return; }

  // Collect .tmp names first — renaming/removing during directory iteration is unsafe.
  char tmpNames[16][MAX_FILENAME_LEN + 8];
  int n = 0;
  root.rewindDirectory();
  char name[256];
  for (auto f = root.openNextFile(); f; f = root.openNextFile()) {
    f.getName(name, sizeof(name));
    int len = (int)strlen(name);
    if (len > 4 && strcasecmp(name + len - 4, ".tmp") == 0 && n < 16) {
      strncpy(tmpNames[n], name, sizeof(tmpNames[0]) - 1);
      tmpNames[n][sizeof(tmpNames[0]) - 1] = '\0';
      n++;
    }
    f.close();
  }
  root.close();

  for (int i = 0; i < n; i++) {
    char real[MAX_FILENAME_LEN + 8];
    strncpy(real, tmpNames[i], sizeof(real) - 1);
    real[sizeof(real) - 1] = '\0';
    int rl = (int)strlen(real);
    if (rl > 4) real[rl - 4] = '\0';   // strip ".tmp"

    char tmpPath[320], realPath[320];
    snprintf(tmpPath, sizeof(tmpPath), "/notes/%s", tmpNames[i]);
    snprintf(realPath, sizeof(realPath), "/notes/%s", real);

    if (SdMan.exists(realPath)) {
      // Original intact → the .tmp is a stale partial from a crash before the swap.
      SdMan.remove(tmpPath);
      DBG_PRINTF("[recover] removed stale %s\n", tmpNames[i]);
    } else {
      // Original missing → crash between rotate and rename; the verified .tmp is the
      // newest good content. Promote it (previous version is still in .bak as backup).
      SdMan.rename(tmpPath, realPath);
      DBG_PRINTF("[recover] promoted %s -> %s\n", tmpNames[i], real);
    }
  }
}

void refreshFileList(const char* select) {
  // The list is re-sorted below, so track the note to highlight by name.
  char keep[MAX_FILENAME_LEN] = "";
  if (select) strncpy(keep, select, sizeof(keep) - 1);
  else if (selectedFileIndex >= 0 && selectedFileIndex < fileCount) strcpy(keep, fileList[selectedFileIndex].filename);
  fileCount = 0;

  auto root = SdMan.open("/notes");
  if (!root || !root.isDirectory()) {
    if (root) root.close();
    return;
  }

  root.rewindDirectory();
  char name[256];
  unsigned long newest = 0;  // newest stamp of any note, listed or not

  for (auto file = root.openNextFile(); file; file = root.openNextFile()) {
    file.getName(name, sizeof(name));
    if (name[0] == '.') {
      file.close();
      continue;
    }

    int nameLen = strlen(name);
    if (nameLen > 4 && strcasecmp(name + nameLen - 4, ".txt") == 0) {
      // Pack the FAT modify date/time into a single comparable key (date is
      // the high half so it dominates the ordering).
      uint16_t d = 0, t = 0;
      file.getModifyDateTime(&d, &t);
      unsigned long modTime = ((unsigned long)d << 16) | t;
      if (modTime > newest && FS_YEAR(d) < CLOCK_MAX_YEAR) newest = modTime;

      // List full: evict the oldest entry if this file is newer, so the newest
      // MAX_FILES notes always show (FAT appends new files at the directory end).
      int slot = fileCount;
      if (fileCount >= MAX_FILES) {
        slot = 0;
        for (int i = 1; i < MAX_FILES; i++) {
          if (fileList[i].modTime < fileList[slot].modTime) slot = i;
        }
        if (modTime <= fileList[slot].modTime) {
          file.close();
          continue;
        }
      } else {
        fileCount++;
      }

      strncpy(fileList[slot].filename, name, MAX_FILENAME_LEN - 1);
      fileList[slot].filename[MAX_FILENAME_LEN - 1] = '\0';
      filenameToTitle(name, fileList[slot].title, MAX_TITLE_LEN);
      fileList[slot].modTime = modTime;
    }
    file.close();
  }
  root.close();
  SdMan.sleep();
  clockCatchUp(newest >> 16, newest & 0xFFFF);

  // Sort newest-first (insertion sort — MAX_FILES is small).
  for (int i = 1; i < fileCount; i++) {
    FileInfo key = fileList[i];
    int j = i - 1;
    while (j >= 0 && fileList[j].modTime < key.modTime) {
      fileList[j + 1] = fileList[j];
      j--;
    }
    fileList[j + 1] = key;
  }

  if (selectedFileIndex >= fileCount) selectedFileIndex = fileCount > 0 ? fileCount - 1 : 0;
  for (int i = 0; i < fileCount; i++) {
    if (strcmp(fileList[i].filename, keep) == 0) { selectedFileIndex = i; break; }
  }

  DBG_PRINTF("File listing: %d files found\n", fileCount);
}

int getFileCount() { return fileCount; }
FileInfo* getFileList() { return fileList; }

bool loadFile(const char* filename) {
  char path[320];
  snprintf(path, sizeof(path), "/notes/%s", filename);

  auto file = SdMan.open(path, O_RDONLY);
  if (!file) {
    DBG_PRINTF("Could not open: %s\n", path);
    return false;
  }
  // Refuse notes the buffer can't hold: a truncated load would be saved back over the original.
  if (file.size() > TEXT_BUFFER_SIZE - 1) {
    DBG_PRINTF("Too large to open: %s (%u bytes)\n", path, (unsigned)file.size());
    file.close();
    SdMan.sleep();
    return false;
  }

  char* buf = editorGetBuffer();
  int readResult = file.read(buf, TEXT_BUFFER_SIZE - 1);
  size_t bytesRead = (readResult > 0) ? (size_t)readResult : 0;
  buf[bytesRead] = '\0';
  file.close();

  editorSetCurrentFile(filename);
  editorLoadBuffer(bytesRead);

  // Title comes from the filename, not the file content
  char title[MAX_TITLE_LEN];
  filenameToTitle(filename, title, MAX_TITLE_LEN);
  editorSetCurrentTitle(title);
  editorSetUnsavedChanges(false);

  currentState = UIState::TEXT_EDITOR;
  SdMan.sleep();
  DBG_PRINTF("Loaded: %s (%d bytes)\n", filename, (int)bytesRead);
  return true;
}

void saveCurrentFile(bool refreshList) {
  const char* filename = editorGetCurrentFile();
  if (filename[0] == '\0') return;

  char path[320], tmpPath[336], bakPath[336];
  snprintf(path, sizeof(path), "/notes/%s", filename);
  snprintf(tmpPath, sizeof(tmpPath), "%s.tmp", path);
  snprintf(bakPath, sizeof(bakPath), "%s.bak", path);

  // Step 1: Write new content to .tmp
  auto file = SdMan.open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC);
  if (!file) {
    DBG_PRINTF("saveCurrentFile: could not create tmp: %s\n", tmpPath);
    return;
  }

  size_t toWrite = editorGetLength();
  size_t written = file.write((const uint8_t*)editorGetBuffer(), toWrite);
  file.close();

  // Step 2: Verify bytes written match expected length
  if (written != toWrite) {
    DBG_PRINTF("saveCurrentFile: write mismatch (%d/%d) — aborting\n", (int)written, (int)toWrite);
    SdMan.remove(tmpPath);
    return;
  }

  // Step 3: Rotate original → .bak (original is now safe in .tmp, preserve previous .bak)
  if (SdMan.exists(path)) {
    SdMan.remove(bakPath);          // Remove old .bak (if any)
    SdMan.rename(path, bakPath);    // Original becomes new .bak
  }

  // Step 4: Promote .tmp → original
  SdMan.rename(tmpPath, path);

  editorSetUnsavedChanges(false);
  clockPersist();   // keep timestamps monotonic across reboots
  if (refreshList) refreshFileList(filename);   // the saved note is now newest (row 0)
  SdMan.sleep();
  DBG_PRINTF("Saved: %s\n", filename);
}

void createNewFile() {
  editorClear();
  editorSetCurrentFile("");       // filename derived from title when user confirms
  editorSetCurrentTitle("Untitled");
  editorSetUnsavedChanges(true);
}

// Rename a file on disk to match a new title, updating editor state if needed.
void updateFileTitle(const char* filename, const char* newTitle) {
  char newFilename[MAX_FILENAME_LEN];
  // Same name as now (FAT is case-insensitive): nothing to do. Asking
  // deriveUniqueFilename would see this very file as a collision and rename
  // it to a _2 suffix.
  titleToFilename(newTitle, newFilename, MAX_FILENAME_LEN);
  if (strcasecmp(newFilename, filename) == 0) return;
  // Title confirmed unchanged: keep the name. A PC-made name ("Grüße.txt",
  // "v1.2 plan.txt") does not survive the title -> filename mapping.
  char shownTitle[MAX_TITLE_LEN];
  filenameToTitle(filename, shownTitle, MAX_TITLE_LEN);
  if (strcmp(shownTitle, newTitle) == 0) return;
  deriveUniqueFilename(newTitle, newFilename, MAX_FILENAME_LEN);

  if (strcmp(newFilename, filename) != 0) {
    char oldPath[320], newPath[320];
    snprintf(oldPath, sizeof(oldPath), "/notes/%s", filename);
    snprintf(newPath, sizeof(newPath), "/notes/%s", newFilename);
    if (!SdMan.rename(oldPath, newPath)) {
      // Keep the old name: switching the editor would save a duplicate note under the new one.
      if (strcmp(editorGetCurrentFile(), filename) == 0) editorSetCurrentTitle(shownTitle);
      SdMan.sleep();
      return;
    }
    // Move the backup too, or it stays behind under the old name.
    char oldBak[336], newBak[336];
    snprintf(oldBak, sizeof(oldBak), "%s.bak", oldPath);
    snprintf(newBak, sizeof(newBak), "%s.bak", newPath);
    SdMan.remove(newBak);   // stale backup of an earlier note with this name
    SdMan.rename(oldBak, newBak);

    if (strcmp(editorGetCurrentFile(), filename) == 0) {
      editorSetCurrentFile(newFilename);
    }
  }

  refreshFileList(newFilename);
  SdMan.sleep();
}

void deleteFile(const char* filename) {
  char path[320], bakPath[336];
  snprintf(path, sizeof(path), "/notes/%s", filename);
  snprintf(bakPath, sizeof(bakPath), "%s.bak", path);
  SdMan.remove(path);
  SdMan.remove(bakPath);
  refreshFileList();
  SdMan.sleep();
  DBG_PRINTF("Deleted: %s\n", filename);
}
