# `bloodfiles` — Complete Project Handoff (v1.2)

> Purpose: Give any new chat or developer complete context on **`bloodfiles`**, since the original remote Linux conversation is not visible in other chats.

- **Repository:** https://github.com/Akshat-GuptaDev/bloodfiles (`main`, initial code commit `f6a06f5`)
- **Current Version:** `v1.2`
- **Language / Toolchain:** Blood `0.0.26` (`anomalyco/blood`) + Linux C (`clang 18.1.3`, `-O3 -D_GNU_SOURCE -pthread`)
- **Goal:** Build a fast, hardened, `rustyfiles`-inspired (`gelenmedya/rustyfiles` 1.3.4 / 1.3.5) file manager in **Blood**, benchmarked honestly against a single-threaded Rust baseline (`rustfiles_bench`).

---

## 1. What We Did (Version Timeline)

| Version | Key Changes |
| --- | --- |
| **v0.1 – v0.6** | Initial Blood clone of `rustyfiles`: `ls`, `panes`, `search`, `fuzzy`, `preview`, `copy`, `move`, `rename`, `bulk-rename` (regex + `{n}`/`{001}`/`{0001}`), `compare`, `du`, `dups`, `organize`, `zip`, `tar`, persistent `tags`/`bookmarks`/`undo`/`redo`/`session`, `index build/search`, interactive dual-pane `shell`, and initial Linux C FFI accelerator (`native/fast_copy.c`). |
| **v0.7** | Security & stability audit fixes: `O_NOFOLLOW` on both `src` and `dst`, `realpath` self-copy guard (`check_no_self_copy`), embedded NUL rejection, checked `pthread_create` with single-thread fallback, `is_safe_entry_name` in shell (`cp-other`, `mv-other`, `rename`, `rm`), `is_safe_rel_path` in `organize`, lossless `escape_tsv_field` / `unescape_tsv_field`, `delete_duplicate_safe` hard-link (inode/dev) + byte check, Zip Slip / Tar Slip + 256 MiB cap, ANSI stripping in `preview`. |
| **v0.8** | Speed pass: removed `tlen < 32` cap that forced large files onto 1 thread in `copy_tree_mt`, skipped clone/join on non-matching non-dirs in `search_tree`, hoisted `regex.Matcher` outside loop in `bulk_rename_plan_ex`, zero-alloc raw byte-slice scan in `search_name_index`, `sort_rows` benchmarks vs Rust 1t (Blood won **7/9** workloads). |
| **v0.9** | Feature pass (`extras.blood`): XDG Trash (`trash`, `trash-list`, `trash-restore`, `trash-empty` + `"trash"` undo), Git status badges (`ls --git`), pure-Blood `tar.gz` (`std.compress.gzip` + bounded decompress + Tar Slip guard), ASCII DU `--chart`, fuzzy command/bookmark `palette`, auto-growing buffer in `search_tree_native` (up to 64 MiB). Reverted an index-sort experiment in `sort_rows` after benchmarks showed string-cloning regression (`sort_by_size`: 2.96 → 7.71 ms, reverted back to ~3.17 ms). |
| **v1.0** | Multi-scale benchmarks (`flat_1k`, `flat_20k`, `flat_50k`, `tree_10k`, `large_64m`) caught a **5.42 s $O(N^2)$ bug in `find_duplicates`** (`Map.lookup` cloned bucket `Vec<str>` on every insert). Rewrote all 3 stages with flat `KeyPath` sort+group → **58.06 ms (93.3× faster)**. Added `bf_atomic_write_nofollow` (`CVE-2026-152624`-class symlink TOCTOU defense), `posix_fadvise(POSIX_FADV_SEQUENTIAL)` for files `>= 16 MiB`, combined `ls` filters (`--ext`, `--min-size`, `--max-size`, `--tag`), `search --depth N`, `preview <dir>`, `zip update`, and `bench --all`. |
| **v1.1** | Rewrote `files_equal_bytes` to **stream in 64 KiB chunks** (eliminated full-file OOM on large compares). Bounded all `zip_*`, `tar_*`, `targz_*` archive reads with `read_regular_bounded_nofollow(..., DEFAULT_MAX_EXTRACT_BYTES)` (keeping payload caps separate). Hardened Trash: percent-escaped `Path=` in `.trashinfo`, real UTC `DeletionDate` via `bf_now_iso8601`, cross-device `EXDEV` copy+remove fallback. Added `compare --recursive`. Fixed `clone_in_loop` lint warning. |
| **v1.2** | Interactive `shell` parity: added `trash`, `trash-list`, `trash-restore`, `trash-empty`, `palette`, `du --chart`, `preview <dir>`, `compare --content --recursive`. Wired `trash_put` (dropping `blood lint` warnings from 13 → 12). Updated all help/version banners to `v1.2`. Pushed to GitHub repo `Akshat-GuptaDev/bloodfiles`. |

