<p align="center">
  <img src="docs/icon.png" width="96" alt="">
</p>

<h1 align="center">Heirloom</h1>

<p align="center">
  <b>Your iPhone and Mac photo libraries, on Windows.</b><br>
  Memories, trips, people and pets, places and albums, the way Photos has them,<br>
  read straight from an iPhone over USB or a Mac on your network,<br>
  in one small portable exe, with nothing on the phone or the Mac ever changed.
</p>

<p align="center">
  <img src="https://img.shields.io/badge/Windows-10%20%7C%2011-0078D4?logo=windows11&logoColor=white" alt="Windows 10 and 11">
  <img src="https://img.shields.io/badge/C%2B%2B20-Win32%20%2B%20Direct2D-00599C?logo=cplusplus&logoColor=white" alt="C++20, Win32 and Direct2D">
  <img src="https://img.shields.io/badge/single%20exe-about%201.5%20MB-F5A524" alt="Single exe of about 1.5 MB">
  <img src="https://img.shields.io/badge/licence-MIT-6DFF45" alt="MIT licence">
</p>

<p align="center">
  <img src="docs/screenshot.png" alt="Heirloom showing an iPhone's library grouped into moments: Bixby Bridge and McWay Falls from a Big Sur trip. The details pane shows the selected photo's place, the two people in it, the moment, trip, memory and shared album it belongs to, what Photos sees in it, and the camera.">
</p>

<p align="center"><sub>Rendered by the app itself in <code>--demo</code> mode: an invented library, painted on the fly.</sub></p>

## Why it exists

Plug an iPhone into a Windows PC and you get a camera: a `DCIM` folder of
`IMG_4821.HEIC` files split across folders like `112APPLE`, with no albums, no
people, no places and no idea which trip anything came from. Everything that
makes Photos worth using lives in the phone's Photos library, and Windows can't
read it. A Mac's library is further away still.

Heirloom reads that library itself. It talks to the iPhone the way Apple's own
software does, or to the Mac over SSH, copies the Photos database, and shows the
library as Photos organises it: moments, memories, trips, people and pets,
places, albums and shared albums, with Photos' own search. Your photos stay
where they are. Heirloom reads them, and exports copies when you ask it to.

## See it in ten seconds

```powershell
heirloom.exe --demo
```

opens an invented iPhone and Mac: a few thousand photos painted on the fly,
eight trips, nine people and pets, memories, albums and places. Nothing is read
from any device, and your own settings are left alone.

<p align="center">
  <img src="docs/screenshot-memories.png" width="49%" alt="The Memories page: cards for trips, years and themes such as Golden Hours and Ava and Leo">
  <img src="docs/screenshot-people.png" width="49%" alt="The People and Pets page: round face crops with names and how many photos each person or pet is in">
</p>

## Get started

**1. Get it.** Download `heirloom.exe` from the
[latest release](https://github.com/FutureConfig/heirloom/releases/latest). That
one file is the whole program; put it anywhere.

The exe is not code-signed yet, so Windows SmartScreen will warn the first time
you run it (*More info*, then *Run anyway*). If you would rather not trust a
download, build it yourself: with the MSVC C++ build tools (Visual Studio 2022
or the standalone Build Tools) and a Windows 10/11 SDK installed,

```powershell
git clone https://github.com/FutureConfig/heirloom.git
cd heirloom
.\build.cmd
```

produces `build\heirloom.exe`.

HEIC photos and HEVC videos need Microsoft's **HEIF Image Extensions** and
**HEVC Video Extensions** from the Microsoft Store, as they do everywhere else
in Windows.

**2. An iPhone.** Plug it in, unlock it and tap **Trust**. Heirloom opens it by
itself.

- With **Apple Devices** (or iTunes) installed, Heirloom reads the phone's Photos
  library through Apple's own service, using the pairing Windows already has.
  That gives everything Photos knows. It copies the library's database once
  (about half a minute for a large library), then only when it has changed.
- Without it, Heirloom falls back to Windows Portable Devices, which shows the
  files only.

**3. A Mac.** Click **Add a Mac…**. On the Mac, turn on Remote Login (System
Settings > General > Sharing > Remote Login) and, under its (i) button, **Allow
full disk access for remote users**.

- Each account on a Mac has its own Photos library. Sign in as the account whose
  library you want, and add the Mac again for other accounts.
- The first time, you type that account's password once. Heirloom uses it only
  to add this PC's SSH key to the Mac, and never stores it.
- It needs the Windows OpenSSH client, which Windows 10 and 11 include.

**4. A folder.** **Open folder…**, or `heirloom.exe "D:\Photos"`.

## Using it

<p align="center">
  <img src="docs/screenshot-trips.png" width="720" alt="The Trips page: a card for each trip, with dates and photo counts">
</p>

- **Collections**: **Memories**, **Trips**, **People & Pets** and **Places** as
  cards; click one to see its photos, Esc or Backspace to go back. Faces are
  cropped from the photos themselves, sharp at any size.
- **Group** by Photos' moments ("Navy Pier", 14 June), or by day, month, year,
  folder or nothing. **Sort** by newest, oldest, name or size.
- **Media types**: Photos, Videos, Live Photos, Portrait, Selfies, Panoramas,
  Slo-mo, Time-lapse, Screenshots, Screen recordings, Spatial, Bursts, RAW and
  Edited. **Albums** and **Shared albums** are listed by name. Hidden, Recently
  deleted and Duplicates are kept apart, under **Utilities**.
- **Search** uses what Photos knows: things and scenes in the photo, text in it,
  places down to the street, people's names, the camera and the app it came
  from, plus file names, dates ("2024", "march", "tuesday"), captions and
  keywords. Every word must match.
- **Details** show the place, the people in it (click a face for all their
  photos), the moment, trip, memories and albums it belongs to, what Photos sees
  in it, and the camera.
- **Thumbnail sizes**: S, M, L and XL, or Ctrl + wheel.
- **Selecting**: click, Ctrl or Shift-click, drag a box, Ctrl+A or the arrow
  keys. Enter or a double-click opens the viewer.
- **Viewer**: ←/→ step through; the wheel zooms; double-click toggles 100%;
  drag to pan. Space plays a Live Photo or a video. **I** shows every metadata
  tag. Esc closes.
- **Export** (Ctrl+E) copies the original files byte for byte, with all their
  metadata. Name them by date (`2026-06-08 21.15.00 IMG_0125.JPG`), file them by
  year or month, and keep Live Photo videos and edits with their photo. A file
  already there with the same name and size is skipped, and each file's date is
  set to when it was taken.

## What it does to your phone and your Mac

Nothing that changes them. Heirloom only reads.

- **iPhone**: it asks Apple's service for the Photos database and the files, as
  Apple Devices does when it backs up. Nothing is written to the phone.
- **Mac**: it runs `ssh` with this PC's key (`%USERPROFILE%\.ssh\id_ed25519`,
  created if missing). The one change it makes, once, is adding that key to the
  account's `~/.ssh/authorized_keys`; remove the line to undo it. It reads the
  library's database and files with ordinary shell commands, compares its copy
  of the database with the Mac's a megabyte at a time, and fetches only what
  changed, so a 100,000-item library that hasn't changed opens in seconds.
