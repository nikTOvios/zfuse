# zfuse v1.4.0 → v1.6.0 Implementation Report

> **Basis**: "zfuse v1.3.0 Source Review and Optimization Plan" (2026-12-18, based on commit `7d07b46`)
> **Versions covered**: v1.4.0 (encryption + parallel extraction + hardening) → v1.4.1 (six P0 items) → v1.5.0 (remaining engineering items: chapters 5–8, Q01–Q04, CLI contract) → v1.6.0 (GUI rewrite: English-first bilingual UI + Settings window)
> **Report date**: 2026-12-18
> **Rule**: all figures are measured locally; unimplemented, unverified and estimated items are labelled explicitly.

## Summary

This round completed every directly actionable engineering item in the review plan and rewrote the graphical interface:

- **v1.4.0**: added `ZPK3` (`.zp`) / `PAK2` (`.pak`) encrypted containers (AES-256-CTR + HMAC-SHA256 + PBKDF2-HMAC-SHA256, pure C); extraction became a block-parallel pipeline (Silesia L5 extraction 9.23 s → 1.10 s); added path / frame-header / packer-write hardening.
- **v1.4.1**: all six chapter-3 P0 blockers landed (GUI probe dispatch, transactional output, PACK1 write/length, complete enumeration, strict decode completion, extraction scope); regression grew 84 → 142 checks.
- **v1.5.0**: chapters 5–8 and Q01–Q04 landed (CLI contract, strict range decoding, dynamic threads and memory budget, ordering heap and handle cache, rep-state fix, BWT self-test fixes, benchmark script rewrite, sidecar manifest tool, double build verification); regression 142 → 176 checks.
- **v1.6.0**: the GUI was rewritten as English-first, bilingual English / 简体中文, with a Settings window, and layout clipping bugs were fixed; the archive format and compression algorithm are unchanged.
- **Still deferred to design / experiments**: section 9 next-generation format and module split, and the section 6.3 per-level parameter sweep matrix (reasons in section 10).
- **Verification**: during the v1.6.0 build all 176 regression checks PASS; crypto self-test, BWT self-test and GUI self-test (twice: staged and after extracting the final ZIP) all pass; release `dist/zfuse-win64-v1.6.0.zip` is 11,527,799 bytes, SHA-256 `b15820053b18010595199df65d00abfda30c8bc14663aa9474906fc9fd477b8b`.

**中文摘要**：本报告记录 v1.4.0 至 v1.6.0 按 v1.3.0 评审方案的落实情况：归档加密、分块并行解压、六项 P0、CLI 与严格解码、并发与内存控制、基准脚本、测试与构建双重复核，以及英文优先 / 中英双语带设置窗口的界面重写；并列出未落地设计项与已知限制。

---

## 1. Overview: review items and versions

| Review section | Content | Version | Status |
|---|---|---|---|
| Chapter 3 P0-01 – P0-06 | Six pre-release blockers | v1.4.1 | ✅ complete |
| Chapter 4 | Parallel extraction from independent frames | v1.4.0 | ✅ done (L4/L5 still limited by single-block serial decode) |
| Chapter 5 | Memory and concurrency control | v1.5.0 | ✅ done (memory is estimated by formula, no RSS measurement) |
| 6.1 / 6.2 / 6.4 / 6.5 | BWT switch cost and explainability, similarity ordering cost, fewer opens | v1.5.0 | ✅ done |
| 6.3 | Per-level parameter sweep matrix | — | ⏸ not done (needs controlled experiments) |
| 7.1 | Clear start and end of a GUI operation | v1.5.0 mechanisms + v1.6.0 rewrite | ✅ done and extended with bilingual UI / Settings |
| 7.2 | Unified CLI contract | v1.5.0 | ✅ done |
| Chapter 8 Q01–Q04 | Verification, benchmark scripts, BWT self-test, regression & release checks | v1.5.0 | ✅ done (Q04: 176 checks) |
| Chapter 9 | Next-generation format, module split | — | ⏸ not done (design review first) |
| Chapter 10 | Implementation plan and release acceptance | v1.4.0–v1.6.0 | ✅ acceptance matrix in section 9 |

### Version history

| Version | Theme | Regression checks | Release zip bytes | SHA-256 |
|---|---|---:|---:|---|
| v1.3.0 | Single-engine five levels + packer + one-command build (baseline) | 34 | 11,415,735 | — |
| v1.4.0 | Archive encryption, parallel extraction, hardening | 84 | 11,453,040 | `b47485eeefe68482c7c178bf8bb469f20e4b73d22fb78d3435498ac8ddb6fff4` |
| v1.4.1 | Six P0 items | 142 | 11,470,411 | `d16c8b23b4acbd61b78ab707bdea4b5e1a965908b927de19446feb4779d02ad0` |
| v1.5.0 | Remaining engineering items + Q01–Q04 | 176 | 11,507,061 | `f51a6026b9386d5e195322995f1fba80829088d2c5187dee9183972626ed14ec` |
| v1.6.0 | GUI rewrite (English-first / bilingual / Settings) | 176 | 11,527,799 | `b15820053b18010595199df65d00abfda30c8bc14663aa9474906fc9fd477b8b` |

