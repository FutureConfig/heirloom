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
  <img src="https://img.shields.io/badge/C%2B%2B23-Win32%20%2B%20Direct2D-00599C?logo=cplusplus&logoColor=white" alt="C++23, Win32 and Direct2D">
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
download, build it yourself: with the MSVC C++ build tools, 14.52 or later
(Visual Studio 2026 or its standalone Build Tools), and the Windows SDK,
10.0.28000 or later, installed,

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

## Updates

When it starts, and once a day while it runs, Heirloom asks GitHub for this
repository's latest release. That is one request to `api.github.com`, carrying
Heirloom's version and nothing else (GitHub sees the address it comes from, as
it does for any visit). A newer version is only offered, in a bar along the
bottom of the window, with **What's new** for its release notes; **Not now**
puts the bar away until Heirloom next checks. Nothing is downloaded until you
click **Install update**. Then Heirloom:

- asks GitHub again, so it installs the latest release as it stands then;
- downloads that release's `heirloom.exe` into the folder the running copy is in;
- checks the download against the release: the size GitHub lists, the SHA-256
  checksum published beside it as `heirloom.exe.sha256`, that it is a Windows
  program, and the version written inside it;
- renames the running copy `heirloom.exe.old`, gives the download its name and
  restarts, waiting for an export to finish first. Your sources and settings
  carry over, and the new copy deletes the old one.

If a check fails, nothing is replaced, the download is deleted and the bar says
why. A copy that cannot replace itself, because it is in a folder it cannot
write to or was built from source, offers the release's download page instead.

The **(i)** beside the name at the top of the sidebar has the switch for the
daily check, **Check now** and a link to every release. With the switch off,
Heirloom asks only when you click **Check now**, and so does the demo. Where it
asks is the `update_url` line of [`heirloom.params`](heirloom.params); empty that
value and the build never asks at all. Version 0.1.0 came before updates, so
move on from it by hand.

## Usage statistics

