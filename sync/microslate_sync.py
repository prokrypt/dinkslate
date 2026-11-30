"""
MicroSlate Sync — One-way backup from device to PC.

Downloads all notes from the device to a local folder.  Files on
the PC that don't exist on the device are left untouched (they
serve as a backup archive).  Nothing is ever uploaded or deleted.

Usage:
  python microslate_sync.py          (foreground, console output)
  pythonw.exe microslate_sync.py     (background, log-only)

Dependencies: requests  (pip install requests)
"""

import os
import time
import logging
import subprocess
import requests
from urllib.parse import quote

# --- Configuration ---
DEVICE_URL = "http://microslate.local"
POLL_INTERVAL = 5  # seconds between connection attempts
LOCAL_DIR = os.path.expanduser("~/OneDrive/Documents/MicroSlate Notes")
LOG_FILE = os.path.join(LOCAL_DIR, "microslate_sync.log")

# --- Setup ---

os.makedirs(LOCAL_DIR, exist_ok=True)

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s  %(message)s",
    datefmt="%H:%M:%S",
    handlers=[
        logging.FileHandler(LOG_FILE, encoding="utf-8"),
        logging.StreamHandler(),
    ],
)
log = logging.getLogger("sync")


def notify(title, message):
    """Show a Windows balloon notification (no dependencies required)."""
    if os.name != "nt":
        return  # Windows only; elsewhere the log line is the report
    try:
        script = (
            "Add-Type -AssemblyName System.Windows.Forms;"
            "$n = New-Object System.Windows.Forms.NotifyIcon;"
            "$n.Icon = [System.Drawing.SystemIcons]::Information;"
            f"$n.BalloonTipTitle = '{title}';"
            f"$n.BalloonTipText = '{message}';"
            "$n.Visible = $true;"
            "$n.ShowBalloonTip(6000);"
            "Start-Sleep -Seconds 7;"
            "$n.Dispose()"
        )
        subprocess.Popen(
            ["powershell", "-WindowStyle", "Hidden", "-Command", script],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            creationflags=subprocess.CREATE_NO_WINDOW,
        )
    except Exception as e:
        log.warning("Notification failed: %s", e)


def get_device_files():
    """Fetch the file list from the device. Returns list of {name, size} dicts or None on failure."""
    try:
        r = requests.get(f"{DEVICE_URL}/api/files", timeout=3)
        r.raise_for_status()
        return r.json()
    except Exception:
        return None


def download_file(name):
    """Download a file from the device; write it only if it differs from the PC copy. True if written."""
    r = requests.get(f"{DEVICE_URL}/notes/{quote(name)}", timeout=10)
    r.raise_for_status()
    path = os.path.join(LOCAL_DIR, name)
    try:
        with open(path, "rb") as f:
            if f.read() == r.content:
                return False
    except FileNotFoundError:
        pass
    # Raw bytes: the device sends no charset, so r.text would decode UTF-8 as Latin-1.
    with open(path, "wb") as f:
        f.write(r.content)
    log.info("  Downloaded: %s (%d bytes)", name, len(r.content))
    return True


def signal_sync_complete():
    """Tell the device we're done syncing so it can shut off WiFi."""
    try:
        r = requests.post(f"{DEVICE_URL}/api/sync-complete", timeout=3)
        r.raise_for_status()
        log.info("Signaled sync-complete to device")
    except Exception as e:
        log.warning("Could not signal sync-complete: %s", e)


def sync_once(device_files):
    """One-way sync: download new/changed files to PC. Returns (downloaded, total) tuple."""
    # Fetch every note: a same-length edit (a typo fix) keeps the size, so name + size
    # cannot tell a changed note. shortcut: costs one GET per note (<= 16 KB each) per
    # sync; add a modify stamp to /api/files if note counts grow large.
    names = sorted(f["name"] for f in device_files)
    downloaded = [name for name in names if download_file(name)]

    for name in names:
        if name not in downloaded:
            log.info("  Unchanged: %s", name)

    return downloaded, len(names)


def main():
    log.info("MicroSlate Sync started")
    log.info("Local folder: %s", LOCAL_DIR)
    log.info("Device URL:   %s", DEVICE_URL)
    log.info("Waiting for device...")

    while True:
        device_files = get_device_files()
        if device_files is not None:
            log.info("Device found — syncing...")
            try:
                downloaded, total = sync_once(device_files)
                if downloaded:
                    unchanged = total - len(downloaded)
                    log.info("Sync complete: %d of %d file(s) transferred", len(downloaded), total)
                    msg = f"{len(downloaded)} of {total} files downloaded"
                    if unchanged > 0:
                        msg += f"\n{unchanged} already up to date"
                    notify("MicroSlate Sync", msg)
                else:
                    log.info("Sync complete: all %d files up to date", total)
                    notify("MicroSlate Sync", f"All {total} files up to date")
                signal_sync_complete()
            except Exception as e:
                log.error("Sync error: %s", e)
            log.info("Waiting for next sync...")
        time.sleep(POLL_INTERVAL)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        log.info("Sync stopped by user")