> Compared with v1.5.0, the v1.6.0 C compression sources only change the `ZFUSE_VERSION` string (`1.5.0` → `1.6.0`). Format and algorithm are identical, so the Silesia figures are taken from v1.5.0; the full benchmark was not re-run for v1.6.0.

---

## 2. v1.4.0: archive encryption and security hardening

### 2.1 Encrypted container and crypto implementation

- **Containers**: plaintext `ZPK2` plus new `ZPK3`; packer `PACK1` plus new `PAK2`. The 52-byte container header is plaintext and holds magic, version, KDF id, cipher suite id, iteration count, a 16-byte random salt, an 8-byte random prefix and a 16-byte password verifier; file names and contents live inside encrypted frames.
- **Key derivation**: PBKDF2-HMAC-SHA256, 600,000 rounds by default, deriving 64 bytes (first 32 bytes encryption key, last 32 bytes MAC key). Iteration count is stored in the header and used by the decoder; decoding is capped at 4,000,000 rounds to prevent CPU burn from malicious headers. Tests may override via `ZFUSE_KDF_ITERS` (1,000–4,000,000).
- **Per-frame encryption and authentication**: AES-256-CTR (counter input nonce ‖ frame index u32 ‖ counter u32), then HMAC-SHA256 over domain label, frame index, frame header and ciphertext — encrypt-then-MAC. Encrypted size = plaintext archive + 52 + 32 × frames.
- **Password source**: environment variable `ZFUSE_PASS`, or `-e` prompting twice on the console with no echo; **never a command-line argument**. Setting `ZFUSE_PASS` before `c` produces an encrypted archive; without it and without `-e` the plaintext behavior is unchanged.
- **Implementation and randomness**: AES-256, SHA-256, HMAC and PBKDF2 are implemented from scratch in `src/zfuse-crypto.c`, relying only on Windows `bcrypt` (`BCryptGenRandom`) for randomness, with no third-party library.
- **Self-test**: `-DZFUSE_CRYPTO_TEST` covers FIPS-197 AES-256, RFC 4231 HMAC, PBKDF2 known vectors and container header / tag checks; the CTR keystream is cross-checked byte for byte against Windows CNG AES-256-ECB.
- **Encrypted round trips**: full Silesia corpus at all five levels compressed encrypted → extracted, SHA-256 matches for 12/12 files; wrong password, tampered ciphertext, tampered tag and truncation are all rejected (covered by regression).

### 2.2 Hardening

- **Extraction path validation**: absolute paths, drive letters / colons, `.` / `..` components, empty components and NUL are rejected; directories are created only after the whole archive header validates; frame header validates `cl > 0`, `rl > 0`, `cl <= rl` and `rl <= bsz`; empty-file archives are rejected (old builds returned 0).
- **Packer hardening**: path validation aligned with core; fixed the infinite loop when `WriteFile` fails; the preallocated file is truncated back to its real length at close; final flush / close / truncate return values are all checked.
- **Build hardening**: `-fstack-protector-strong` plus linker options `--dynamicbase`, `--nxcompat`, `--high-entropy-va`.
- **Compatibility**: the plaintext format is unchanged; for identical inputs v1.4.0 and v1.3.0 produce byte-identical plaintext `.zp` files; old builds reject `ZPK3` / `PAK2` as bad format.

### 2.3 Regression growth

Regression checks grew from 34 to 84: encrypted round trips at five levels, wrong password, tampered ciphertext / tag, truncation, default iteration count, malicious paths, malformed frames, encrypted packer and multi-chunk packing.

---

## 3. Six pre-release fixes (review chapter 3, v1.4.1)

### P0-01 — GUI correctly recognises current .zp files

- **Problem**: the old GUI read only the first 4 bytes and looked for `ZPK2 / PACK1`; plaintext `.zp` starts with a frame header, so all five levels showed `None`.
- **Implementation**: `zfuse-core` gained the read-only subcommand `probe <archive>`: for plaintext it decodes the first frame, verifies it and prints `ZPK2`; for encrypted archives it validates the `ZPK3` header structure and prints `ZPK3`; writes nothing and needs no password. GUI `archive_kind()` dispatches `PACK1 / PAK2` by prefix, calls `probe` for `ZPK3` and other unknown prefixes, and caches results by (absolute path, file size, mtime).
- **Acceptance**: regression adds `probe` coverage for plaintext L1–L5 and encrypted archives; the GUI self-test now creates real archives and checks five levels + encrypted + pack + round-trip dispatch; garbage files return `None`. In the release build `zfuse-gui.exe --selftest` runs twice (staged and after extracting the final ZIP) and prints `SELFTEST OK` both times.

### P0-02 — Cancellation and failure keep originals intact

