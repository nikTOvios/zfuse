# zfuse

**A lossless compressor built for file trees** — pure C, single executable, zero third-party dependencies.

> 📄 [Silesia benchmark report](docs/zfuse-Silesia基准报告.md) — compression data from v1.3.0 with raw numbers and reproduction steps
> 📄 [v1.4.0 → v1.6.0 implementation report](docs/zfuse-v1.4-v1.6-implementation-report.en.md) · [中文版](docs/zfuse-优化实施详细报告-v1.4-v1.6.md) — review items, benchmarks, tests and deferred design work
> 📄 [Work report](docs/zfuse-full-work-report.en.md) · [Audit report](docs/zfuse-严格审计报告.md) — historical, describing the old multi-engine release bundle

[中文](README.md) | **English**

[![C](https://img.shields.io/badge/language-C-blue.svg)]()
[![Platform](https://img.shields.io/badge/platform-Windows-lightgrey.svg)]()
[![License](https://img.shields.io/badge/license-MIT-green.svg)]()

---

## In one sentence

**On the Silesia corpus (211,938,580 bytes), L5 reaches 4.3281x, beating 7-Zip -mx5 while being 2.29x faster; since v1.4.0 extraction is block-parallel — L5 extracts in 1.10 s (was 9.23 s) and L1 in 0.09 s.**

---

## What is in this repository

| Path | Contents |
|---|---|
| `src/zfuse-core.c` | Main program: pack + compress, five levels; parallel extraction pipeline |
| `src/zfuse-crypto.c` / `src/zfuse-crypto.h` | Crypto primitives: AES-256-CTR, HMAC-SHA256, PBKDF2-HMAC-SHA256 (pure C; randomness from Windows CNG) |
| `src/zfuse-bwt.c` / `src/zfuse-bwt.h` | BWT block mode (used by L4 / L5) |
| `src/zfuse-pack.c` | Standalone fast packer (PACK1 plaintext / PAK2 encrypted, `.pak`), pack only, no compression |
| `gui/zfuse_gui.py` | English-first bilingual (English / 简体中文) GUI with a Settings window (language, default level/threads, overwrite confirmations) driving `zfuse-core` (five levels) and `zfuse-pack` (pack only), with a password box |
| `regress.py` | Regression suite (176 checks) |
| `zfuse_manifest.py` | Sidecar manifest tool: `make` writes a JSON manifest of paths/types/sizes/SHA-256, `check` compares item by item (post-create verification) |
| `build.ps1` | One-command build: compile → freeze GUI → regression → checksums → zip |
| `packaging/README.txt` | Readme template inside the distribution zip |
| `bench_verify.py` | Full SHA256 round-trip verification |
| `bench_silesia.py` | Silesia corpus benchmark: restore verification, unique work dir, `--standard`, non-zero exit on failure |
| `bench_ab.py` | A/B benchmark: levels, AB/BA alternation, failure rejection, digest consistency |

### ⚠️ About the "five-engine release bundle"

The old README and old `gui/zfuse_gui.py` mentioned four extra engines (`zfuse-mid` / `zfuse-opt` / `lcmx` / `lcmxn_v3`) plus `precomp.exe` under the `引擎\` directory of the release bundle. **Their source is not in this repository** and their numbers cannot be reproduced from here. The current `gui/zfuse_gui.py` only drives `zfuse-core` and `zfuse-pack`.

**Every number in this README is about `src/zfuse-core.c` only.**

---

## Changes in v1.6.0

- **Rewritten interface (English-first · bilingual)**: a new tkinter layout — dark header (brand, status pill, ⚙ Settings) + left cards for Source/Destination, Options and Actions + right live log + a full-width six-cell result strip (Original size / Archive size / Ratio / Saved / Speed / Elapsed). English is the default; the Settings window switches to Simplified Chinese and every label, hint, dialog and log prefix updates immediately after saving
- **Settings window**: language (English / 简体中文), default compression level, default threads (0 = auto, all logical cores capped at 24), confirm before overwriting an archive, confirm before extracting into a non-empty folder; written atomically to `%APPDATA%/zfuse/settings.json` with fallback to defaults when missing or corrupt; passwords are never stored
- **Layout fixes**: results moved to a full-width bottom strip so they are no longer pushed out of the window; source/destination buttons are packed from the right and no longer clipped by the card; field labels, engine segment buttons and the thread hint no longer truncate; the log scrollbar is visible again; the header status pill shows `Ready` from the first frame and the idle Stop button is grey; fixed the engine-selector method being shadowed by the progress method (clicking an engine button could raise)
- **Kept from the v1.5.0 GUI work**: 300 ms debounced scan with request IDs, queue-driven UI updates (80 ms drain, max 300 events), 400-line log cap, default threads capped at 24, final state never overwritten by `set_busy(False)`, cancel via terminate + taskkill with temp cleanup
- **Version and verification**: `zfuse-core --version` / `zfuse-pack --version` now report `1.6.0`; `build.ps1` defaults to v1.6.0; the archive format and compression code are unchanged, so the Silesia benchmark and 176-check regression come from the same C sources as v1.5.0 (only the version string changed); the layout was checked at 1100×900 on a 150% DPI 2560×1600 desktop with English/Chinese/Settings screenshots plus a real compress/extract smoke test

### v1.5.0

- **CLI contract**: `probe` (read-only identification), `test` (full structure/length verification; writes nothing, creates no directories), `list` (lists directories/files and sizes), `--version`; `c`/`d`/`test`/`list` accept `--threads N` (same as the legacy positional thread count); `c` accepts the experimental `--no-bwt`; `c`/`d`/`test` accept `--json` (line-delimited progress/finish events). Integers are parsed strictly (`"4abc"` is no longer 4; bad thread counts warn and fall back; bad levels fail before any output exists)
- **Stricter decoding**: the range decoders (LZ blocks and BWT blocks) no longer feed zero bytes when input is exhausted — they flag an error and extraction/`test` fails; 9/9 compressible boundary samples reject truncation in the BWT self-test
- **Packer**: `probe`/`test`/`list`/`--version` and encrypted PAK2 support (password + per-chunk HMAC); `test` strictly rejects the trailing bytes old builds left from preallocation, `d` tolerates and warns, `list` tolerates
- **Compression-side concurrency and memory**: effective threads are capped by the block count (`threads=effective (requested N)`); slot count is `min(blocks, 32, threads+2)`; threads/slots shrink to fit a budget of 50% of physical RAM (clamped to 256 MiB–8 GiB); BWT tries are gated by a concurrency permit (permits only make blocks wait, never change output). The summary prints effective threads, slots, estimated peak memory and BWT workers; a one-block L4 job now uses 1 slot / 1 thread instead of the fixed 32 slots / 24 threads
- **I/O and ordering**: each reader thread keeps a 4-slot handle cache (no repeated CreateFile/Close for a file spanning blocks); the similarity ordering's linear argmax became an indexed binary heap with the same tie order as before (Silesia output comparable), stale per-class scores/signature counts are cleared, signature threads obey `--threads`, and allocation/thread-creation failures abort cleanly
- **Encoder details**: `parse_block` updates the rep state from the actually encoded distance (same classification as `encode_block_rc`; `ZFUSE_REP_LOG=1` reports fixed mismatches) — Silesia L2/L3/L4 shrink by 17,434 / 14,357 / 7,325 bytes, L1/L5 unchanged; the BWT trial cap is tightened to `cl-1` (early stop, winning output unchanged); `ZFUSE_BWT_LOG=1` logs per-block LZ/BWT sizes and winners
- **BWT self-test fixes (Q03)**: `nSym` is no longer filled with the 16-bit probability init (0x04000400); the final run is counted (all-same block = 1 run); file tests cover the tail block, report decoded vs raw-fallback bytes and check `ferror`; boundary samples are deterministic/compressible with truncation assertions; 16 MiB boundary sizes are asserted; diagnostics now affect the exit code; encoder `col` leak and 8 timing-variable warnings fixed
- **GUI (rest of 7.1)**: 300 ms debounce + increasing request IDs for path scanning; worker threads only push events to a queue and all Tk updates happen on the main thread (drained every 80 ms, max 300 events); log keeps the last 400 lines; default thread count clamped to 24; `set_busy(False)` no longer overwrites the final state with ready/0%; cancel terminates then `taskkill /F` and cleans temp objects; scan copy now shows “Scanning… N items found · …”
- **Benchmark/verification scripts (Q02)**: `bench_ab.py` rewritten (per-config level, AB/BA alternation, records params/status/time/size/SHA-256, invalidates failures/empty output, never divides by zero, unique temp dir); `bench_silesia.py` rewritten (default `build/zfuse-core.exe`, one corpus list for both scopes, unique child work dir refused inside the corpus, `--standard` validates the 12 Silesia files, `--compress-only`/`--no-verify`, full restore verification, SKIP only for explicit `--skip-*`, non-zero exit on mandatory failures); new `zfuse_manifest.py` (sidecar JSON manifest: paths/types/sizes/SHA-256 with `make`/`check`; catches same-size rewrites, extra dirs, missing files)
- **Build pipeline (Q04)**: `build.ps1` now runs Python syntax checks, the crypto self-test (FIPS-197 / RFC 4231 / PBKDF2 vectors) and the BWT self-test after compiling; after zipping it extracts the final ZIP, re-checks `SHA256SUMS.txt`, runs the GUI self-test and the regression suite again; writes an external `.zip.sha256`; `-SkipGui` removes the GUI entries from the README template and `-SkipTests` marks the package as an unverified dev build
- **Regression suite**: 142 → 176 checks; lock tests are reported as SKIP (with correct ctypes handle types); new checks for the CLI contract, JSON, `--no-bwt`, identical output with 1/2/4 threads, manifest, packer trailing-byte policy, old-archive compatibility; the work dir is refused if it contains the repository
- **Compatibility**: the plaintext format interoperates with older versions; v1.4.1 extracts v1.5.0 archives (L4/L5 verified); stricter decoding passes all old samples
- Still design-stage (not shipped): the section 9 next-generation format (outer magic / per-block checks / index / per-file extraction / streaming) and a full module split of `zfuse-core.c` (the review requires a design review first); the section 6 per-level parameter sweeps (chain depth, BT4 depth, DP windows, candidate counts) remain for controlled experiments

### v1.4.1

- **Fixed GUI archive detection**: `zfuse-core` gained a read-only `probe <archive>` (decodes the first frame to verify plaintext `ZPK2`, validates the encrypted `ZPK3` header structure; writes nothing, needs no password). The GUI calls `probe` for unknown prefixes, so plaintext `.zp` (all five levels), encrypted `.zp`, `PACK1` and `PAK2` dispatch to the right program. GUI self-test now creates real archives and checks five levels + encrypted + pack + round-trips
- **Transactional output**: compression writes a sibling temp file `<out>.zfuse-tmp-<pid>-<rnd>`, flushes/truncates/closes it, and only then renames it into place; failures and aborts remove only the temp file and leave any existing target untouched. **Existing output files and non-empty output directories are refused unless `-y` is passed**; output equal to the source or inside the source directory is rejected (including hard links/aliases via volume serial + file index)
- **Staged extraction**: a missing or empty target directory gets a sibling staging directory that is renamed into place only after full success; failures leave nothing behind. Merging into a non-empty directory requires `-y` (not atomic; the GUI warns explicitly)
- **Packer fixes**: `out_finish` / `out_abort` split, final flush/close/truncate results all checked (a failed last write can no longer report success); PACK1 file length always equals the serialized-size formula
- **Enumeration and attributes**: `scan_dir` / `scan` distinguish empty directories from enumeration failures; `FindNextFileW` errors, over-long paths, depth limit and reparse points (junctions / symlinks) all fail loudly; single-file attribute read failure no longer continues with size 0
- **Path and header validation**: reserved device names (CON/PRN/AUX/NUL/COM1-9/LPT1-9), ambiguous trailing dot/space, Windows-invalid/control characters and invalid UTF-8 are rejected; the header rejects duplicate names (case-insensitive), file/directory name clashes, files blocking child paths and unexplained trailing bytes; 4,000,000 entry cap and a free-disk-space check
- **`bench_verify.py`**: compares directory sets, file key sets and sizes, and reports enumeration failures separately (an empty directory renamed no longer slips through)
- **Regression suite**: 84 → 142 checks (probe, transactions preserving old targets, staging/merge, lock failure, reserved/malicious names, header conflicts, cross-frame header, reparse points, real GUI dispatch, verifier script)
- v1.3.0 and v1.4.0 changes are in git history and below

### v1.4.0

- **Archive encryption**: `ZPK3` (.zp) / `PAK2` (.pak) containers. PBKDF2-HMAC-SHA256 (600,000 rounds, 16-byte random salt) derives 64 bytes (32 encryption key + 32 MAC key). Each frame is encrypted with AES-256-CTR, then authenticated with HMAC-SHA256 (tag covers frame index, frame header and ciphertext — encrypt-then-MAC). The password is read from `ZFUSE_PASS` or via the `-e` no-echo prompt; **never from the command line**
- **Parallel extraction**: reader thread → N decoder threads (verify / decrypt / decompress / BCJ) → main thread writes blocks in frame order. In-flight buffer budget is 1 GiB; decryption and decompression run in parallel together
- **Faster extraction** (full Silesia, 24 threads): L1 0.37→0.09 s (4.1x), L2 2.75→0.26 s (10.6x), L3 2.59→0.31 s (8.4x), L4 14.24→2.33 s (6.1x), L5 9.23→1.10 s (8.4x)
- **Security hardening**: extracted paths are validated (absolute paths, drive letters/colons, `.`/`..` components, empty components and NUL are rejected; directories are created only after the whole header validates); `cl==0` frames are rejected (old builds dereferenced a null pointer); empty archives are rejected; each frame is checked against `rl <= bsz`; the packer got the same path validation, a fix for an infinite loop when `WriteFile` fails, and truncates the preallocated tail at close; builds use `-fstack-protector-strong` and `DYNAMICBASE / NXCOMPAT / HIGHENTROPYVA`
- **GUI**: new password box (toggle visibility), recognizes `ZPK3` / `PAK2`, passes the password only via child environment; extracting an encrypted archive with an empty box prompts for the password
- **Regression suite**: 34 → 84 checks (encrypted round-trips, wrong password, tampered ciphertext/tag, truncation, default iteration count, malicious paths, malformed frames, encrypted packer and multi-chunk)
- **Compatibility**: the plaintext archive format is unchanged — for the same inputs v1.4.0 and v1.3.0 produce byte-identical plaintext `.zp` files; the new build reads old archives, old builds reject ZPK3 / PAK2 as bad format
- v1.3.0 changes (Unicode entry points, level validation, packer silent-skip fix, GUI rewrite, …) are in git history

---

## Build

```bash
gcc -O3 -Wall -Wextra -fstack-protector-strong -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va -I src -o build/zfuse-core.exe src/zfuse-core.c src/zfuse-bwt.c src/zfuse-crypto.c -lshell32 -lbcrypt
gcc -O3 -Wall -Wextra -fstack-protector-strong -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va -o build/zfuse-pack.exe src/zfuse-pack.c src/zfuse-crypto.c -lshell32 -lbcrypt
```

Only Windows system libraries are used: `shell32` (`CommandLineToArgvW`) and `bcrypt` (`BCryptGenRandom` as randomness source). No third-party code: AES-256, SHA-256, HMAC and PBKDF2 are implemented in `src/zfuse-crypto.c`; compile that file with `-DZFUSE_CRYPTO_TEST` for its self-test (FIPS-197 AES-256, RFC 4231 HMAC, PBKDF2 vectors, container header and tag).

One command builds the distribution (needs Python 3 + PyInstaller):

```powershell
.\build.ps1
```

It compiles both programs and runs Python syntax checks, the crypto self-test and the BWT self-test, freezes the GUI, assembles `dist/zfuse-win64-v1.6.0/`, runs the GUI self-test and the regression suite, writes `SHA256SUMS.txt` and creates the zip, then extracts the final ZIP into a temp directory and re-checks its checksums, GUI self-test and regression suite once more.

---

## Usage

```
zfuse-core.exe c <folder|file> <archive.zp> [threads] [level] [-e] [-y] [--no-bwt] [--json]
zfuse-core.exe d <archive.zp> <outdir> [threads] [-y] [--json]
zfuse-core.exe probe <archive>
zfuse-core.exe test <archive> [--threads N] [--json]
zfuse-core.exe list <archive> [--threads N]
zfuse-core.exe --version

zfuse-pack.exe c <folder|file> <archive.pak> [-e] [-y]
zfuse-pack.exe d <archive.pak> <outdir> [-y]
zfuse-pack.exe probe|test|list <archive>
zfuse-pack.exe --version
```

- Threads default to all logical cores, capped at 24; an invalid value prints a warning and falls back to all cores (`d` accepts an optional thread count too)
- Level 1..5, default 1; out-of-range values exit with an error and leave no output file
- **Extraction needs no level** — the configuration is stored in the archive header
- `zfuse-pack` does not compress; it is very fast and suited for temporary archives. Its paths are limited by `MAX_PATH`
- `-y`: overwrite an existing archive or extract into a non-empty directory (refused by default to protect existing files). Compression writes a sibling `<out>.zfuse-tmp-…` file and renames it on success; extraction into a new/empty directory uses a staging directory renamed on success, so failures leave nothing behind
- `probe` identifies an archive read-only: prints `ZPK2` (plaintext) or `ZPK3` (encrypted) and exits 0; writes nothing and needs no password; the packer prints `PACK1` / `PAK2`
- `test` decodes the whole archive and verifies lengths, structure and totals (writes nothing, creates no directories); plaintext only claims "structure verified", encrypted archives also verify every frame's HMAC; the packer's `test` strictly rejects trailing bytes left by old preallocation, while `d` tolerates and warns
- `list` prints `D<TAB>path` (directories) and `F<TAB>size<TAB>path` (files); encrypted archives need the password; build a manifest with `python zfuse_manifest.py make <dir> <manifest.json>` and verify with `check <manifest.json> <restored-dir>`
- `--no-bwt`: experimental switch to disable the BWT block mode (for frequent-restore comparisons); `--json`: `c`/`d`/`test` emit line-delimited JSON on stdout (progress and finish events); `--threads N` equals the legacy positional thread count
- Compression threads and slots are sized from the block count and a memory budget (the summary prints `threads=effective (requested N)`, `slots=` and `mem : estimated peak … MiB`)

### Encryption

```powershell
$env:ZFUSE_PASS = 'your-password'
.\zfuse-core.exe c D:\data out.zp 24 5        # writes an encrypted ZPK3
Remove-Item Env:ZFUSE_PASS
.\zfuse-core.exe d out.zp D:\restore           # set ZFUSE_PASS again to extract
```

- Neither `ZFUSE_PASS` nor `-e`: old behavior, plaintext ZPK2 / PACK1 archive
- `-e` without the environment variable: prompts twice on the console with **no echo** for confirmation; extracting an encrypted archive without `ZFUSE_PASS` prompts the same way
- The password is never accepted as a command-line argument (command lines are visible to other local processes). The GUI also passes it only through `ZFUSE_PASS`
- Iterations default to 600,000 and are stored in the container header; the decoder derives from the header value. Decoding caps at 4,000,000 rounds (prevents CPU burn from malicious headers). `ZFUSE_KDF_ITERS` can override this for tests/tuning, clamped to 1,000–4,000,000
- The 52-byte container header is plaintext (magic, version, cipher suite, iterations, salt, 8-byte random prefix, 16-byte password verifier); file names and contents live inside encrypted frames. Encrypted size = plaintext archive + 52 + 32 × frames
- **A forgotten password cannot be recovered**

### GUI (English-first · bilingual)

- Double-click `zfuse-gui.exe` (or run `python zfuse_gui.py` from source). English is the default; open **⚙ Settings** in the top-right to switch between **English / 简体中文** and to set the default level, default threads and overwrite/merge confirmations; changes apply immediately after saving
- Settings live in `%APPDATA%\zfuse\settings.json` (no passwords); delete the file to reset. `ZFUSE_BIN` is only consulted when running from source; frozen builds trust the exe's own folder
- Flow: **Folder… / File…** picks the source → the destination is filled in or choose **Save as… / Folder…** → pick the engine (`Compress · core` for five-level compression, `Pack only · pack`) → optionally type a password (**Show** toggles visibility) → **Compress** or **Extract**. Progress and elapsed time update live, the log keeps the last 400 lines, and the result strip shows size / ratio / saved / speed / elapsed
- Overwriting an archive or extracting into a non-empty folder asks first (can be disabled in Settings); an encrypted archive with an empty password box prompts; the password is passed only through the child's `ZFUSE_PASS` environment variable and never written to settings or logs; **Stop** calls `terminate`, then `taskkill /F`, and cleans `.zfuse-tmp-*`
- `zfuse-gui.exe --selftest` runs headless: finds the engines next to the exe, creates real archives and checks five levels + encrypted + pack + round-trip dispatch; without a console it writes `zfuse-gui-selftest.txt` next to the exe

---

## Distribution (dist)

`build.ps1` produces `dist/zfuse-win64-v1.6.0/`, the matching zip and a `.zip.sha256`:

| File | Description |
|---|---|
| `zfuse-gui.exe` | GUI, double-click to run; `--selftest` checks without opening a window |
| `zfuse-core.exe` | Compress / extract, five levels (`.zp`) |
| `zfuse-pack.exe` | Pack / unpack only (`.pak`) |
| `zfuse_gui.py` | GUI source, needs Python 3 + tkinter |
| `README.txt` | Readme inside the package |
| `LICENSE` | MIT |
| `SHA256SUMS.txt` | Checksums of package files |

---

## Five levels

| Level | Block | Window | Matcher | Entropy coding | Parsing | BWT |
|---|---:|---:|---|---|---|---|
| L1 Fast | 2 MB | 256 KB | hash chain (depth 32) | 4-way static Huffman | lazy | — |
| L2 Balanced | 2 MB | 256 KB | BT4 binary tree | range coder | lazy + rep distance | — |
| L3 High | 4 MB | 4 MB | BT4 | range coder | lazy + rep distance | ✅ |
| L4 Extreme | 16 MB | 16 MB | BT4 | range coder | lazy + rep distance | ✅ |
| L5 Optimal | 4 MB | 4 MB | BT4 | range coder | price-driven optimal parse | ✅ |

All levels enable the x86 BCJ pre-filter per block when machine code makes up more than half of the block.

---

## Benchmark: full Silesia corpus

Corpus: 12 files / 211,938,580 bytes; sizes and MD5s match the published values.

**Machine**: Windows 11 x64 · i7-14650HX (16 cores / 24 threads) · 15.7 GB · NVMe SSD · gcc 15.2.0 · 7-Zip 26.06 · zstd 1.5.7 (Python 3.14 `compression.zstd`)

**Method**: 24 threads throughout; zfuse and 7-Zip run twice, best time reported, both runs produce identical bytes; zstd ran once, single-threaded. **The zfuse rows in the whole-directory table are a 2026-12-18 re-measurement with v1.5.0**: the rep-state fix shrinks L2/L3/L4 by another 17,434 / 14,357 / 7,325 bytes (L1/L5 unchanged); timings on this machine vary by about ±10% with load. 7-Zip rows and the per-file table are from 2026-12-11.

### Whole-directory archive (one `.zp` vs one `.7z -mmt=24`)

| | Output bytes | Ratio | Compress | Extract |
|---|---:|---:|---:|---:|
| zfuse L1 | 65,900,413 | 3.2160x | 0.68 s | 0.10 s |
| zfuse L2 | 58,803,604 | 3.6042x | 2.00 s | 0.27 s |
| zfuse L3 | 56,212,236 | 3.7703x | 4.89 s | 0.33 s |
| zfuse L4 | 49,980,050 | 4.2405x | 14.21 s | 2.55 s |
| **zfuse L5** | **48,968,556** | **4.3281x** | **11.05 s** | 1.24 s |
| 7-Zip -mx1 | 59,126,555 | 3.5845x | 0.68 s | 0.21 s |
| 7-Zip -mx3 | 56,392,855 | 3.7583x | 2.84 s | 0.31 s |
| 7-Zip -mx5 | 49,597,393 | 4.2732x | 22.08 s | 0.95 s |
| 7-Zip -mx9 | 48,688,223 | 4.3530x | 48.47 s | 1.50 s |

### Extraction speedup (v1.3.0 → v1.4.0, full Silesia, 24 threads)

| Level | v1.3.0 extract | v1.4.0 extract | Speedup | Same-tier 7-Zip extract |
|---|---:|---:|---:|---:|
| L1 | 0.37 s | 0.09 s | 4.1x | 0.21 s (-mx1) |
| L2 | 2.75 s | 0.26 s | 10.6x | 0.31 s (-mx3) |
| L3 | 2.59 s | 0.31 s | 8.4x | 0.31 s (-mx3) |
| L4 | 14.24 s | 2.33 s | 6.1x | 0.95 s (-mx5) |
| L5 | 9.23 s | 1.10 s | 8.4x | 0.95 s (-mx5) |

> The gain comes from block-level parallelism (each block decodes independently; read / decode / write overlap). L1–L3 are now on par with or faster than 7-Zip at the same tier. Inside a single block, L4/L5 remain serial (inverse BWT is a chain of random memory accesses; the range decoder is bit-serial), so parallelism is bounded by the block count (L4 has only 14 blocks on Silesia) and extraction is still 1.2–2.5x slower than 7-Zip -mx5.

### Encryption overhead (v1.4.0, full Silesia, 24 threads, default 600,000 rounds)

| Level | Plain → encrypted size | Compress plain → enc | Extract plain → enc |
|---|---:|---:|---:|
| L1 | 65,900,413 → 65,903,729 | 0.60 s → 1.10 s | 0.09 s → 0.57 s |
| L2 | 58,821,038 → 58,824,354 | 1.89 s → 2.39 s | 0.26 s → 0.78 s |
| L3 | 56,226,593 → 56,228,277 | 4.85 s → 5.06 s | 0.31 s → 0.82 s |
| L4 | 49,987,375 → 49,987,843 | 14.43 s → 14.15 s | 2.33 s → 2.91 s |
| L5 | 48,968,556 → 48,970,240 | 10.65 s → 11.07 s | 1.10 s → 1.55 s |

> Every invocation runs 600,000 PBKDF2 rounds, measured at about 0.5 s regardless of archive size; the encrypted columns include it. Per-frame AES-CTR and HMAC run inside the worker threads, so the L4 compression difference is noise (14.15–14.43 s on this machine). Encrypted extraction is still far faster than the old single-threaded plaintext extraction (L4: 2.91 s vs 14.24 s). Full round-trip SHA256 on all five encrypted levels: 12/12 files match.

### Per-file (sum of 12 archives, comparable to the public Silesia ranking)

| | Output bytes | Ratio | Compress time |
|---|---:|---:|---:|
| zfuse L1 | 65,712,844 | 3.2252x | 1.48 s |
| zfuse L2 | 58,754,968 | 3.6072x | 3.76 s |
| zfuse L3 | 56,117,978 | 3.7767x | 11.54 s |
| zfuse L4 | 49,110,554 | 4.3155x | 47.41 s |
| **zfuse L5** | **48,588,356** | **4.3619x** | **25.32 s** |
| 7-Zip -mx1 | 59,027,539 | 3.5905x | 1.13 s |
| 7-Zip -mx3 | 56,332,499 | 3.7623x | 10.66 s |
| 7-Zip -mx5 | 49,609,542 | 4.2721x | 39.06 s |
| 7-Zip -mx9 | 48,759,225 | 4.3466x | 43.52 s |
| zstd -1 | 73,239,590 | 2.8938x | 0.59 s (1 thread) |
| zstd -3 | 66,481,073 | 3.1880x | 0.87 s (1 thread) |
| zstd -9 | 59,241,540 | 3.5775x | 3.51 s (1 thread) |
| zstd -19 | 52,910,409 | 4.0056x | 76.48 s (1 thread) |

> Per-file timings include 12 process launches; there is no zstd CLI on this machine, so zstd ran single-threaded and is understated.

### Conclusions

1. **L5 has the best ratio of the five**: 4.3281x, 1.29% better than 7-Zip -mx5 while 2.29x faster; 0.57% below -mx9 but 5.03x faster. In the per-file ranking L5 beats -mx9 (+0.35%).
2. **L5 beats L4 on Silesia** (4.3281x @ 9.63 s vs 4.2398x @ 14.04 s). Optimal parsing vs a big window depends on the data — on an earlier dataset (a Python 3.14 install tree, 520,981,265 bytes) the ranking was reversed and L4 won.
3. **Extraction is no longer uniformly behind**: with v1.4.0 parallel extraction, L1 takes 0.09 s (7-Zip -mx1: 0.21 s), L2 0.26 s, L3 0.31 s (about equal to -mx3); L4 2.33 s and L5 1.10 s are still slower than -mx5's 0.95 s. Encryption adds roughly 0.45–0.5 s per command (mainly PBKDF2) and remains much faster than the old single-threaded extraction.
4. **L1 ratio is clearly below 7-Zip -mx1** (10.28% lower) at similar speed.

### Verification

| Item | Result |
|---|---|
| Full round-trip SHA256, five levels | 12/12 files, 211,938,580 bytes, **0 mismatches** ✅ |
| Full round-trip SHA256, five encrypted levels | 12/12 files, **0 mismatches** ✅ (2026-12-18) |
| Plaintext output, v1.3.0 vs v1.4.0 | byte-identical at all five levels ✅ |
| `zfuse-crypto` self-test | SHA-256 / HMAC / PBKDF2 / AES-256 FIPS-197 vectors pass; CTR keystream cross-checked against Windows CNG AES-256-ECB ✅ |
| `regress.py` | all 176 checks PASS ✅ (lock tests are listed as SKIP and not counted as PASS; both lock checks actually ran on this machine) |
| `zfuse-bwt` self-test (`-DZBWT_TEST`) | SA-IS comparison, round-trip matrix, truncation rejection (9/9), 16 MiB boundary sizes, 16 MiB diagnostics all pass ✅ |
| `zfuse_manifest.py` | match / extra directory / same-size rewrite / single-file rewrite all as expected ✅ |
| Cross-version reads | v1.4.1 and v1.5.0 both extract each other's L4/L5 archives with identical content ✅ |
| `zfuse-gui --selftest` | real archives: five levels + encrypted + pack + round-trip dispatch, SELFTEST OK ✅ |
| BWT wins (L4) | 13 tried, 9 won, saved 4,993,843 bytes |
| BWT wins (L5) | 51 tried, 30 won, saved 3,517,720 bytes |

---

## Technical notes

| Stage | Implementation |
|---|---|
| Match finding | **BT4 binary tree** (L1 uses a hash chain: same ratio, 2.2x faster) |
| Parsing | lazy matching; L5 uses **price-driven optimal parsing** |
| Entropy coding | L1: 4-way static Huffman; L2+: LZMA-style range coder (12-state machine, matched literals, 3-part length tree, distance posSlot + reverse tree + align) |
| Pre-filter | **x86 BCJ** — touches only the low 24 bits, never the top byte; a mask blocks flipped decisions; provably lossless |
| BWT | SA-IS suffix sort + MTF + order-1 context + its own range coder; tried on every block, replaces LZ77 only when it wins |
| Container | Plaintext `ZPK2`; frame = `u32 rl` (bit31 = BCJ, bit30 = BWT) + `u32 cl` + payload; `cl == rl` means stored; encrypted archives add the `ZPK3` container |
| Encryption | 52-byte `ZPK3` / `PAK2` header; PBKDF2-HMAC-SHA256 (600,000 rounds, 16-byte salt) → 32-byte encryption key + 32-byte MAC key; per-frame AES-256-CTR (nonce 8B + frame index u32 + counter u32) + HMAC-SHA256 tag (domain label + index + header + ciphertext); encrypt-then-MAC |
| Extraction | Block-parallel pipeline: reader thread / N decoder threads (verify, decrypt, decompress, BCJ) / main thread writing in frame order; 1 GiB in-flight budget |
| Validation | Path allow-list (relative, no `..`/colon/NUL/empty components); directories created only after the whole header validates; frame checks `rl<=bsz, cl>0`; crypto primitives are self-contained; randomness from CNG |

---

## Known limitations

| Limitation | Notes |
|---|---|
| **L4 / L5 extraction still slower than 7-Zip** | L4 2.33 s vs 0.95 s, L5 1.10 s vs 0.95 s; L1–L3 have caught up or are faster. Within a block, inverse BWT and the range decoder are serial, so block parallelism is bounded by the number of blocks |
| **Encryption startup cost** | 600,000 PBKDF2 rounds ≈ 0.5 s per compress/extract of an encrypted archive, independent of archive size |
| **Forgotten password is unrecoverable** | No backdoor or recovery key |
| **Encrypted archives need v1.4.0+** | `ZPK3` / `PAK2` are new; the plaintext format is unchanged and interoperates across versions |
| **Password strength is up to you** | PBKDF2 only slows offline guessing; weak passwords fall to dictionaries |
| **Below 7-Zip -mx9** | 0.57% lower in the whole-directory comparison, for 5.03x the compression speed |
| **L1 ratio weak** | 10.28% below 7-Zip -mx1 |
| **Blocks are independent** | Cross-block repeats are missed; L5 window is only 4 MB |
| **Windows only** | Uses Windows APIs (plus bcrypt for randomness); not ported to Linux / macOS |
| **Old archives rejected** | Reads `ZPK2` / `ZPK3` only; older `ZPAK` archives are refused |
| **zfuse-pack has no long-path support** | Its path handling is limited by `MAX_PATH`; `zfuse-core` is not |
| **Extraction memory budget** | Default in-flight cap ≈ 1 GiB; 16 MB blocks (L4) allow about 9 concurrent blocks, 2 MB / 4 MB blocks saturate 24 threads |
| **No content checksum in plaintext archives** | Only lengths, structure and paths are checked; a bit flip can stay structurally valid. Encrypted archives authenticate every frame with HMAC |
| **Merging into a non-empty directory is not atomic** | Requires `-y`; on mid-way failure already-written files are not rolled back (new/empty targets use a staging directory and leave nothing behind) |
| **GUI cancel kills the process** | `terminate` then `taskkill /F`; the GUI then cleans `.zfuse-tmp-*` objects. No cooperative cancellation and no power-loss-level rollback |
| **Memory numbers are estimates** | Compression sizes threads/slots from block count and a 50%-of-RAM budget (max 8 GiB); no measured peak RSS yet, and BWT permits may make blocks wait (without changing archive bytes) |
| **JSON events cover only core c/d/test** | `list`, `probe` and the packer remain text; `bench_ab/bench_silesia` and `zfuse_manifest` are scripts and are not part of the release zip |

---

## Roadmap

- [ ] Port to Linux (pthread instead of Win32 threads)
- [ ] Streaming compression (pipes in/out)
- [x] Encryption (AES-256 + password KDF) — v1.4.0: AES-256-CTR + HMAC-SHA256 + PBKDF2-HMAC-SHA256
- [ ] Multi-volume archives
- [x] English-first bilingual GUI + Settings window (language, default level/threads, overwrite confirmations) — v1.6.0
- [ ] Drag and drop in the GUI
- [x] Parallel extraction — v1.4.0 block-parallel pipeline
- [x] test/list/--version/--json, strict range decoding, dynamic threads/slots and memory budget, indexed heap ordering, handle cache, rep-state fix, BWT/CLI/benchmark scripts and build re-check — v1.5.0
- [ ] Next-generation format (per-block content checks / index / streaming / per-file extraction) — read-only prototype after design review
- [x] Read-only probe, transactional output, path/header validation — v1.4.1
- [ ] Faster single-block BWT decoding (remaining L4 / L5 bottleneck)
- [ ] AES-NI acceleration (currently table-based; expect another order of magnitude on capable CPUs)

---

## Acknowledgements

Design ideas borrowed from two open-source projects:

- **LZMA / xz** — range coder state machine, BT4 binary tree matcher, price-driven optimal parsing
- **Precomp** (Christian Schneider) — deflate stream recompression (used only by the old release bundle, not in this repository)

All code here is written from scratch; no code from those projects is used.

---

## License

MIT

📫 Email: githubi0oitpy0@163.com
