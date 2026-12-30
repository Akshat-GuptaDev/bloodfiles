# bloodfiles v2.0

A fast, standalone, **100% Blood-native** desktop file manager & CLI written in **Blood `0.0.26`** with Win32 / Direct3D 12 / DirectWrite rendering and native C accelerators. Zero Electron, zero Chromium, zero WebView.

---

## Features

### Desktop GUI (`bloodfiles.exe`)
- **Original Obsidian + Rose-Coral + Teal UI** with crisp vector icons (`ui.canvas`), embedded app icon, and **no background console window** (`WINDOWS_GUI` PE subsystem).
- **Command Hub (`Home`):** Live storage summary across all drives, quick `Commands` / `Terminal` / `Browse...` actions, 6-card Power Tools launchpad, Pinned Places, and Storage Drives with **percentage used** and **pie-chart Disk Usage buttons**.
- **Default Sort by Date Modified (newest first)** with clickable `NAME`, `MODIFIED`, `TYPE`, and `SIZE` columns formatted in the user's local timezone.
- **Multi-Tab & Dual-Pane Browsing:** Open unlimited tabs, toggle side-by-side Dual Pane, switch between List & Grid views, and pin custom folders.
- **Live As-You-Type Search:** Instant filtering in `Here` (current folder) or `Deep` (recursive subfolder search) with optional **Fuzzy ranking**.
- **Quick Filter Strip:** One-click folder filters (`All | Folders | Docs | Images | Code | Archives`) + `+ Pin`.
- **The Shelf:** Cross-folder staging basket (`+ Shelf`, `Shelf` sidebar & Inspector tab, `Copy Here`, `Move Here`, `Remove`, `Clear`).
- **Command Palette (`Commands` / `F1`):** Quick command & destination jump bar.
- **Bulk Rename:** Live `Find` / `Replace` / `Prefix` / `Suffix` preview with safe `Apply` count.
- **Auto-Organize:** Preview grouping files by extension into subfolders before moving.
- **Non-Blocking Multi-Slot Disk Usage Treemap:**
  - Click any drive's **pie button** to immediately open a **new `Usage:` tab**.
  - Runs up to **8 independent concurrent background scans** (`FindFirstFileExW` + `FIND_FIRST_EX_LARGE_FETCH` at `THREAD_PRIORITY_BELOW_NORMAL`) so `C:\` and `E:\` scan in parallel with zero `(Not Responding)`.
  - Split ranked list (left) + category-colored **block Treemap** (right).
  - Click any folder block to drill down; **`↑` Up** uses an **in-memory snapshot cache** for instant (`0.0 ms`) zero-rescan navigation.
- **Universal Inspector & `Space`-Bar Quick Look:**
  - **Images (`png`, `jpg`, `jpeg`, `webp`, `gif`, `bmp`, `tiff`, `qoi`, `tga`):** Real GPU-rendered `720 px` thumbnails via Windows `IShellItemImageFactory`.
  - **PDFs:** Real high-DPI page rendering (`720 px` Inspector, **`1024 px` Quick Look**) via Windows 10/11's built-in `Windows.Data.Pdf` engine with **multi-page navigation** (`◀ Prev` / `Page X / Y` / `Next ▶` and `Left`/`Right`/`PageUp`/`PageDown`).
  - **Office Documents (`.pptx`, `.docx`, `.xlsx`):** Live Microsoft Office **`IPreviewHandler`** (`prevhost.exe` out-of-process COM host) inside the Inspector, with automatic clean extracted text fallback (sorted slide-by-slide text for `.pptx`, paragraphs for `.docx`, sheet names + shared strings for `.xlsx`, plus `.odt`, `.odp`, `.ods`, `.epub`, `.rtf`).
  - **Videos (`.mp4`, `.mkv`, `.mov`, `.avi`, `.wmv`, `.webm`, `.flv`, `.m4v`):** Real frame thumbnail + clean metadata + `Play Video` button (and optional `Auto-play video on Space` toggle in Settings).
  - **Archives (`.zip`, `.tar`, `.tar.gz`):** Entry listings.
  - **Text / Code / Binary:** Bounded text reads and hex dump fallback.
- **Power Actions:** `Open`, `Show` (Explorer reveal), `Terminal` (PowerShell in active folder), `Copy Path` (Win32 clipboard), `Duplicate`, `Zip Folder`, `FNV-1a Checksum`, `Empty Folders`, `Duplicate Finder`, `Compare Panes`, `File Types`, `Trash` (restore / empty), `Undo` / `Redo`, and color tags.
- **Categorized & Searchable Settings:**
  - **`Overview`:** 2-column "Most asked" toggle cards + live "Features" status pills.
  - **`bloodfiles and Windows`:** Safe, reversible per-user (`HKCU`) integration toggles:
    - **Start with Windows** (`HKCU\...\Run\bloodfiles`).
    - **`"Open in bloodfiles"` right-click folder menu**.
    - **Set `bloodfiles` as default folder handler** (toggle off anytime to restore File Explorer; never modifies `HKLM`).
    - **Auto-play video on Space**.
  - **`General`, `Appearance`, `Files`, `Search`, `Preview & Look`, `About`.**

> **Platform Note (Video Playback):** Blood `0.0.26` does not ship an embedded GPU video/audio decoder, and Windows does not register an `IPreviewHandler` for `.mp4`/`.mkv` by default. Quick Look displays a crisp video frame thumbnail and metadata with a `Play Video` button (and optional auto-open in your default media player).

---

## Download & Install (Windows x64)

### Option A — Portable (Zero Install)
1. Download **`bloodfiles-v2.0-windows-x64.zip`** from Releases (or run `.\build-win.ps1` locally to generate it in `dist\`).
2. Extract the zip anywhere.
3. Double-click **`bloodfiles.exe`** — launches cleanly with no terminal window.

### Option B — Per-User App Install (Start Menu + Desktop Shortcut, No Admin)
1. Extract **`bloodfiles-v2.0-windows-x64.zip`**.
2. Right-click **`install-bloodfiles.ps1`** → **Run with PowerShell**.
   - Installs to `%LOCALAPPDATA%\Programs\bloodfiles\`.
   - Creates **Start Menu** and **Desktop** shortcuts using the embedded `bloodfiles` icon.
3. To uninstall cleanly (and restore File Explorer defaults), run:
   ```powershell
   powershell -ExecutionPolicy Bypass -File "$env:LOCALAPPDATA\Programs\bloodfiles\uninstall-bloodfiles.ps1"
   ```

---

## Keyboard Shortcuts

| Key | Action |
|---|---|
| `Space` | Open / close **Quick Look** preview modal |
| `Esc` | Close Quick Look, Command Palette, drawer, or clear search |
| `Left` / `Right` / `PageUp` / `PageDown` | Previous / next page in Quick Look (multi-page PDFs) |
| `F1` | Toggle **Command Palette** |
| `F5` | Refresh active folder(s) & preview |
| `Up` / `Down` | Move selection |
| `Alt + Up` | Go to parent folder |
| `Tab` | Switch pane focus (Dual Pane mode) |

---

## Native C Accelerators

| File | Purpose |
|---|---|
| `native/fast_copy_win.c` | Multithreaded Win32 copy/remove/search, atomic writes, `ShellExecuteW` open/reveal/terminal, clipboard, drive info, WSL enumeration, `bf_format_mtime`, `IShellItemImageFactory` thumbnails, `Windows.Data.Pdf` multi-page renderer, reversible `HKCU` Windows integration |
| `native/preview_host_win.c` | Out-of-process Windows `IPreviewHandler` (`prevhost.exe`) host on a dedicated STA thread for live PowerPoint / Word / Excel previews |
| `native/du_scan_win.c` | 8-slot concurrent background Win32 disk usage scanner (`FindFirstFileExW` + `FIND_FIRST_EX_LARGE_FETCH` at below-normal priority) |
| `native/fast_copy.c` | Linux native `copy_file_range` + pthreads implementation (with `-ENOSYS` stubs for Windows-only GUI helpers) |

---

## Building from Source

### Prerequisites (Windows x64)
- **Blood `0.0.26`** (`blood.exe` on `PATH`)
- **LLVM / `clang`** (`BLOOD_CC` pointing to `clang.exe`)
- MSVC Build Tools & Windows SDK `10.0.26100.0`

### One-Command Windows Build & Package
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
6. `blood test`
7. Packages `dist\bloodfiles-v2.0-windows-x64.zip`

### CLI Usage (`bloodfiles-cli.exe`)
```powershell
.\bloodfiles-cli.exe --help
```
Run `bloodfiles-cli.exe` for fast terminal-based file operations, hashing, duplicate scanning, disk usage, bulk rename, and directory comparison.

---

## License
Built with Blood by **Akshat-GuptaDev**.