- **Implementation**:
  - Compression writes a sibling temp file `<out>.zfuse-tmp-<pid>-<rnd>` and renames it only after all data is written, truncated to actual length and closed; failures or aborts remove only the temp file and leave any existing archive untouched.
  - **Existing output files and non-empty output directories are refused by default; `-y` is required** (a behavior change to protect old data).
  - Output equal to the source, or inside the source directory, is rejected (hard links / aliases detected via volume serial + file index).
  - Extracting to a missing or empty directory first writes a sibling staging directory renamed on success; failures / cancellation leave no partial directory. Merging into a non-empty directory requires `-y` (the merge itself is not atomic; the GUI warns explicitly).
  - The GUI asks before overwriting an archive or extracting into a non-empty folder; **Stop** calls `terminate` then `taskkill /F` and cleans `.zfuse-tmp-*` temp objects.
- **Acceptance** (actual regression cases): existing target refused by default; `-y` overwrite succeeds with no temp residue; failure preserves the old target with no temp residue; rejects source = same file / output inside source; non-empty directory without `-y` is refused and untouched; `-y` merge succeeds; failed extraction leaves no directory or temp objects; failed extraction into an empty directory keeps the empty directory; covered for both core and pack.

### P0-03 — PACK1 final write, file length and extraction progress

- **Implementation**: packer `out_finish` / `out_abort` split; final flush, close and truncate return values all checked; write failures or zero progress no longer report success. PACK1 file length always equals the serialization formula (measured 106,571-byte small sample matches file attributes).
- **Trailing-byte policy**: old preallocation may leave trailing bytes. `zfuse-pack test` strictly rejects them (`strict test failed: N extra trailing bytes`); `d` tolerates and warns on stderr; `list` tolerates. `core`'s `test` likewise strictly verifies length and totals.
- **Acceptance**: regression covers `pack test` rejecting 7 trailing bytes, `d` tolerating with a warning, `list` tolerating, plus PACK1 round trips and length assertions.

### P0-04 — Missing files vs failed directory enumeration

- **Implementation**: `scan_dir` / `scan` distinguish empty directories from enumeration failure; `FindNextFileW` errors, overlong paths and depth limits exit with errors; reparse points (junctions / symlinks) are rejected; single-file attribute read failures no longer continue with size 0.
- **Acceptance**: regression covers directory reparse points failing with no output (core and pack), enumeration failure vs empty directory, and non-empty directory protection.

### P0-05 — Return success only after fully reading a valid archive

- **Implementation**:
  - Rejects zero-byte input / empty archives, `cl == 0`, `rl == 0`, `cl > rl` and out-of-range frame headers; old builds dereferenced a null pointer on `cl == 0`.
  - Range decoders (LZ blocks and BWT blocks) no longer feed zero bytes on input exhaustion — they flag an error and fail; truncated / corrupted streams are rejected by extraction and `test`.
  - New `test` subcommand fully decodes and verifies without writing files or creating directories; output honestly separates "structure verified (plaintext)" from "every frame authenticated with HMAC (encrypted)" and never claims a content checksum for plaintext.
  - A valid empty-tree archive still passes and restores 0 files.
- **Acceptance**: regression covers `test` / `list` rejecting truncated archives, encrypted `test` verifying HMAC, failure without password, empty-directory round trip 0 files, and 9/9 truncation rejection in BWT boundary tests.

### P0-06 — Confirm paths and resources belong to this task before extraction

- **Implementation**:
  - Path validation rejects absolute paths, drive letters, `.` / `..`, empty components, NUL, reserved device names (CON / PRN / AUX / NUL / COM1–9 / LPT1–9), ambiguous trailing dots / spaces, Windows-invalid and control characters, and invalid UTF-8.
  - Header table validation rejects duplicate names (case-insensitive), file / directory name clashes, files blocking child paths, unexplained trailing bytes and `p == H`; entry cap 4,000,000; free disk space checked after parsing.
  - All validation completes before directories are created; restoration writes only under the user target; failures keep the original directory state.
- **Acceptance**: regression covers malicious paths (`..\evil.txt`, `C:\evil.txt`, `a\..\..\evil.txt`, `/abs.txt`, `a\\b.txt`, etc.), reserved names / trailing dots / invalid UTF-8, header conflicts, cross-frame header (8,100 files in 2 frames), duplicate names and directory / file conflicts.

---

## 4. Parallel extraction (review chapter 4, v1.4.0)

### 4.1 Pipeline

A reader thread reads frames → N decoder threads run authentication / decryption / decompression / x86 BCJ restoration in parallel → the main thread writes blocks in frame order. The in-flight buffer budget is 1 GiB; reading is throttled when exceeded. For encrypted archives HMAC verification and AES-CTR decryption also run inside the decoder threads alongside decompression. `probe` remains read-only.

### 4.2 Silesia full-corpus extraction (v1.3.0 → v1.4.0, 24 threads)

| Level | v1.3.0 extract | v1.4.0 extract | Speedup | Same-tier 7-Zip extract |
|---|---:|---:|---:|---:|
| L1 | 0.37 s | 0.09 s | 4.1x | 0.21 s (-mx1) |
| L2 | 2.75 s | 0.26 s | 10.6x | 0.31 s (-mx3) |
| L3 | 2.59 s | 0.31 s | 8.4x | 0.31 s (-mx3) |
| L4 | 14.24 s | 2.33 s | 6.1x | 0.95 s (-mx5) |
| L5 | 9.23 s | 1.10 s | 8.4x | 0.95 s (-mx5) |