Heirloom tells its author how many people use it and what they use it for. It
comes in two kinds, both anonymous and both sent to
[Aptabase](https://aptabase.com), an analytics service that works out a country
and region from the connection and keeps a visitor hash that changes daily, but
does not store your IP address. The **(i)** beside the name in the sidebar, then
**Details…**, has a switch for each, and **See what has been sent** opens a local
log of every event (each line marked `basic` or `detailed`).

**Install count (on unless you turn it off).** `app_started` when Heirloom
starts and `app_active` once a day while it runs. They carry Heirloom's version,
the Windows version and build, the processor architecture, your Windows language
and region setting (such as `en-US`), a **random install id** made once on your
PC (so one install is not counted twice), how many times Heirloom has been
started, the week it was first run and the days since, whether it was started as
the demo, and whether detailed usage is on.

**Detailed usage (off unless you turn it on).** Heirloom asks once, in a bar
along the bottom of the window. Saying yes adds:

| Event | What it says |
| --- | --- |
| `app_started` (more fields) | this PC's processor count, memory, screen size, monitor count and display scaling; the kind of folder the exe runs from (Downloads, Desktop, Program Files, not the path); whether Heirloom is maximised or used over Remote Desktop; whether the last run ended normally; how many Macs and folders are in the list; thumbnail size, sorting, grouping, the export choices, whether the details pane is open and whether the update check is on |
| `library_opened` | the kind of source (iPhone, a phone as files only, Mac, folder or the demo), an iPhone's model and iOS version (such as `iPhone18,1` and `26`), how long it took, and as ranges (such as "1k-10k") how many items, videos, albums, shared albums, memories, trips and people it holds |
| `library_failed`, `item_failed` | that a source could not be opened, with a reason from a fixed list (such as `phone_locked`) and how long it took; that a photo or video could not be shown, played or copied, with its format (such as `HEIC`) |
| `feature_used`, `filter_used`, `collection_opened`, `view_changed` | the first use in a session of each feature; of each filter (Hidden and Recently deleted are only called "utilities"); of each kind of collection (album, trip, memory, person, pet, place); and each new thumbnail size, sorting or grouping |
| `searched` | that a search was made: on which page, how many words and roughly how many results, **not what was typed** |
| `export_finished`, `export_not_started` | the kind of source and page it came from, whether it was one item, a selection or everything shown, ranges for the number and size of the files, the export choices, the kind of place it went (this PC, a USB drive, the network, a cloud folder; not the path), how it ended and how long it took |
| `mac_connect`, `mac_sign_in` | how adding a Mac went: the result, a reason from a fixed list, the Mac's model and how many Macs were found |
| `daily_summary` | once a day: hours running, how many Macs are in the list, the kind of source and roughly how big the open library is |
| `session_ended` | how long Heirloom ran and was in use, the minutes on each page, and how many photos were viewed, videos and Live Photos played, collections opened, searches, exports, libraries opened and failures |
| `telemetry_enabled`, `app_upgraded` | that detailed usage was switched on, and a change of version |
| `update_failed` | that an update could not be installed: the versions it was from and to, the step and the reason, from a fixed list |

**Never sent, in either kind:** your photos or anything in them; file, folder or
album names; people, places or dates from a library; what you search for; the
name or address of your phone, Mac or PC; user names; passwords; anything you
type. Every value is a count, a range, a device model or version, or comes from a
fixed list in the code ([`src/usage.cpp`](src/usage.cpp),
[`src/telemetry.cpp`](src/telemetry.cpp) and the calls to them in `src/app.cpp`).
At most 150 events a day leave one install.

Turning a switch off stops that kind at once and discards anything still waiting
to be sent. A copy you build yourself reports to the same Aptabase app, marked
as a test build while it runs from its `build` folder. The key is the
`aptabase_key` line of [`heirloom.params`](heirloom.params); empty that value and
the build has no usage statistics at all, and says so in the dialog.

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

A full build also writes `build\heirloom.exe.sha256`. A release carries both
files, under those names, because they are what an update looks for. The version
number lives in `src/version.h`; `src/app.manifest` repeats it.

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
| `src/update.*` | The update check and self-update, the same as Farsight's |
| `src/telemetry.*` | Anonymous usage statistics, the same module as Farsight's |
| `src/usage.*` | Turns what happens in the app into the labels, counts and ranges that detailed usage sends |
| `src/version.h`, `heirloom.params` | The version number; the Aptabase key, privacy link and where updates come from |
| `src/demo.*` | The invented library behind `--demo` |
| `tools/probe.cpp` | `crprobe`: lists devices and libraries and prints what the app would show |

Handy when something misbehaves:

- `heirloom.exe --demo --shot <file.bmp> --view <page>` renders one page of the
  demo library to a file and exits (`library`, `memories`, `trips`, `people`,
  `places`, `trip`, `viewer`, `about`, `usage`; add `--mac` for the demo Mac). The screenshots
  here are made that way.
- `CR_PLACEHOLDERS=1` draws grey boxes instead of photos, for checking layout
  against a real library without looking at anyone's pictures.
- `heirloom.exe --selftest-update <file>` asks for the latest release once and
  writes what came back to `<file>`, including whether this copy could replace
  itself. Nothing is downloaded.
- `HEIRLOOM_UPDATE_URL=http://127.0.0.1:<port>/<path>` asks a stand-in on this PC
  instead of GitHub (only a local address is accepted); with
  `HEIRLOOM_UPDATE_INSTALL=1` as well, what it offers is installed unasked.
- `HEIRLOOM_TELEMETRY_URL=http://127.0.0.1:<port>` sends usage statistics to a
  stand-in on this PC instead of Aptabase (only a local address is accepted), and
  `HEIRLOOM_TELEMETRY_DEBUG=1` marks them as coming from a test build.
- Settings are in `%LOCALAPPDATA%\Heirloom\native-settings.json` and the log in
  `native.log` beside it.

## Licence

MIT. See [LICENSE](LICENSE).