- **This PC**: the copied databases, thumbnails and face crops are kept in
  `%LOCALAPPDATA%\Heirloom`, one folder per phone, Mac account or folder.
  Delete any of them to start that one afresh.

Photos in shared albums show from whatever the Mac keeps: the full file, or
Photos' own preview when it never downloaded one. Libraries that keep originals
only in iCloud show only what is on the device.

## Building and layout

```powershell
.\build.cmd            # build\heirloom.exe
.\build.cmd release    # and build\heirloom-<version>-win-x64.zip
.\build.cmd probe      # also build\crprobe.exe, the core without a window
```

| File | Role |
|---|---|
| `src/ui.*` | Direct2D/DirectWrite immediate-mode UI on a DirectComposition swap chain (Mica shows through), with eased animation |
| `src/app.cpp` | Window, render thread, sidebar, grid, collection pages, details, viewer, and the export and Add a Mac dialogs |
| `src/video.*` | Media Foundation Media Engine, drawing into a D3D texture that Direct2D draws |
| `src/library.*` | Per-source index, thumbnail and face caches, worker threads (on-screen first), Live Photo, edit and sidecar pairing |
| `src/source.*` | Folders, and phones through Windows Portable Devices |
| `src/ios.*` | usbmuxd, lockdown (TLS with the Windows pairing record, via Schannel) and AFC: Apple's own way to the phone |
| `src/iphone.cpp` | The phone's Photos library, originals, edits and Live Photo videos |
| `src/mac.*` | Bonjour discovery, `ssh.exe` sessions running a small POSIX `sh` server, key set-up, delta copy of the library |
| `src/photos.*` | Reads `Photos.sqlite` (iOS or macOS, any recent version): moments, trips, memories, albums, people and faces, places, search |
| `src/plist.*`, `src/sqlite.h` | Property lists (XML, binary, keyed archives) and Windows' own SQLite |
| `src/meta.*` | EXIF, GPS, Apple maker note, XMP, IPTC, HEIF and QuickTime reader |
| `src/image.*` | WIC decode, scale and rotate; JPEG encode; shell thumbnails |
| `src/exporter.*` | Byte-exact copy, naming, folders and file times |
| `src/demo.*` | The invented library behind `--demo` |
| `tools/probe.cpp` | `crprobe`: lists devices and libraries and prints what the app would show |

Handy when something misbehaves:

- `heirloom.exe --demo --shot <file.bmp> --view <page>` renders one page of the
  demo library to a file and exits (`library`, `memories`, `trips`, `people`,
  `places`, `trip`, `viewer`; add `--mac` for the demo Mac). The screenshots
  here are made that way.
- `CR_PLACEHOLDERS=1` draws grey boxes instead of photos, for checking layout
  against a real library without looking at anyone's pictures.
- Settings are in `%LOCALAPPDATA%\Heirloom\native-settings.json` and the log in
  `native.log` beside it.

## Licence

MIT. See [LICENSE](LICENSE).