### 4.3 Encrypted extraction overhead (v1.4.0, full Silesia, default 600,000 rounds)

| Level | Extract plain → encrypted |
|---|---:|
| L1 | 0.09 s → 0.57 s |
| L2 | 0.26 s → 0.78 s |
| L3 | 0.31 s → 0.82 s |
| L4 | 2.33 s → 2.91 s |
| L5 | 1.10 s → 1.55 s |

> About 0.5 s per invocation goes to 600,000 PBKDF2 rounds, independent of archive size; the table includes it. Encrypted extraction is still far faster than the old single-threaded plaintext extraction (L4: 2.91 s vs 14.24 s).

### 4.4 Remaining ceiling

Inside a block, inverse BWT (a chain of random memory accesses) and range decoding (bit-serial) remain serial, so parallelism is bounded by the block count. Silesia L4 has only 14 blocks; therefore L4 / L5 extraction is still 1.2–2.5x slower than 7-Zip -mx5. This is the boundary the review already predicted, not an implementation omission.

---

## 5. Memory and concurrency control (review chapter 5, v1.5.0)

- **Dynamic threads and slots**: threads = `min(requested threads, block count)`; slots = `min(block count, 32, threads + 2)`. A one-block L4 job drops from the old fixed 32 slots / 24 threads to 1 slot / 1 thread.
- **Physical memory budget**: 50% of physical RAM, clamped to 256 MiB–8 GiB; threads and slots shrink automatically when the budget is tight.
- **BWT concurrency permits**: BWT trials are gated by permits (`g_bwt_permits` / `g_bwt_inuse` / condition variable); waiting never changes any output byte.
- **Observable summary**: the compression summary prints `threads=effective (requested N)`, `slots=` and `mem : estimated peak ... MiB, bwt workers, budget`. Example: the measured Silesia L4 summary reports 13 threads (24 requested), 13 slots and 4,644 MiB estimated peak. **This is a formula estimate, not measured RSS** (listed as a known limitation).
- **Failure handling**: thread creation failure, signature job allocation failure, list growth failure and `pack_fail()` wake waiting threads correctly and exit with errors instead of claiming success.
- **Regression**: 1 / 2 / 4 threads produce identical restores; `--threads N` equals the legacy positional thread count; bad thread counts warn and fall back (the summary prints a warning).

---

## 6. Compression algorithm and file-tree optimization (review chapter 6, v1.5.0)

### 6.1 / 6.2 BWT switch cost and explainability

- The BWT trial output cap is tightened to `cl - 1`: once the trial cannot beat the LZ result it stops early; winning-block output bytes are unchanged.
- New `ZFUSE_BWT_LOG=1` logs LZ / BWT sizes and winner per block; new experimental switch `--no-bwt` disables BWT block mode for comparisons (frequent-restore scenarios).
- Silesia v1.5.0 results: L4 tried 13 blocks, won 9, saved 4,993,843 bytes; L5 tried 51 blocks, won 30, saved 3,517,720 bytes.

### 6.3 Encoder details

- `parse_block` rep state is now updated from the **final encoded distance** (matching `encode_block_rc` classification); `ZFUSE_REP_LOG=1` reports correction counts. Resulting Silesia archive sizes: L2 `58,803,604` (−17,434), L3 `56,212,236` (−14,357), L4 `49,980,050` (−7,325); L1 / L5 unchanged.
- BWT self-test (Q03) is described in section 8.

### 6.4 Similarity ordering cost on large trees

- Linear argmax replaced by an indexed binary heap (`ScoreHeap`) with ties broken by active-array position `apos` to reproduce the old selection order (breaking ties by index instead made L4 513 KB worse and was reverted to `apos`).
- Stale per-class scores are cleared, classes are isolated, state is cleaned at class end; signature ordering threads obey `--threads`; `SigJob.oom` and safe `sig_push` growth let ordering failures return errors.

### 6.5 Fewer file opens and wasted scans

- Each reader thread keeps a 4-slot handle cache (`RCache`): reading a file across blocks no longer repeatedly calls `CreateFile` / `CloseHandle`; each read explicitly repositions with `SetFilePointerEx`.

### 6.6 Not done

- **6.3 per-level parameter sweep matrix** (chain depth, BT4 depth, DP window, candidate counts, etc.) requires controlled experiments and was not done this round; only targeted fixes with clear evidence landed (rep state, BWT cap and logging, ordering, handle cache). This is stated explicitly in the README.

---

## 7. CLI and GUI (review chapter 7)

### 7.1 Command-line contract (v1.5.0)