---

## 2. How It Works (Architecture & File Map)

### Build & Dependencies ([package.blood](package.blood))
- Pure-Blood deps: `zip`, `tar`, `fuzzy`, `regex`.
- Native C FFI (currently **Linux-only**): `native/fast_copy.c` compiled with `["-O3", "-D_GNU_SOURCE"]`, linked with `["-pthread"]`.
- Exported FFI symbols:
  - `bf_copy_file_cfr` — single-file `copy_file_range(2)` with 256 KiB `read`/`write` fallback, `O_NOFOLLOW` on both ends, `fchmod`/`futimens`, `posix_fadvise` for files `>= 16 MiB`.
  - `bf_copy_tree_mt` — `d_type`-aware walk, `check_no_self_copy` (`realpath` guard), inode sort (`qsort`), lock-free `pthreads` pool (16-file atomic chunks), single-thread fallback if `pthread_create` fails.
  - `bf_remove_tree_mt` — parallel `pthreads` leaf `unlink` (never follows symlinks) + bottom-up `rmdir`.
  - `bf_search_tree_fast` — unsorted `readdir` + `strstr`; always reports exact needed byte length in `written` so `search_tree_native` auto-grows and retries once (up to 64 MiB).
  - `bf_atomic_write_nofollow` — `O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW` with PID + monotonic clock + atomic counter suffix, `fsync`, and atomic `rename` (refuses symlink targets with `ELOOP`).
  - `bf_now_iso8601` — `gmtime_r` + `strftime` UTC timestamp for XDG Trash `.trashinfo`.

### Source Files
- **`main.blood`** (~1,595 lines): CLI dispatcher, `cmd_*` handlers, interactive dual-pane `run_shell` (handles piped multi-line stdin with a `pending` line buffer), and **6 unit tests** running on `std.sys.MemFs`.
- **`fs_ops.blood`** (~1,436 lines): `list_dir`, `sort_rows` (in-place `rows.sort_by`), `cmp_str`, `search_tree` / `search_tree_depth`, `fuzzy_search`, `build_name_index` / `search_name_index`, `copy_file_fast` / `copy_tree_ex`, `disk_usage`, $O(N \log N)$ `find_duplicates`, `delete_duplicate_safe`, `compare_dirs_ex` / `compare_dirs_recursive`, streaming `files_equal_bytes`, `bulk_rename_plan_ex`, `organize_plan_ex`, `preview_file` / `preview_path`, `zip_*` (incl. `zip_update_bytes`), `tar_*`, `ext_stats`, `find_empty`.
- **`extras.blood`** (~382 lines): XDG Trash (`default_trash_root`, `trash_put_with_date`, `trash_put`, `trash_list`, `trash_restore`, `trash_empty`), Git badges (`git_status_map` via `git -C <dir> status --porcelain`), pure-Blood `tar.gz` (`targz_*`), ASCII DU chart (`format_du_chart`), fuzzy command/bookmark palette (`palette_search`).
- **`state.blood`** (~266 lines): `Workspace`, `TabState`, `UndoEntry`, lossless TSV persistence for `tags.tsv`, `bookmarks.tsv`, `undo.tsv`, `session.tsv`, and `do_undo`/`do_redo` (including `"trash"`).
- **`security.blood`** (~155 lines): `DEFAULT_MAX_EXTRACT_BYTES` (256 MiB), `is_safe_rel_path`, `is_safe_entry_name`, `is_subpath`, `sanitize_terminal_text`, `escape_tsv_field` / `unescape_tsv_field`, `sanitize_tsv_field`, `format_hex_u64`.
- **`native_copy.blood`** (~103 lines): `extern service NativeCopy` + Blood wrappers (`copy_tree_native`, `remove_tree_native`, `search_tree_native`, `atomic_write_safe`, `now_iso8601_str`).
- **`native/fast_copy.c`** (~949 lines): Linux C/`pthreads` accelerator described above.

