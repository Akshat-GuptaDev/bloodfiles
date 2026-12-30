# bloodfiles v2.0

A fast, standalone, **100% Blood-native** desktop file manager & CLI written in **Blood `0.0.26`** with Win32 / Direct3D 12 / DirectWrite rendering and **8 native C accelerators**. Zero Electron, zero Chromium, zero WebView.

---

## Highlights & Benchmarks (Windows x64)

Measured head-to-head on the same machine against `rustyfiles.exe` (`100.79 MB`):

| Metric | `bloodfiles v2.0` | `rustyfiles` | Difference |
|---|---:|---:|---|
| **GUI binary size** | **`3.89 MB`** | `100.79 MB` | **25.9× smaller** |
| **CLI binary size** | **`2.62 MB`** | — | Standalone single exe |
| **Idle working-set RAM** | **`123.6 MB`** (1 proc) | `186.8 MB` (2 procs) | **34% less RAM** |
| **Cold startup → window** | `1,204.2 ms` | — | Direct3D 12, zero WebView |
| **GUI `Downloads` (341 items)** | `18–28 ms` | — | Instant live sorting |
| **GUI Disk Usage `D:\` (9,338 files, 56 GiB)** | **`93 ms`** | — | 8-slot parallel Win32 |
| **Disk Usage drill-down / cached Back** | **`4.6 ms` / `0.0 ms`** | — | 32-entry snapshot cache |
| **CLI `du D:\` (9,338 files, 56 GiB)** | **`71.1 ms` scan** (`109.6 ms` wall) | — | **4.2× faster** vs pure Blood (`464.9 ms`) |
| **CLI `du F:\bloodfiles`** | **`46.8 ms`** | — | Native fast path |
| **CLI `ls Downloads`** | `72.8 ms` | — | — |
| **CLI `hash` (2.9 MB MP4)** | `40.5 ms` | — | FNV-1a streaming |

---

## Features

### Desktop GUI (`bloodfiles.exe`)
- **Original Obsidian + Rose-Coral (`#e55f73`) + Teal (`#2dd4bf`) + Amber (`#f59e0b`) UI** with crisp vector icons (`ui.canvas`), embedded app icon, and **no background console window** (`WINDOWS_GUI` PE subsystem).
- **Single-Instance Named-Pipe IPC (`\\.\pipe\bloodfiles_v2`):** Opening a folder from File Explorer, Desktop, or the command line opens it directly in a **new tab** of the existing `bloodfiles` window (handles UTF-8 paths via `CommandLineToArgvW`).
- **Command Hub (`Home`):** Live storage summary across all drives, quick `Commands` / `Terminal` / `Browse...` actions, 6-card Power Tools launchpad, Pinned Places, and Storage Drives with **percentage used** and **pie-chart Disk Usage buttons**.
- **Default Sort by Date Modified (newest first)** with clickable `NAME`, `MODIFIED`, `TYPE`, and `SIZE` columns formatted in the user's local timezone via `FileTimeToLocalFileTime`.
- **Multi-Tab, Dual-Pane & Persistent Settings:** Unlimited tabs, side-by-side Dual Pane, List & Grid views, pinned folders, and automatic persistence to `%APPDATA%\bloodfiles_gui_prefs.tsv`.
- **Live As-You-Type Search:** Instant filtering in `Here` (current folder) or `Deep` (recursive subfolder search) with optional **Fuzzy ranking**.
- **Quick Filter Strip:** One-click folder filters (`All | Folders | Docs | Images | Code | Archives`) + `+ Pin`.
- **Native Context Menu Panel:** Right-click any item for a compact panel with top icon action bar, grouped commands, keyboard shortcut hints, color tags, and quick selection actions.
- **Native Windows Clipboard & Multi-Select:** Real Win32 `CF_HDROP` **`Ctrl+C` / `Ctrl+V`** interoperability with Windows Explorer, plus **`Ctrl+M`** multi-select (`Toggle Select` / `Clear Multi-Select` in context menu).
- **The Shelf:** Cross-folder staging basket (`+ Shelf`, `Shelf` sidebar & Inspector tab, `Copy Here`, `Move Here`, `Remove`, `Clear`).
- **Command Palette (`Commands` / `F1`):** Quick command & destination jump bar.
- **Bulk Rename & Auto-Organize:** Live `Find` / `Replace` / `Prefix` / `Suffix` rename preview and extension-based folder organization preview before moving.
- **Non-Blocking Multi-Slot Disk Usage Treemap:**
  - Click any drive's **pie button** to open a **new `Usage:` tab** immediately.
  - Up to **8 independent concurrent background scans** (`FindFirstFileExW` + `FIND_FIRST_EX_LARGE_FETCH` at `THREAD_PRIORITY_BELOW_NORMAL`) so multiple drives scan in parallel with zero `(Not Responding)`.
  - Split ranked list (left) + category-colored **block Treemap** (right).
  - Click any folder block to drill down; **`↑` Up** uses a **32-entry in-memory snapshot cache** for instant (`0.0 ms`) zero-rescan navigation.