| Command / option | Behavior |
|---|---|
| `c <src> <out.zp> [threads] [level] [-e] [-y] [--no-bwt] [--json]` | Compress; `--threads N` equals positional threads; `--json` emits line-delimited JSON events |
| `d <archive.zp> <outdir> [threads] [-y] [--json]` | Extract, no level needed; `--json` emits progress / finish events |
| `probe <archive>` | Read-only identification: core prints `ZPK2` / `ZPK3`, pack prints `PACK1` / `PAK2` |
| `test <archive> [--threads N] [--json]` | Full decode verification, writes nothing, creates no directories; plaintext only structure, encrypted verifies HMAC per frame; pack strictly rejects old trailing bytes |
| `list <archive> [--threads N]` | Prints `D<TAB>path` (directories) and `F<TAB>size<TAB>path` (files); encrypted archives need the password |
| `--version` | Both core and pack print `1.6.0` |
| `--json` | Only core `c / d / test` emit line-delimited JSON on stdout (`progress` / `finish` events); `list / probe` and the packer remain text |

- **Strict integer parsing**: `4abc` is no longer 4; bad levels fail before creating output; bad thread counts warn and fall back to all logical cores; unknown options are rejected.
- **Progress**: emitted every 0.2 s or by block count.
- **Packer parity**: `probe / test / list / --version` and encrypted `PAK2` (password + per-chunk HMAC).

### 7.2 GUI: v1.5.0 mechanism fixes (rest of review 7.1)

- Source path input debounced 300 ms with increasing request IDs so old scan results cannot overwrite a new selection;
- Worker threads only push events to a queue; all Tk updates run on the main thread (`_drain_ui` drains every 80 ms, max 300 events per pass);
- Log keeps only the last 400 lines; default threads clamped to 24;
- Final states (done / failed / stopped) are not overwritten by `set_busy(False)`;
- Cancel calls `terminate` then `taskkill /F` and cleans temp objects;
- Frozen builds trust only the engines next to the exe; `ZFUSE_BIN` only applies when running from source.

### 7.3 GUI: v1.6.0 interface rewrite (English-first / bilingual / Settings)

**Layout**

- Header: brand `zfuse`, tagline, status pill (`Ready / Working… / Done / Failed / Stopped`, visible from the first frame), **⚙ Settings** at the top-right;
- Left column cards: **SOURCE & DESTINATION** (source / destination entries + Folder / File / Save as / Folder), **OPTIONS** (engine segment buttons `Compress · core` / `Pack only · pack`, level combobox, threads 1–24, password + Show, hints and missing-engine warning), **ACTIONS** (Compress / Extract / Stop, elapsed timer, progress bar and percentage);
- Right column: dark live log (working scrollbar, monospace, 400-line cap);
- Bottom: full-width six-cell result strip (Original size / Archive size / Ratio / Saved / Speed / Elapsed).

**Settings window**

- Language: English / 简体中文 (English default; applies immediately after saving, switching all labels, hints, dialogs and log prefixes);
- Defaults: default compression level, default threads (0 = auto, all logical cores capped at 24);
- Behavior: confirm before overwriting an archive, confirm before extracting into a non-empty folder;
- Storage: atomically written to `%APPDATA%\zfuse\settings.json`, falls back to defaults when missing or corrupt; **never stores passwords**.

**Interface defects fixed**

- Engine selector `set_prog()` shared its name with the progress method and was shadowed, so clicking an engine button raised `TypeError` — progress renamed `set_progress()`;
- Five field labels (Source / Destination / Engine / Level / Password) were created without geometry management and invisible;
- Results moved from the narrow left column to a full-width bottom strip so they are not pushed out of the window;
- Source / destination buttons are packed from the right and entries can shrink, so buttons are no longer clipped by the card;
- Engine button wording shortened, field label width unified at 11 chars, log Text given an explicit width, scrollbar packed before Text — truncation and the disappearing scrollbar are gone;
- The header status pill started empty and the idle Stop button stayed pink-disabled — now Ready on first frame and grey when disabled.

**Verification**

- `py_compile gui/zfuse_gui.py` passed; `python gui/zfuse_gui.py --selftest` passed;
- Tk instantiation and interaction smoke (isolated temporary APPDATA):
  - 29 label widgets mapped and visible; Source / Destination / Engine / Level / Password all present;
  - Settings switched to Chinese, level L2, threads 3 and saved → `settings.json` contains `{"language": "zh", "level": "2", "threads": 3, ...}`, root title becomes "zfuse — 无损压缩器", button becomes "开始压缩", level name becomes "L2 均衡";
  - Switched back to English → title and buttons return to English;
  - Engine core / pack buttons switch correctly; queued progress event 42% refreshes; 460 log lines trimmed to 400 (401 text lines including the trailing empty line);
  - Real compress + extract of a small directory through the GUI worker threads: ratio 442.654x (small repeated-text sample), status Done, extracted content byte-identical to the original;
- Layout measurement: opened at 1100×900 on a 150% DPI, 2560×1600 desktop; `winfo_reqwidth/height` stay within 932×799 with no clipping; English, Chinese and Settings screenshots are archived:
  - ![English UI](zfuse-gui-v1.6.0-en.png)
  - ![Chinese UI](zfuse-gui-v1.6.0-zh.png)
  - ![Settings](zfuse-gui-v1.6.0-settings.png)
