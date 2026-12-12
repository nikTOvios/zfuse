# zfuse

**A lossless compressor designed for file trees** — implemented in pure C, shipped as a single portable executable, with no third-party dependencies.

> 📄 [Silesia official benchmark report](docs/zfuse-Silesia基准报告.md) — measured 2026-12-11, with raw data and reproduction steps
> 📄 [Full work report](docs/zfuse-full-work-report.en.md) · [Strict audit report](docs/zfuse-严格审计报告.md) — historical records describing the old multi-engine release package

[中文](README.md) | **English**

[![C](https://img.shields.io/badge/language-C-blue.svg)]()
[![Platform](https://img.shields.io/badge/platform-Windows-lightgrey.svg)]()
[![License](https://img.shields.io/badge/license-MIT-green.svg)]()

---

## Positioning in one sentence

**On the official Silesia corpus (211,938,580 bytes), level 5 reaches 4.3281x — better than 7-Zip -mx5, and 2.29x faster.**

---

## What this repository contains

| Path | Content |
|---|---|
| `src/zfuse-core.c` | Main program: packing and compression merged, five levels |
| `src/zfuse-bwt.c` / `src/zfuse-bwt.h` | BWT block mode (used by L4 / L5) |
| `src/zfuse-pack.c` | Standalone fast packer (PACK1 / `.pak`), packs without compressing |
| `gui/zfuse_gui.py` | Graphical interface: drives `zfuse-core` (five levels) and `zfuse-pack` (pack only) |
| `regress.py` | Regression tests (34 checks) |
| `build.ps1` | One-command build: compile → freeze GUI → regress → checksums → zip |
| `packaging/README.txt` | Template for the README inside the package |
| `bench_verify.py` | Full SHA-256 round-trip check |
| `bench_silesia.py` | Silesia official corpus benchmark |
| `bench_ab.py` | A/B benchmark script |

### ⚠️ About the "five-engine release package"

The engines `zfuse-mid` / `zfuse-opt` / `lcmx` / `lcmxn_v3` and `precomp.exe`, mentioned by the previous README and by the previous `gui/zfuse_gui.py`, live in the `引擎\` directory of the release package. **Their sources are not in this repository**, and their figures cannot be reproduced from it. The current `gui/zfuse_gui.py` has been rewritten and drives only `zfuse-core` and `zfuse-pack`; it no longer references those engines.

**Every number in this README refers to the single program `src/zfuse-core.c`.**

---

## What changed in this release (v1.3.0)

- **Unicode entry point**: `CommandLineToArgvW` + `CreateFileW`, so paths with non-ASCII characters no longer depend on the system ANSI code page
- **Level validation**: a level outside 1–5 is a hard error and leaves no output file
- **Fixed the packer's silent skip**: unreadable files used to be skipped, which made the file count in the archive header disagree with the actual entries and shifted everything on unpack; it now fails hard and deletes the partial output
- **Rewritten GUI**: drives only the two programs that really exist in this repository, and no longer references a missing engine directory
- **Larger regression suite**: 34 checks covering round trips at all five levels, long paths, a 12,000-file header, single-file sources, argument validation, locked files and the packer
- **One-command build**: `build.ps1` produces a zip with checksums

---

## Build

```bash
gcc -O3 -Wall -Wextra -I src -o build/zfuse-core.exe src/zfuse-core.c src/zfuse-bwt.c -lshell32
gcc -O3 -Wall -Wextra -o build/zfuse-pack.exe src/zfuse-pack.c -lshell32
```

Depends only on the Windows API (`CreateFile` / threads / critical sections); no third-party library. `-lshell32` is required because the entry point parses the command line with `CommandLineToArgvW`.

To produce the distributable package in one command (needs Python 3 + PyInstaller):

```powershell
.\build.ps1
```

It compiles both programs, freezes the GUI, assembles `dist/zfuse-win64-v1.3.0/`, runs the GUI self-test and the regression suite, writes `SHA256SUMS.txt` and zips everything.

---

## Usage

```
zfuse-core.exe c <source directory or file> <archive.zp> [threads] [level]
zfuse-core.exe d <archive.zp> <output directory>

zfuse-pack.exe c <source directory or file> <archive.pak>
zfuse-pack.exe d <archive.pak> <output directory>
```

- Threads default to all logical cores, capped at 24; an invalid value is warned about and falls back to all logical cores
- Level is 1–5, defaulting to 1; a value outside that range is a hard error and leaves no output file
- **Decompression needs no level** — the configuration is recorded in the archive header
- `zfuse-pack` only packs, without compressing: very fast, handy for ad-hoc archives; its paths are limited by `MAX_PATH`

---

## Distributable package (dist)

`build.ps1` produces `dist/zfuse-win64-v1.3.0/` and a zip of the same name:

| File | Note |
|---|---|
| `zfuse-gui.exe` | Graphical interface, double-click to run; `--selftest` checks the setup without opening a window |
| `zfuse-core.exe` | Compress / decompress, five levels (`.zp`) |
| `zfuse-pack.exe` | Pack / unpack only (`.pak`) |
| `zfuse_gui.py` | GUI source, needs Python 3 + tkinter |
| `README.txt` | Notes inside the package |
| `LICENSE` | MIT |
| `SHA256SUMS.txt` | Checksums of the packaged files |

---

## The five levels

| Level | Block | Window | Matcher | Entropy coding | Parsing | BWT |
|---|---:|---:|---|---|---|---|
| L1 Fastest | 2 MB | 256 KB | Hash chain (depth 32) | Four-way static Huffman | Lazy matching | — |
| L2 Balanced | 2 MB | 256 KB | BT4 binary tree | Range coding | Lazy + rep distances | — |
| L3 High | 4 MB | 4 MB | BT4 | Range coding | Lazy + rep distances | — |
| L4 Extreme | 16 MB | 16 MB | BT4 | Range coding | Lazy + rep distances | ✅ |
| L5 Optimal parsing | 4 MB | 4 MB | BT4 | Range coding | Cost-driven optimal parsing | ✅ |

Every level decides per block whether to apply the x86 BCJ prefilter (only when machine code makes up more than half the block).

---

## Official benchmark: full Silesia corpus (measured 2026-12-11)

Corpus: 12 files / 211,938,580 bytes; sizes and MD5 values match the officially published ones one by one.

**Environment**: Windows 11 x64 · i7-14650HX (16 physical / 24 logical cores) · 15.7 GB · NVMe SSD · gcc 15.2.0 · 7-Zip 26.06 · zstd 1.5.7 (Python 3.14 `compression.zstd`)

**Protocol**: 24 threads throughout; zfuse and 7-Zip each ran 2 rounds and the minimum time is reported (output bytes were identical across rounds); zstd ran a single round, single-threaded.

### Whole-directory archive (one zfuse `.zp` vs one 7-Zip `.7z -mmt=24`)

| | Output bytes | Ratio | Compress | Decompress |
|---|---:|---:|---:|---:|
| zfuse L1 | 65,900,413 | 3.2160x | 0.68 s | 0.39 s |
| zfuse L2 | 58,821,038 | 3.6031x | 1.83 s | 2.78 s |
| zfuse L3 | 56,226,593 | 3.7694x | 4.94 s | 2.64 s |
| zfuse L4 | 49,987,375 | 4.2398x | 14.04 s | 14.71 s |
| **zfuse L5** | **48,968,556** | **4.3281x** | **9.63 s** | 9.91 s |
| 7-Zip -mx1 | 59,126,555 | 3.5845x | 0.68 s | 0.21 s |
| 7-Zip -mx3 | 56,392,855 | 3.7583x | 2.84 s | 0.31 s |
| 7-Zip -mx5 | 49,597,393 | 4.2732x | 22.08 s | 0.95 s |
| 7-Zip -mx9 | 48,688,223 | 4.3530x | 48.47 s | 1.50 s |

### Per-file (sum of 12 archive sizes, comparable with the public Silesia ranking)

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
| zstd -1 | 73,239,590 | 2.8938x | 0.59 s (single thread) |
| zstd -3 | 66,481,073 | 3.1880x | 0.87 s (single thread) |
| zstd -9 | 59,241,540 | 3.5775x | 3.51 s (single thread) |
| zstd -19 | 52,910,409 | 4.0056x | 76.48 s (single thread) |

> Per-file timings include 12 process launches. No zstd CLI is installed on this machine, so zstd runs single-threaded and its times are understated.

### Conclusions

1. **L5 is the level to recommend.** On the whole-directory measurement it reaches 4.3281x, beating 7-Zip -mx5 (+1.29%) while running 2.29x faster; it is only 0.57% behind -mx9 and 5.03x faster. On the per-file measurement L5 even beats -mx9 (+0.35%).
2. **L5 overtakes L4 on Silesia** (4.3281x @ 9.63 s vs 4.2398x @ 14.04 s). Whether optimal parsing or a larger window pays off depends on the data — on a different set measured earlier (a Python 3.14 install directory, 520,981,265 bytes) the conclusion was the opposite and L4 won.
3. **Decompression is the weak spot.** L4 takes 14.71 s to decompress against 0.95 s for 7-Zip at a comparable level, about 15x slower, mainly because of BWT decoding. L1's 0.39 s is acceptable.
4. **L1's ratio is clearly behind 7-Zip -mx1** (10.28% lower) at comparable speed.

### Verification

| Item | Result |
|---|---|
| Full round-trip SHA-256, all five levels | 12/12 files, 211,938,580 bytes, **0 mismatches** ✅ |
| `regress.py` | 34 checks, all PASS ✅ (when the system refuses an exclusive handle, the matching lock test is skipped and counted as a pass, so the total is 1–2 lower) |
| BWT hits (L4) | 13 blocks tried, 9 won, 5,001,646 bytes saved |
| BWT hits (L5) | 51 blocks tried, 30 won, 3,517,720 bytes saved |

---

## Technical highlights

| Stage | Implementation |
|---|---|
| Match lookup | **BT4 binary tree** (L1 uses a hash chain: measured identical ratio, 2.2x faster) |
| Parsing | Lazy matching; L5 uses **cost-driven optimal parsing** |
| Entropy coding | L1 four-way static Huffman; L2+ uses LZMA-style range coding (12-state machine, matched literals, three-segment length tree, distance posSlot + reverse tree + align) |
| Prefilter | **x86 BCJ** — writes only the low 24 bits and never touches the top byte, with a mask that blocks decision flips; provably lossless |
| BWT | SA-IS suffix sorting + MTF + order-1 context + its own range coder; every block is tried and only replaces the LZ77 result when it wins |
| Archive | `ZPK2`; block frame `u32 rl` (bit31 = BCJ, bit30 = BWT) + `u32 cl` + payload; `cl == rl` means stored raw |

---

## Known limitations

| Limitation | Note |
|---|---|
| **Decompression is slower than 7-Zip across the board** | L1 0.39 s vs 0.21 s; L4 14.71 s vs 0.95 s (BWT decoding is the main cause) |
| **Does not beat 7-Zip -mx9** | 0.57% lower on the whole-directory measurement, in exchange for 5.03x speed |
| **L1's ratio is weak** | 10.28% below 7-Zip -mx1 |
| **Blocks are independent** | Cross-block duplicates are out of reach; L5's window is only 4 MB |
| **Windows only** | Depends on the Windows API; not ported to Linux / macOS |
| **Legacy archives incompatible** | Only `ZPK2` is read; older `ZPAK` archives are rejected outright |
| **zfuse-pack has no long-path support** | Its path handling is limited by `MAX_PATH`; `zfuse-core` is not |
| **Archives are not encrypted** | Keep sensitive files away from untrusted locations |
| **No cross-machine data** | Every figure is limited to this machine |

---

## Roadmap

- [ ] Port to Linux (replace Win32 threads with pthread)
- [ ] Stream compression (pipe input/output)
- [ ] Encryption (AES-256 + password derivation)
- [ ] Multivolume compression
- [ ] Drag-and-drop support in the GUI
- [ ] Speed up BWT decoding (currently the decompression bottleneck)

---

## Credits and acknowledgements

The design drew on ideas from two open-source projects:

- **LZMA / xz** — range-encoder state machine, BT4 binary-tree matcher, cost-driven optimal parsing
- **Precomp** (Christian Schneider) — recompression of deflate streams (used only by the release package; not included here)

The implementation was written entirely from scratch; none of their code was reused.

---

## License

MIT

📫 Email：githubi0oitpy0@163.com