- **Universal Inspector & `Space`-Bar Quick Look:**
  - **Click-outside backdrop** or press **`Space` / `Esc`** to close Quick Look immediately.
  - **24-slot in-memory GPU thumbnail LRU cache** for snappy browsing without reloading textures.
  - **Images (`png`, `jpg`, `jpeg`, `webp`, `gif`, `bmp`, `tiff`, `qoi`, `tga`):** Sharp GPU-rendered `720 px` thumbnails via Windows `IShellItemImageFactory` (area-averaged downscaling).
  - **PDFs:** High-DPI page rendering (`720 px` Inspector, **`1024 px` Quick Look**) via Windows 10/11's built-in `Windows.Data.Pdf` engine with **multi-page navigation** (`◀ Prev` / `Page X / Y` / `Next ▶` and `Left`/`Right`/`PageUp`/`PageDown`).
  - **Office Documents (`.pptx`, `.docx`, `.xlsx`):** Live Microsoft Office **`IPreviewHandler`** (`prevhost.exe` out-of-process COM host) with automatic clean extracted text fallback (sorted slide-by-slide text for `.pptx`, paragraphs for `.docx`, sheet names + shared strings for `.xlsx`, plus `.odt`, `.odp`, `.ods`, `.epub`, `.rtf`).
  - **Videos (`.mp4`, `.mkv`, `.mov`, `.avi`, `.wmv`, `.webm`, `.flv`, `.m4v`):** Inline **`MFPlay` (`MFPCreateMediaPlayer`) video player** right inside Quick Look with `Play/Pause`, `-5s / +5s` seek, live `MM:SS / MM:SS`, `Loop`, and `Mute` controls — plus rich media metadata via `SHGetPropertyStoreFromParsingName`.
  - **Archives (`.zip`, `.tar`, `.tar.gz`):** Entry listings.
  - **Text / Code / Binary:** Bounded text reads and hex dump fallback.
- **Power Actions & Safety:**
  - Real **Windows Recycle Bin** integration (`SHFileOperationW` + `FOF_ALLOWUNDO`).
  - **Crash-atomic file copy** (`<dst>.bf_tmp` + `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING)`).
  - Hardened **`Open in Terminal`** (passes working directory directly via `ShellExecuteW` `lpDirectory` — zero shell string interpolation).
  - `Open`, `Show` (Explorer reveal), `Copy Path`, `Duplicate`, `Zip Folder`, `FNV-1a Checksum`, `Empty Folders`, `Duplicate Finder`, `Compare Panes`, `File Types`, `Undo` / `Redo`, and color tags.
- **Categorized & Searchable Settings:**
  - **`Overview`:** 2-column "Most asked" toggle cards + live "Features" status pills.
  - **`bloodfiles and Windows`:** Safe, reversible per-user (`HKCU`) integration toggles (never modifies `HKLM`):
    - **Start with Windows** (`HKCU\...\Run\bloodfiles`)
    - **`"Open in bloodfiles"` right-click folder menu**
    - **Set `bloodfiles` as default folder handler** (registers both `Directory\shell` and `Folder\shell`; toggle off anytime to restore File Explorer)
    - **Auto-play video on Space**
  - **`General`, `Appearance`, `Files`, `Search`, `Preview & Look`, `About`.**

---

## Download & Install (Windows x64)