- Note: the interactive smoke script is a one-off verification tool under gitignored `build/` and is not part of regression; the release build's `--selftest` covers five levels + encrypted + pack round trips and dispatch.

---

## 8. Tests and benchmark scripts (review chapter 8 Q01–Q04, v1.5.0)

### Q01 — Hard assertions for both content and directory structure

- `bench_verify.py` compares directory sets, file key sets and sizes, reporting enumeration failures separately (renamed empty directories no longer slip through);
- New `zfuse_manifest.py`: `make <dir> <manifest.json>` writes a JSON manifest of paths / types / sizes / SHA-256; `check <manifest.json> <restored-dir>` compares item by item; regression verifies match / extra directory / same-size rewrite / single-file mode / single-file rewrite rejected.

### Q02 — Rewrite benchmark scripts to reject invalid samples

- `bench_ab.py` rewritten: per-config levels, AB/BA alternation, records params / status / time / size / SHA-256; failures or empty output are invalidated immediately; summary never divides by zero; unique temp directory;
- `bench_silesia.py` rewritten: defaults to `build/zfuse-core.exe`; one corpus list for both scopes; unique child work directory refused inside the corpus; `--standard` strictly validates Silesia's 12 file names and total 211,938,580 bytes; `--compress-only` / `--no-verify`; full restore verification; SKIP only for explicit `--skip-*`; non-zero exit on mandatory failures;
- Regression verifies failed commands no longer return 0, empty output is rejected, standard-list validation, and restore verification.

### Q03 — Fix statistical bias in the BWT self-test

- `zbwt_model_init` only fills the probability array and sets `nSym = 0` instead of treating probability init (0x04000400) as symbol counts;
- Final run `nrun++` counts an all-same block as 1 run instead of 0 / `inf`;
- `zbwt_test_file` covers a tail shorter than one block, checks `ferror`, reports decoded bytes vs raw-fallback bytes separately;
- Boundary samples are deterministic compressible data with truncation-must-be-rejected assertions (9/9 pass);
- 16 MiB cap tests cover adjacent-size assertions (limit and limit + 1 rejected); diagnostic `zbwt_debug_case` returns `int` counted in `ok` and the exit code;
- Fixed the encoder `col` leak and 8 unused timing-variable warnings;
- Result: SA-IS comparison, round-trip matrix, 9 boundary truncation rejections, cap tests and the overall result all pass.

### Q04 — Test coverage and release checks

- Regression grew 142 → **176** checks; lock tests report `SKIP` separately and are counted, no longer mixed into `PASS`; fixed ctypes `CreateFileW / CloseHandle` handle types; in this build both lock checks actually ran, 0 SKIP;
- New test groups: CLI contract (`--version / probe / test / list / --threads / --json / --no-bwt / unknown option`), packer trailing-byte policy, manifest, identical output at 1/2/4 threads, old-archive compatibility, GUI self-test, etc.;
- The regression work directory is refused if it contains the repository itself;
- `build.ps1` pipeline: compile → Python syntax checks → crypto self-test → BWT self-test → PyInstaller GUI freeze → assemble dist → GUI self-test → regression → `SHA256SUMS.txt` and zip → external `.zip.sha256` → extract final ZIP and re-check checksums, GUI self-test and regression;
- v1.6.0 build log (`build/build-v1.6.0.log`, gitignored):

~~~
[4/6] self-test → SELFTEST OK → regression
[5/6] checksums and zip
[6/6] extract final ZIP and re-check
PASS lines: 176
all PASS
~~~

---

## 9. Benchmarks and verification summary

**Environment**: Windows 11 x64 · Intel Core i7-14650HX (24 logical cores) · 15.7 GB · NVMe SSD · gcc 15.2.0 · Python 3.14.2 · 7-Zip 26.06 · zstd 1.5.7.

### 9.1 Silesia full corpus, whole-directory archive (v1.5.0 re-measurement; 24 threads; zfuse and 7-Zip ran twice with best time, identical bytes across runs)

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

> Timings on this machine vary by about ±10% with load; 7-Zip rows and the per-file table come from the 2026-12-11 measurement. The v1.5.0 rep-state fix shrinks L2 / L3 / L4 by 17,434 / 14,357 / 7,325 bytes. See `README.en.md` for the per-file and encryption-overhead tables.

### 9.2 Verification checklist

