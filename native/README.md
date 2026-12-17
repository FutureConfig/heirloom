# Camera Roll (native)

The C++20 / Win32 rewrite of Camera Roll: one portable `CameraRoll.exe` with the C runtime
linked in. There is nothing to install and no .NET. It browses an iPhone over USB, any folder of
photos, and the Photos library of a Mac on the network.

## Sources

- **iPhone**: plug it in, unlock it and tap **Trust**. The app opens it automatically. It reads
  the phone through Windows Portable Devices and uses the same cache as the .NET build
  (`%LOCALAPPDATA%\CameraRoll\dev-…`), so a phone that was already indexed opens at once.
- **Folder**: use **Open folder…** or run `CameraRoll.exe "D:\Photos"`.
- **Mac**: use **Add a Mac…**. The Mac needs Remote Login turned on (System Settings > General >
  Sharing > Remote Login), and under its (i) button, **Allow full disk access for remote users**.
  - The first time, you type the Mac password once. The app uses it only to add this PC's key
    (`%USERPROFILE%\.ssh\id_ed25519`, which it creates if it is missing) to the Mac's
    `authorized_keys`, and never stores it.
  - After that, the app reads a snapshot of `Photos.sqlite` for dates, places, titles,
    captions, keywords, favourites, albums and people. It also uses the Mac's own thumbnails
    and edited renders.
  - It needs the Windows OpenSSH client, which Windows 11 includes. It does not support
    iCloud-optimised libraries, where the originals are not on the Mac.

## Using it

- **Sort** by newest, oldest, name or size. **Group** by month, day, year, folder or nothing.
- **Thumbnail sizes**: S, M, L and XL, or Ctrl + wheel.
- **Library filters**: Photos, Videos, Live Photos, Selfies, Screenshots, Panoramas, Edited,
  Bursts, RAW, Places and Favourites, plus Albums and People from a Mac.
- **Search** matches names, folders, camera, lens, dates ("2024", "march", "tuesday"), kinds,
  captions, keywords, titles, albums and people. Every word must match.
- **Selecting**: click, Ctrl or Shift-click, drag a box, Ctrl+A, or the arrow keys.
  Enter or a double-click opens the viewer.
- **Viewer**:
  - ←/→ step through items; the wheel zooms; double-click toggles 100%; drag to pan.
  - Space plays a Live Photo or a video. **I** shows every metadata tag. Esc closes.
- **Export** (Ctrl+E) copies the files exactly, with all their metadata.
  - You can name them by date (`2026-06-08 21.15.00 IMG_0125.JPG`) and file them by year or month.
  - Live Photo videos and `.AAE` edits travel with their photo.
  - A file already there with the same name and size is skipped.
  - Each file's date is set to when it was taken.
  - Nothing on the phone or the Mac is ever changed.

## Build

```
build.cmd          # build\CameraRoll.exe
build.cmd probe    # also build\crprobe.exe, a console tool for checking the core without UI
```

This needs the MSVC build tools (VS 2022 or later) and a Windows 10/11 SDK. HEIC and HEVC
need the **HEIF Image Extensions** and **HEVC Video Extensions** from the Microsoft Store.

## Layout

| File | Role |
|---|---|
| `src/ui.*` | Direct2D/DirectWrite immediate-mode UI on a DirectComposition swap chain (Mica shows through), with eased animation |
| `src/app.cpp` | Window, render thread, sidebar, grid, details, viewer, and the export and Add a Mac dialogs |
| `src/video.*` | Media Foundation Media Engine, drawing into a D3D texture that Direct2D draws |
| `src/library.*` | Per-source index (`index.json`), thumbnail cache, worker threads (on-screen first), Live/AAE/edit pairing |
| `src/source.*` | `FolderSource` and `DeviceSource` (WPD) |
| `src/mac.*` | Bonjour discovery, `ssh.exe` sessions running a small POSIX `sh` server, key set-up, and `MacSource` (Photos.sqlite) |
| `src/meta.*` | EXIF / GPS / Apple maker note / XMP / IPTC / HEIF / QuickTime reader |
| `src/image.*` | WIC decode, scale and rotate; JPEG encode; shell thumbnails |
| `src/exporter.*` | Byte-exact copy, naming, folders, and file times |

Settings live in `%LOCALAPPDATA%\CameraRoll\native-settings.json` and the log in `native.log`.
