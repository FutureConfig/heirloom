# Heirloom

**Your iPhone and Mac photo libraries, on Windows.** Memories, trips, people and places, as
Photos has them, in one portable `Heirloom.exe` with the C runtime linked in. There is nothing
to install and no .NET. It browses an iPhone over USB, the Photos library of a Mac on the
network, and any folder of photos.

(Heirloom was called Camera Roll while it was being built. Its first start moves
`%LOCALAPPDATA%\CameraRoll` to `%LOCALAPPDATA%\Heirloom`, so nothing is downloaded again.)

## Sources

- **iPhone**: plug it in, unlock it and tap **Trust**. The app opens it automatically.
  - With **Apple Devices** (or iTunes) installed, it reads the phone's Photos library through
    Apple's own service, using the pairing Windows already has. That gives everything Photos
    knows: memories, trips, people and pets, places, albums, shared albums, and what is in each
    photo. It copies `Photos.sqlite` once (about half a minute for a large library); after that,
    only when it has changed.
  - Without it, the app falls back to Windows Portable Devices, which shows the files only.
- **Mac**: use **Add a Mac…**. The Mac needs Remote Login turned on (System Settings > General >
  Sharing > Remote Login), and under its (i) button, **Allow full disk access for remote users**.
  - Each account on a Mac has its own Photos library. Sign in as the account whose library you
    want; add the Mac more than once for more accounts.
  - The first time, you type that account's password once. The app uses it only to add this
    PC's key (`%USERPROFILE%\.ssh\id_ed25519`, which it creates if it is missing) to the Mac's
    `authorized_keys`, and never stores it.
  - The app copies the library's `Photos.sqlite` and its search index, comparing the Mac's copy
    a megabyte at a time with the one here and fetching only what changed. When nothing has
    changed, a library of 100,000 items opens in a few seconds.
  - Photos in shared albums show from whatever the Mac keeps: the full file, or Photos' own
    preview when it never downloaded one. Libraries that keep originals only in iCloud show
    only what is on the Mac.
  - It needs the Windows OpenSSH client, which Windows 11 includes.
- **Folder**: use **Open folder…** or run `Heirloom.exe "D:\Photos"`.

## Using it

- **Collections** (iPhone and Mac): **Memories**, **Trips**, **People & Pets** and **Places** as
  cards; click one to see its photos, and Esc or Backspace to go back. Faces are cropped from the
  photos themselves, sharp at any size.
- **Group** by Photos' moments ("Navy Pier", 14 June), or by day, month, year, folder or nothing.
  **Sort** by newest, oldest, name or size.
- **Media types**: Photos, Videos, Live Photos, Portrait, Selfies, Panoramas, Slo-mo, Time-lapse,
  Screenshots, Screen recordings, Spatial, Bursts, RAW and Edited. **Albums** and **Shared
  albums** are listed by name. Hidden, Recently deleted and Duplicates are kept apart, under
  **Utilities**.
- **Search** uses what Photos knows: things and scenes in the photo, text in it, places down to
  the street, people's names, the camera and the app it came from, plus names, dates ("2024",
  "march", "tuesday"), captions and keywords. Every word must match.
- **Details** show the place, the people (click a face for all their photos), the moment, the
  trip, the memories and albums it is in, and what Photos sees in it.
- **Thumbnail sizes**: S, M, L and XL, or Ctrl + wheel.
- **Selecting**: click, Ctrl or Shift-click, drag a box, Ctrl+A, or the arrow keys.
  Enter or a double-click opens the viewer.
- **Viewer**:
  - ←/→ step through items; the wheel zooms; double-click toggles 100%; drag to pan.
  - Space plays a Live Photo or a video. **I** shows every metadata tag. Esc closes.
- **Export** (Ctrl+E) copies the files exactly, with all their metadata.
  - You can name them by date (`2026-06-08 21.15.00 IMG_0125.JPG`) and file them by year or month.
  - Live Photo videos and edits travel with their photo.
  - A file already there with the same name and size is skipped.
  - Each file's date is set to when it was taken.
  - Nothing on the phone or the Mac is ever changed.

## Build

```
build.cmd          # build\Heirloom.exe
build.cmd probe    # also build\crprobe.exe, a console tool for checking the core without UI
```

This needs the MSVC build tools (VS 2022 or later) and a Windows 10/11 SDK. HEIC and HEVC
need the **HEIF Image Extensions** and **HEVC Video Extensions** from the Microsoft Store.

`CR_PLACEHOLDERS=1` draws grey boxes instead of photos, for checking layout against a real
library without looking at anyone's pictures.

## Layout

| File | Role |
|---|---|
| `src/ui.*` | Direct2D/DirectWrite immediate-mode UI on a DirectComposition swap chain (Mica shows through), with eased animation |
| `src/app.cpp` | Window, render thread, sidebar, grid, collection pages, details, viewer, and the export and Add a Mac dialogs |
| `src/video.*` | Media Foundation Media Engine, drawing into a D3D texture that Direct2D draws |
| `src/library.*` | Per-source index (`index.json`), thumbnail and face caches, worker threads (on-screen first), Live/AAE/edit pairing |
| `src/source.*` | `FolderSource` and `DeviceSource` (WPD) |
| `src/ios.*` | usbmuxd, lockdown (TLS with the Windows pairing record, via Schannel) and AFC: Apple's own way to the phone |
| `src/iphone.cpp` | `IphoneSource`: the phone's Photos library, originals, edits and Live Photo videos |
| `src/mac.*` | Bonjour discovery, `ssh.exe` sessions running a small POSIX `sh` server, key set-up, and `MacSource` |
| `src/photos.*` | Reads `Photos.sqlite` (iOS or macOS, any recent version): moments, trips, memories, albums, people and faces, places, search |
| `src/plist.*`, `src/sqlite.h` | Property lists (XML, binary, keyed archives) and Windows' own SQLite |
| `src/meta.*` | EXIF / GPS / Apple maker note / XMP / IPTC / HEIF / QuickTime reader |
| `src/image.*` | WIC decode, scale and rotate; JPEG encode; shell thumbnails |
| `src/exporter.*` | Byte-exact copy, naming, folders, and file times |

Settings live in `%LOCALAPPDATA%\Heirloom\native-settings.json` and the log in `native.log`.