| Item | Result |
|---|---|
| Full five-level round-trip SHA-256 | 12/12 files, 211,938,580 bytes, 0 mismatches ✅ |
| Encrypted five-level full round-trip SHA-256 | 12/12 files, 0 mismatches ✅ |
| Plaintext output v1.3.0 vs v1.4.0 | byte-identical at all five levels ✅ |
| Crypto self-test (FIPS-197 / RFC 4231 / PBKDF2 / CNG cross-check) | pass ✅ |
| BWT self-test (SA-IS comparison / round-trip matrix / 9/9 truncation / 16 MiB boundary / diagnostics) | pass ✅ |
| `regress.py` | 176 PASS / 0 FAIL / 0 SKIP ✅ (v1.6.0 build and after extracting the ZIP) |
| `zfuse_manifest.py` | match / extra directory / same-size rewrite / single file all as expected ✅ |
| Cross-version reads | v1.4.1 and v1.5.0 both extract each other's L4/L5 archives with identical content ✅ |
| `zfuse-gui.exe --selftest` | `SELFTEST OK` twice: staged and after extracting the final ZIP ✅ |
| GUI bilingual / Settings / real compress-extract smoke | pass (section 7.3, manual verification script) ✅ |
| BWT wins (L4 / L5) | 13 tried 9 won saving 4,993,843; 51 tried 30 won saving 3,517,720 ✅ |

### 9.3 v1.6.0 release package

`dist/zfuse-win64-v1.6.0.zip`: 11,527,799 bytes; `SHA256 b15820053b18010595199df65d00abfda30c8bc14663aa9474906fc9fd477b8b`; external `.zip.sha256` alongside.

| File | Notes | SHA-256 (inside SHA256SUMS.txt) |
|---|---|---|
| `zfuse-core.exe` | Compress / extract, five levels; `--version` prints 1.6.0 | `4eaba18eb413d0f677b18e03c0dbf16b7d6bcb976dac8796cf2af0af233a54df` |
| `zfuse-pack.exe` | Pack / unpack only; `--version` prints 1.6.0 | `5e7ab9fcb5f4fc2d5c4e8492fb68557e8efcca2b8c483a3b4de8e6a54c2b6062` |
| `zfuse-gui.exe` | Frozen GUI (English default / Chinese switch / Settings) | `b8ba05f2c00df3729900d401e40c185014c5708b4e59625b8c1f50ac4f3a3ea1` |
| `zfuse_gui.py` | GUI source (61,252 bytes) | `f792afdfe1675eb4a2ada485c40217c073f93afe1892fc08918714f8ebc2a045` |
| `README.txt` | Package readme (v1.6.0, 7,231 bytes) | `299144514776f8025c019cce91962004e81c0cf25d6dc01cf1bb973c4521d845` |
| `LICENSE` | MIT | `51bed994af622c10ae153598ea09f5da76efef4dbc4e6bbe8f4ec8b801232440` |

The build pipeline extracted this ZIP after packing, verified `SHA256SUMS.txt`, and re-ran the GUI self-test and regression on the extracted directory; all passed.

---

## 10. Deferred items and known limitations

### 10.1 Explicitly not implemented (design / experiment stage)

- **Review section 9 next-generation format**: outer magic, per-block content checksums, index, per-file restore, streaming pipe input/output, and a full module split of `zfuse-core.c`. The review requires a design review and read-only prototype first; not touched this round; existing `ZPK2 / ZPK3 / PACK1 / PAK2` formats stay compatible.
- **Review section 6.3 per-level parameter sweep matrix**: controlled experiments for chain depth, BT4 depth, DP window, candidate counts, etc. were not done; only targeted fixes backed by concrete evidence landed.
- **GUI drag and drop**: still unimplemented on the roadmap.

### 10.2 Known limitations (kept honest)

| Limitation | Notes |
|---|---|
| No content checksum in plaintext archives | Only lengths, structure and paths are checked; a bit flip may stay structurally valid. Use `zfuse_manifest.py` for a sidecar content manifest; encrypted archives authenticate every frame with HMAC |
| Merging into a non-empty directory is not atomic | Requires `-y`; mid-way failure does not roll back written files; new / empty targets use a staging directory and leave nothing behind |
| Password strength is up to the user | PBKDF2 only slows offline guessing; weak passwords fall to dictionaries; a forgotten password cannot be recovered |
| About 0.5 s startup per encrypted operation | 600,000 PBKDF2 rounds, independent of archive size |
| L4 / L5 extraction still slower than 7-Zip -mx5 | Single-block inverse BWT and range decoding are serial, bounded by block count |
| Memory figures are formula estimates | No measured peak RSS; BWT permits may make blocks wait without changing output bytes |
| Windows only | Depends on Win32 APIs and bcrypt randomness; not ported to Linux / macOS |
| GUI cancel kills the process | `terminate` then `taskkill /F`, then the GUI cleans `.zfuse-tmp-*`; no cooperative cancellation and no power-loss-level rollback |
| GUI layout verification scope | Measured only at 1100×900 on a 150% DPI 2560×1600 desktop; other DPI / resolutions / very large system fonts were not individually verified |
| Interactive GUI tests are not in regression | Bilingual UI, Settings, layout and real compress/extract were verified by a one-off smoke script; the release build only runs `--selftest` automatically |
| v1.6.0 Silesia not re-measured | C compression code only changed its version string; v1.5.0 full-corpus figures apply |

---

## 11. Build and reproduction

~~~powershell
# One-command build: compile → Python syntax checks → crypto self-test → BWT self-test
#   → freeze GUI → assemble dist → GUI self-test → regression → SHA256SUMS.txt
#   + zip + .zip.sha256 → extract ZIP and re-check
.\build.ps1