### Design Constraint to Remember (`MemFs` vs `NativeCopy`)
- Blood library functions (`fs_ops.blood`, `extras.blood`, `state.blood`) stay **pure Blood** (`needs { std.sys.Fs }`) so the **6 unit tests** run deterministically on `std.sys.MemFs` without needing `NativeCopy`.
- Native C acceleration (`NativeCopy`) is provided at the CLI boundary in `main()` for `search`, `copy`, `rm`, `bench`, `zip` (for `zip update`), and `trash` (for `now_iso8601_str`).
- **Gotcha in Blood `0.0.26`:** `std.sys.Uring` is socket-only (`NativeSocketFd`), and `std.tasks.par_for` forbids `needs { Fs }` in its closure — which is why parallel file ops use `native/fast_copy.c`.

---

## 3. Verified State & Benchmarks (Linux VM)

- `blood check` → **`ok: check`**
- `blood test` → **`6/6 passed`** (`failed=0`, `skipped=0`, `refused=0`)
- `BLOOD_CPU=native blood build --opt 3 -o ./bloodfiles` → **`2.4 MB` binary** (clang prints expected `-avx512pf`/`-avx512er`/`-prefetchwt1` ignored-feature warnings on this Xeon).
- `blood lint` → **12 warnings** (no correctness bugs: `empty_catch_swallow` fallbacks on optional reads/parent lookups, plus `unwired_export` on `security.blood`'s superseded `sanitize_tsv_field`).

### Multi-Scale Benchmarks (`bloodfiles` vs single-threaded `rustfiles_bench`, Linux page cache, median of 3)

| Workload | `bloodfiles` | `rustfiles_bench` (1t) | Relative |
| --- | ---: | ---: | --- |
| `flat_1k` `list_no_stat` | 0.584 ms | 0.414 ms *(0.534 sorted)* | 0.71× *(0.91× vs sorted)* |
| `flat_1k` `sort_by_name` | 0.152 ms | 0.059 ms | 0.39× (small-dir overhead) |
| `flat_1k` `search("file_00")` | **0.308 ms** | 0.376 ms | **1.22× faster** |
| `flat_20k` `list_no_stat` | **8.545 ms** | 11.130 ms sorted *(7.469 unsorted)* | **1.30× vs sorted** |
| `flat_20k` `list_stat` | **29.943 ms** | 41.006 ms | **1.37× faster** |
| `flat_20k` `sort_by_size` | **2.964 ms** | 4.082 ms | **1.38× faster** |
| `flat_20k` `sort_by_name` | 3.279 ms | 3.097 ms | ~parity (0.94×) |
| `flat_20k` `search("file_00")` | **4.004 ms** | 6.752 ms | **1.69× faster** |
| `flat_50k` `list_no_stat` | **22.908 ms** | 30.442 ms sorted *(18.924 unsorted)* | **1.33× vs sorted** |
| `flat_50k` `list_stat` | **80.390 ms** | 104.968 ms | **1.31× faster** |
| `flat_50k` `sort_by_size` | **11.996 ms** | 13.281 ms | **1.11× faster** |
| `flat_50k` `sort_by_name` | **9.653 ms** | 11.179 ms | **1.16× faster** |
| `flat_50k` `search("file_00")` | **9.773 ms** | 16.082 ms | **1.65× faster** |
| `tree_10k` `search("report_")` | **2.917 ms** | 3.751 ms | **1.29× faster** |
| `tree_10k` `copy_tree` *(4t mt vs 1t)* | **130.876 ms** | 200.692 ms | **1.53× faster** |
| `tree_10k` `remove_tree` *(4t mt vs 1t)* | **52.656 ms** | 68.638 ms | **1.30× faster** |
| `large_64m` copy (warm median) | 18.659 ms | 18.387 ms | ~parity (disk/cache bound) |

### Feature Benchmarks (`bloodfiles` v1.0+, wall time incl. startup)
- `dups` (`tree_10k`, 10k identical 256 B files): **58.06 ms** *(down from **5,419.09 ms** in v0.9 — **93.3× faster**)*
- `du` (`tree_10k`): **17.23 ms**
- `index build` (`flat_50k`): **30.47 ms** (27.73 ms internal)
- `index search` substr / `--fuzzy` (`flat_50k`): **5.78 ms** / **8.54 ms**
- `zip create` / `list` / `extract` (2k files): **13.91 ms** / **1.97 ms** / **51.11 ms**
- `targz create` / `list` / `extract` (2k files): **15.47 ms** / **5.09 ms** / **59.00 ms**
- `fuzzy` live dir scan (`flat_20k`): **9.08 ms**

### Verified Security Checks
- Self-copy (`src` into subdir of `src`): blocked (`EINVAL` / `ELOOP`).
- `organize --to ../../outside`: blocked (`Invalid argument`).
- `O_NOFOLLOW` `dst` symlink on copy: blocked (`ELOOP`), target stayed `PROTECTED`.
- `zip update` on symlinked archive (`link.zip -> victim.txt`): blocked (`ELOOP`), target stayed `PROTECTED`.
- `zip list` on symlinked archive: blocked (`ELOOP`).
- `trash` with `%` in filename (`my%file.txt`): escaped as `my%25file.txt` in `.trashinfo`, live UTC `DeletionDate`, restored cleanly.
- Shell `rename a.txt ../escape.txt`: blocked by `is_safe_entry_name`.

---

## 4. What Still Needs To Be Done / Next Steps

### High Priority (Windows Laptop Setup)
1. **Clone onto `F:\bloodfiles`:**
   ```powershell
   git clone https://github.com/Akshat-GuptaDev/bloodfiles.git F:\bloodfiles
   ```
2. **Choose Windows run mode:**
   - **WSL2 (Ubuntu):** Works and builds immediately as-is (`blood check`, `blood test`, `BLOOD_CPU=native blood build --opt 3 -o ./bloodfiles`).
   - **Native Windows build (not yet implemented):** `package.blood` only has a `linux: Link` block and `native/fast_copy.c` uses POSIX/Linux APIs (`copy_file_range`, `pthreads`, `O_NOFOLLOW`, `dirent.h`, `realpath`, `gmtime_r`). To build natively on Windows, add either a `windows:` C backend (`CopyFile2`, `CreateFileW`, `FindFirstFileW`, SRW/threads, `GetSystemTime`) or a pure-Blood fallback.

### Medium Priority (Code, Speed & Parity)
3. **Wire `atomic_write_safe` on remaining CLI writes** (currently `zip update` uses `bf_atomic_write_nofollow`, while library helpers keep `std.sys.Fs.write_atomic` for `MemFs` compatibility).
4. **Native `pthreads` conflict policies & copy controls:** currently `--on-conflict skip|keep-both` falls back to single-threaded Blood `copy_tree_ex`; adding `--rate-limit <KB/s>` and resumable transfers would match `rustyfiles`.
5. **Small-folder `sort_by_name` (`flat_1k`)**: optimize byte comparison to close the 0.152 ms vs 0.059 ms gap against Rust at 1k scale.
6. **Parallel hashing** for `find_duplicates` (`> 64 KiB` stage) and `compare --content` on large file sets.
7. **Clean up remaining 12 `blood lint` warnings** (remove superseded `sanitize_tsv_field` if unused, refine `empty_catch_swallow` fallbacks).
8. **Optional LTO / PGO:** requires `ld.lld` installed (`--lto thin`).
9. **Optional CLI features:** full-screen ANSI `tui`, live `inotify` (or Windows `ReadDirectoryChangesW`) index watcher, `tar.gz update`, combined filters + `--depth` inside `fuzzy` / `index search`, and `bench --all` timings for `index`/`zip`/`targz`.

### Out of Scope (compared to desktop `rustyfiles` 1.3.5)
- GPU desktop GUI (`Mica`/`HyperGlass`), Windows Dock / Alt+Tab / Start menu, Explorer/Finder COM & Swift shell hooks, audio waveforms, RAR (`rarchive`) / video / DOCX converters, and 49-language i18n.

---

## 5. Starter Prompt for a New Chat

Copy-paste this into your new chat after opening `F:\bloodfiles`:

> We're continuing work on **`bloodfiles` v1.2** (cloned from `https://github.com/Akshat-GuptaDev/bloodfiles` into `F:\bloodfiles`). Please read `HANDOFF.md` and `README.md` first — they contain the full history, architecture, benchmarks, security checks, and remaining tasks. Let's start by setting up the build/test environment on my Windows laptop (WSL2 vs native Windows backend) and then continue with the next items in `HANDOFF.md`.
