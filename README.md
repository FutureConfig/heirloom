# Camera Roll

> **The current version is the native C++ rewrite in [`native/`](native/README.md).** It also
> reads Macs on the network. This folder holds the original WPF / .NET 10 build.

A small native Windows (WPF, .NET 10) browser for the photos on an iPhone.

Windows exposes a plugged-in iPhone as a portable device (WPD/MTP), with folders like
`Internal Storage\202611_a\IMG_7599.HEIC`. Camera Roll reads the device directly and shows
everything as one sorted, grouped, searchable grid. It also opens any normal folder of photos.

## Using it

- Plug in the iPhone, unlock it, tap **Trust**. It appears automatically (plugging in/out is detected).
- **Sort** newest/oldest/name/size/type, **group** by month/day/year/folder, thumbnails **S/M/L/XL**.
- **Filters**: Photos, Videos, Live, Selfies, Screenshots, Panoramas, Edited, Has location.
- **Search** matches file name, folder, camera, lens, dates ("2024", "march", "tuesday"),
  kinds ("live", "selfie", "screenshot"), captions and keywords. All words must match.
- Click = details · Ctrl/Shift-click = multi-select · double-click / Enter = full size viewer.
- Viewer: ←/→ to step, Space plays a Live Photo or pauses video, **I** shows every metadata tag, Esc closes.
- **Export** copies files byte-for-byte (all metadata kept), optionally renamed
  `2024-06-01 14.03.22 IMG_1234.HEIC` and filed into `2024\2024-06\`. Live Photo `.MOV` and
  `.AAE` edit files travel with their photo. Nothing on the phone is ever modified.

`CameraRoll.exe "D:\Some\Folder"` opens a folder directly.
`CameraRoll.exe --probe [outDir]` writes a diagnostic report for the first connected device.

## How it works

| File | Role |
|---|---|
| `Sources.cs` | `DeviceSource` (WPD via the MediaDevices package) and `FolderSource` |
| `Library.cs` | Per-source index + thumbnail cache, on-screen-first loading, background indexing, Live/AAE/edit pairing |
| `MetaReader.cs` | EXIF / GPS / Apple maker note / XMP / IPTC / QuickTime via MetadataExtractor |
| `Imaging.cs` | WIC decoding (HEIC via the Store HEIF+HEVC extensions), orientation, shell thumbnails for video |
| `Exporter.cs` | Byte-exact copy with date naming and year/month folders |
| `MainWindow.*` | Grid (row-virtualised), details panel, viewer |

- iPhones are slow to *list* over USB (~30 ms per file, an iPhone limit, not ours), so the
  first visit streams in newest month first. The index is cached in
  `%LOCALAPPDATA%\CameraRoll\<device>\index.json`, so later visits are instant and re-check
  in the background.
- Each photo is read once (~0.2 s over USB) for its metadata and a 420 px thumbnail, then
  remembered. On-screen items always jump the queue; the rest fills in newest-first.
- Videos on the phone use the phone's own thumbnail; their full metadata (duration,
  location) is read when you open them, since indexing would mean pulling every video.
- Full-size files fetched for viewing are cached under `%LOCALAPPDATA%\CameraRoll\files`
  (trimmed to 4 GB at startup).
- HEIC decoding needs **HEIF Image Extensions** and **HEVC Video Extensions** from the Microsoft Store.
  The HEIF decoder applies rotation itself; EXIF orientation is applied for JPEG/PNG.

## Build

```
dotnet build
dotnet publish -c Release -o publish
```

`publish\CameraRoll.exe` is the whole app: one portable, self-contained exe with no installer
and no .NET install needed. Copy it anywhere and run it. Settings and caches live in
`%LOCALAPPDATA%\CameraRoll`.