# Compile only (when no Python / GUI freeze is needed)
gcc -O3 -Wall -Wextra -fstack-protector-strong -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va -I src -o build/zfuse-core.exe src/zfuse-core.c src/zfuse-bwt.c src/zfuse-crypto.c -lshell32 -lbcrypt
gcc -O3 -Wall -Wextra -fstack-protector-strong -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va -o build/zfuse-pack.exe src/zfuse-pack.c src/zfuse-crypto.c -lshell32 -lbcrypt
python -m py_compile gui/zfuse_gui.py regress.py bench_verify.py bench_ab.py bench_silesia.py zfuse_manifest.py
python gui/zfuse_gui.py --selftest
python regress.py build/zfuse-core.exe build/rt-local build/zfuse-pack.exe
~~~

- Run the GUI: `dist/zfuse-win64-v1.6.0/zfuse-gui.exe` (or `python gui/zfuse_gui.py` from source); `--selftest` runs without opening a window;
- Settings file: `%APPDATA%\zfuse\settings.json`; delete it to reset;
- Benchmark: `python bench_silesia.py <corpus dir> --standard --exe dist/zfuse-win64-v1.6.0/zfuse-core.exe`;
- Manifest: `python zfuse_manifest.py make <dir> <manifest.json>` / `check <manifest.json> <restored dir>`.

---

## 12. Review item checklist

| ID | Requirement | Version | Evidence (code / test) | Status |
|---|---|---|---|---|
| P0-01 | GUI dispatches five-level .zp / encrypted / .pak | v1.4.1 | `probe`; `archive_kind()`; regress `probe`, `t_gui_selftest`; two build `--selftest` runs | ✅ |
| P0-02 | Failure / cancel protect old targets and source dir | v1.4.1 | temp file + rename, staging dir, `-y`, volume serial + file index; 20+ transaction assertions in regress | ✅ |
| P0-03 | PACK1 final write, length, trailing-byte policy | v1.4.1 / v1.5.0 | `out_finish` / `out_abort`; PACK1 length formula; `test` strict / `d` tolerant+warning / `list` tolerant | ✅ |
| P0-04 | Empty dir vs enumeration failure; reject reparse points | v1.4.1 | `scan_dir` / `scan`; `FindNextFileW` errors; junction rejected | ✅ |
| P0-05 | Strict decode completion | v1.4.1 / v1.5.0 | Rejects empty archive / `cl==0` / out-of-range; strict range decoders; `test` reports structure vs HMAC honestly | ✅ |
| P0-06 | Extraction scope and resource/header pre-checks | v1.4.1 | Paths / reserved names / trailing dots / UTF-8 / header conflicts / 4M cap / disk space; mkdir only after whole-header validation | ✅ |
| Chapter 4 | Parallel extraction from independent frames | v1.4.0 | Reader / N decoders / writer pipeline; Silesia L5 9.23→1.10 s; encrypted five-level round trips | ✅ |
| Chapter 5 | Memory and concurrency budget | v1.5.0 | Dynamic slots, 50% RAM budget, BWT permits, summary output, failure handling | ✅ (RSS not measured) |
| 6.1 / 6.2 | BWT switch cost and explainability | v1.5.0 | `cl-1` cap, `ZFUSE_BWT_LOG`, `--no-bwt`, BWT saved statistics | ✅ |
| 6.3 | Per-level parameter sweep matrix | — | not done | ⏸ |
| 6.4 | Similarity ordering cost and consistent order | v1.5.0 | `ScoreHeap` ties by `apos`; class isolation; signature thread limit; OOM checks | ✅ |
| 6.5 | Fewer repeated file opens | v1.5.0 | Reader thread 4-slot `RCache` | ✅ |
| 7.1 | Clear start/end; thread-safe GUI | v1.5.0 / v1.6.0 | Debounce + request IDs, queued updates, 400-line log, final-state guard, cancel cleanup; v1.6.0 layout rewrite + bilingual + Settings | ✅ (interactive smoke) |
| 7.2 | Unified CLI contract | v1.5.0 | `probe / test / list / --version / --threads / --json / --no-bwt`; strict integer parsing | ✅ |
| Q01 | Hard assertions for structure and content | v1.5.0 | `bench_verify.py`; `zfuse_manifest.py`; manifest group in regress | ✅ |
| Q02 | Benchmark scripts reject invalid samples | v1.5.0 | `bench_ab.py` / `bench_silesia.py` rewrite; non-zero exit on failure, unique dirs, `--standard` | ✅ |
| Q03 | Fix BWT self-test statistical bias | v1.5.0 | 9/9 truncation rejection, final-run counting, `ferror`, 16 MiB boundary, diagnostics in exit code | ✅ |
| Q04 | Regression and release checks | v1.5.0 / v1.6.0 | 142 → 176 checks; SKIP separate; `build.ps1` double verification + `.zip.sha256` | ✅ |
| Chapter 9 | Next-generation format / module split | — | not done; awaits design review | ⏸ |
