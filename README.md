# bloodfiles (v1.2)

A fast, hardened, `rustyfiles`-inspired dual-pane file manager written in the [Blood](https://github.com/anomalyco/blood) programming language (`v0.0.26`), paired with a Linux C/`pthreads` native accelerator (`native/fast_copy.c`).

## Features

- **Interactive Dual-Pane Shell (`bloodfiles` / `bloodfiles shell [dir]`):**
  - Tabs, dual panes (`left`/`right`/`toggle`), archive browsing (`zip`, `tar`, `tar.gz`)
  - Persistent color tags, bookmarks, undo/redo (including `trash`), and session save/load
  - `preview <file|dir>`, `compare [--content] [--recursive]`, `trash`, `trash-list`, `trash-restore`, `trash-empty`, `palette <query>`, `du [top_n] [--chart]`, `dups`, `tag`, `bookmark`, `rm`
- **Direct CLI Commands:**
  - `ls <dir|archive>` with `--sort name|size|kind|mtime`, `--reverse`, `--no-stat`, `--git`, `--ext`, `--min-size`, `--max-size`, `--tag`, `--limit`
  - `search <dir> <query> [--depth N] [--limit N]` (unlimited depth uses native unsorted `readdir` + `strstr` with auto-growing buffer)
  - `fuzzy <dir> <query> [--limit N]` and persistent `index build <dir>` / `index search <query> [--fuzzy]`
  - `preview <file|dir> [--lines N]` (ANSI-sanitized text preview + bounded directory summary)
  - `copy <src> <dst> [--on-conflict replace|skip|keep-both] [--verify] [--threads N]`
  - `move`, `rename`, `bulk-rename [--find|--regex|--prefix|--suffix|--seq|--apply]`, `organize`
  - `compare <left> <right> [--content] [--recursive]` (streaming 64 KiB byte-for-byte comparison)
  - `du <dir> [--top N] [--chart]`, `dups <dir>` ($O(N \log N)$ flat sort-and-group), `dedup-rm <dup> <keep>`
  - `zip list|create|extract|update`, `tar list|create|extract`, `targz list|create|extract`
  - `trash <path>`, `trash-list`, `trash-restore <name>`, `trash-empty` (escaped `.trashinfo`, real UTC timestamp, `EXDEV` copy+remove fallback)
  - `palette <query>`, `checksum <file>`, `stats <dir>`, `find-empty <dir>`, `bench <dir> [--copy-to <dst>] [--query <q>] [--threads N] [--all]`

## Security Hardening

- **Zip Slip & Tar Slip** protection (`is_safe_rel_path`) + 256 MiB bounded extraction (`DEFAULT_MAX_EXTRACT_BYTES`).
- **Bounded, symlink-safe archive reads** (`read_regular_bounded_nofollow`).
- **CVE-2026-152624-class TOCTOU protection** on `zip update` via `bf_atomic_write_nofollow` (`O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW` with PID + monotonic clock + atomic counter suffix, `fsync`, and atomic `rename`).
- **`O_NOFOLLOW`** on both source and destination in `native/fast_copy.c`, self-copy `realpath` guard, embedded NUL rejection, and `is_safe_entry_name` checks in shell/rename operations.
- **Lossless TSV escaping** (`escape_tsv_field` / `unescape_tsv_field`) for state files and `.trashinfo` `Path=` (prevents newline header injection).
- **Safe duplicate deletion** (`delete_duplicate_safe`) checks distinct regular files, inode/dev hard-link identity, and streaming byte-for-byte equality.

## Project Structure

- `package.blood` / `package.lock` — package manifest, pure-Blood deps (`zip`, `tar`, `fuzzy`, `regex`), Linux FFI link config
- `main.blood` — CLI dispatch, interactive dual-pane shell, and unit tests (`6/6` passing on `MemFs`)
- `fs_ops.blood` — listing, sorting, search, indexing, streaming compare, $O(N \log N)$ `find_duplicates`, `zip`/`tar`, bulk rename, organize, preview
- `extras.blood` — XDG Trash, Git status badges, pure-Blood `tar.gz`, DU ASCII chart, fuzzy command palette
- `state.blood` — `Workspace`, tabs, tags, bookmarks, persistent undo/redo & session state
- `security.blood` — path validation, terminal sanitization, TSV escaping, hex formatting
- `native_copy.blood` / `native/fast_copy.c` — Linux C accelerator (`copy_file_range`, `posix_fadvise`, `pthreads` copy/remove, unsorted `readdir` search, `bf_atomic_write_nofollow`, `bf_now_iso8601`)

## Build & Test (Linux / WSL2)

Requires Blood `0.0.26` and `clang` / `gcc`.

```bash
blood check
blood test
BLOOD_CPU=native blood build --opt 3 -o ./bloodfiles
./bloodfiles version
```

### Windows Note

`native/fast_copy.c` uses Linux-specific APIs (`copy_file_range`, `pthreads`, `O_NOFOLLOW`, `dirent.h`, `gmtime_r`) and `package.blood` currently configures `linux: Link`. On Windows:
- Clone to `F:\bloodfiles`: `git clone https://github.com/Akshat-GuptaDev/bloodfiles.git F:\bloodfiles`
- Build and run inside **WSL2 (Ubuntu)**, or add a `windows:` backend / pure-Blood fallback for native Windows builds.

## Highlights from Benchmarks (Linux VM, `bloodfiles` vs single-threaded Rust baseline)

- `dups` (`tree_10k`, 10k identical 256 B files): **58.06 ms** (down from 5,419 ms after fixing $O(N^2)$ bucket cloning — **93.3× faster**)
- `flat_20k` (median of 3): `list_no_stat` **8.55 ms** vs 11.13 ms sorted, `list_stat` **29.94 ms** vs 41.01 ms, `sort_by_size` **2.96 ms** vs 4.08 ms, `search("file_00")` **4.00 ms** vs 6.75 ms
- `tree_10k` copy/remove (4t `pthreads` vs 1t Rust): `copy_tree` **130.9 ms** vs 200.7 ms, `remove_tree` **52.7 ms** vs 68.6 ms