### Option A — Portable (Zero Install)
1. Download **`bloodfiles-v2.0-windows-x64.zip`** (and optional `.sha256` checksum) from the **[Releases page](https://github.com/Akshat-GuptaDev/bloodfiles/releases/tag/v2.0.0)**.
2. Extract the zip anywhere.
3. Double-click **`bloodfiles.exe`** — launches cleanly with no terminal window.

### Option B — Per-User App Install (Start Menu + Desktop Shortcut, No Admin)
1. Extract **`bloodfiles-v2.0-windows-x64.zip`**.
2. Right-click **`install-bloodfiles.ps1`** → **Run with PowerShell**.
   - Installs to `%LOCALAPPDATA%\Programs\bloodfiles\`.
   - Creates **Start Menu** and **Desktop** shortcuts using the embedded `bloodfiles` icon.
3. To uninstall cleanly (and restore File Explorer defaults):
   ```powershell
   powershell -ExecutionPolicy Bypass -File "$env:LOCALAPPDATA\Programs\bloodfiles\uninstall-bloodfiles.ps1"
   ```

---

## Keyboard Shortcuts

| Key | Action |
|---|---|
| `Space` | Open / close **Quick Look** preview modal |
| `Esc` | Close Quick Look, Command Palette, context menu, drawer, or clear search |
| `Left` / `Right` / `PageUp` / `PageDown` | Previous / next page in Quick Look (multi-page PDFs) |
| `Ctrl + C` / `Ctrl + V` | Copy / paste files via Windows `CF_HDROP` clipboard |
| `Ctrl + M` | Toggle current item in **multi-select** |
| `F1` | Toggle **Command Palette** |
| `F5` | Refresh active folder(s) & preview |
| `Up` / `Down` | Move selection |
| `Alt + Up` | Go to parent folder |
| `Tab` | Switch pane focus (Dual Pane mode) |

---

## Native C Accelerators (8 Engines)

| File | Purpose |
|---|---|
| `native/fast_copy_win.c` | Multithreaded Win32 copy/remove/search, crash-atomic writes (`MoveFileExW`), `ShellExecuteW` open/reveal/terminal, Recycle Bin (`SHFileOperationW`), drive info, WSL enumeration, `bf_format_mtime`, `IShellItemImageFactory` thumbnails, `Windows.Data.Pdf` multi-page renderer, `CommandLineToArgvW` UTF-8 arg reader, reversible `HKCU` Windows integration |
| `native/du_scan_win.c` | 8-slot concurrent background Win32 disk usage scanner (`FindFirstFileExW` + `FIND_FIRST_EX_LARGE_FETCH` at below-normal priority), shared by both GUI Treemap and `bloodfiles-cli.exe du` |
| `native/mft_scan_win.c` | NTFS MFT / USN Journal probe (`CreateFileW(L"\\\\.\\X:")` + `FSCTL_QUERY_USN_JOURNAL` / `FSCTL_ENUM_USN_DATA`); gracefully returns `-5` (`EACCES`) when non-admin |
| `native/preview_host_win.c` | Out-of-process Windows `IPreviewHandler` (`prevhost.exe`) host on a dedicated STA thread for live PowerPoint / Word / Excel previews |
| `native/video_host_win.c` | Inline `MFPlay` (`MFPCreateMediaPlayer`) video/audio host inside Quick Look with transport controls, seek, loop, and mute |
| `native/meta_win.c` | Rich media & file property extraction via `SHGetPropertyStoreFromParsingName` |
| `native/ipc_win.c` | Single-instance named-pipe IPC (`\\.\pipe\bloodfiles_v2`) to open folders in a new tab of the running window |
| `native/clipboard_win.c` | Native Windows `CF_HDROP` clipboard copy/paste bridge |
| `native/fast_copy.c` | Linux native `copy_file_range` + pthreads implementation (with `-ENOSYS` stubs for Windows-only GUI helpers) |

---

## Known Limitations / Roadmap
- **Cursor-anchored right-click menu:** Blood `0.0.26`'s `ui.View.on_right_click<Msg>(mut v, move msg)` does not yet expose pointer `(x, y)` coordinates, so the context menu renders in a fixed panel position until `pkg/ui` exposes cursor coordinates.
- **Full elevated MFT enumeration:** `native/mft_scan_win.c` probes NTFS USN Journal access and falls back cleanly to the multi-threaded `du_scan_win.c` scanner when running without Administrator privileges.

---

## Building from Source

### Prerequisites (Windows x64)
- **Blood `0.0.26`** (`blood.exe` on `PATH`)
- **LLVM / `clang`** (`BLOOD_CC` pointing to `clang.exe`)
- MSVC Build Tools & Windows SDK `10.0.26100.0`

### One-Command Windows Build, Test & Package
```powershell
Set-Location F:\bloodfiles
.\build-win.ps1
```
This runs:
1. `blood pkg lock`
2. `blood check --all-errors`
3. `blood build bloodfiles.gui.main --opt 3 -o bloodfiles.exe`
4. `blood build bloodfiles.main --opt 3 -o bloodfiles-cli.exe`
5. Patches `bloodfiles.exe` PE Subsystem to `WINDOWS_GUI` (no console window)
6. `blood test` (`6/6 passed`)
7. Packages `dist\bloodfiles-v2.0-windows-x64.zip` + `.sha256` checksum

### CLI Usage (`bloodfiles-cli.exe`)
```powershell
.\bloodfiles-cli.exe --help
.\bloodfiles-cli.exe du D:\
```
Run `bloodfiles-cli.exe` for native-accelerated disk usage, fast file operations, hashing, duplicate scanning, bulk rename, and directory comparison.

---

## License
Built with Blood by **Akshat-GuptaDev**.
