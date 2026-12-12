# zfuse Compressor · Full Work Report

> ⚠️ **How to read this report**
> **Chapters 1–14** describe the old multi-engine release package (`zfuse-core` / `zfuse-mid` / `zfuse-opt` / `lcmx` / `lcmxn_v3` + Precomp). Those engines' sources are not in this repository, so their figures cannot be reproduced from it; the "Silesia" sections also use a 33.5 MB sample rather than the full corpus.
> **Chapter 15** records the code currently in this repository (`src/zfuse-core.c`, a single binary with five levels); its figures are reproducible. Current performance numbers are also in the [Silesia official benchmark report](zfuse-Silesia基准报告.md) (measured 2026-12-11).

> Report date: 2026-11-30
> Nature: **pure work record** — what was actually done, measured, changed, and where it failed
> Principles: all data measured locally; failed items listed honestly; estimates and measurements are labeled separately; untested items are marked "not measured"

---

## 1. Environment

| Item | Configuration |
|---|---|
| Operating system | Windows 11 64-bit |
| CPU | Intel Core i7-14650HX (24 logical cores) |
| Memory | 15.7 GB |
| Storage | NVMe SSD |
| Compiler | MinGW-w64 gcc 15.2.0 |
| Baseline tools | 7-Zip 26.04 (x64), zpaq (`-m5`) |
| GPU | RTX 5060 Laptop, sm_120, 26 SM, 8.5 GB |
| GPU toolchain | CuPy 14.2.0 + CUDA 12.9.2 (`cupy-cuda12x[ctk]`, **no nvcc**) |

---

## 2. Datasets

### 2.1 A: Real backup set

| Item | Value |
|---|---|
| Location | Local real backup directory (private path redacted) |
| Size | **17,429 files / 2,834 directories / 2,252,686,318 bytes** |
| Profile | About **44.7% already-compressed formats** (.zip 305 MB, .apk 247 MB, .gz 197 MB, .jar 116 MB, .zstd 41 MB, .mov 33 MB) |

### 2.2 B: Compliance multi-file benchmark (self-built)

| Item | Value |
|---|---|
| Location | Self-built multi-file benchmark directory (private path redacted) |
| Size | **7,419 files / 63,044,624 bytes (60.1 MB)** |
| Source (GitHub pinned tags) | zlib v1.3.1, lua v5.4.7, libpng v1.6.44, nlohmann/json v3.11.3, curl-8_11_1, freetype VER-2-13-3, zstd v1.5.6 |
| Composition | .c 1,159 / 19.16 MB, .h 720 / 6.50 MB, .png 233 / 5.53 MB, .md 1,151 / 3.30 MB, no extension 2,065 / 4.76 MB, .hpp 55 / 2.54 MB, .cpp 401 / 2.21 MB |
| File size | Median 1,492 B, mean 8,497 B, maximum 1,703,752 B |

### 2.3 C: Silesia standard corpus sample

- Source: Silesia corpus (equal-sized sample and concatenation of 12 files)
- Size: **33,554,424 bytes**
- Files: dickens / mozilla / mr / nci / ooffice / osdb / reymont / samba / sao / webster / x-ray / xml

---

## 3. Implemented versions (chronological)

### 3.1 zpack — pure LZ + packing

| Item | Value |
|---|---|
| Files | `zpack.c` / `zpack.exe` |
| Approach | Multi-threaded (2 MB blocks × N workers), hash-chain matching, **no entropy coding**, files sorted by extension |
| Measured (dataset A) | **1.2785x / 2.32 s / 971 MB/s** |
| Round-trip check | Full SHA-256 over 17,429 files, **0 mismatch** ✅ |

### 3.2 zfuse_h — Huffman literals added

| Item | Value |
|---|---|
| Files | `zfuse_h.c` / `zfuse_h.exe` |
| Approach | On top of zpack, Huffman coding for literals (`hl` table, 256 bytes) |
| Measured (A) | **1.2893x / 2.59 s** (+0.83%) |
| Round-trip check | Full SHA-256 over 17,429 files, **0 mismatch** ✅ |

### 3.3 zpackx — bitwise binary arithmetic coding (**rejected**)

| Item | Value |
|---|---|
| Files | `zpackx.c` / `zpackx.exe` / `zpackx0.exe` |
| Approach | Per-bit adaptive arithmetic coding over literals |
| Measured (A) | order-1: +1.26%, 2.17x slower; order-0: +0.64%, 2.0x slower |
| **Reason for rejection** | **Only an encoder was implemented, with no decoder → the output could not be restored** |

### 3.4 zfuse_l — LZMA-class entropy coding (first usable high-ratio tier)

| Item | Value |
|---|---|
| Files | `zfuse_l.c` / `zfuse_l.exe` and several variants |
| Implemented mechanisms | LZMA-style range encoder (`RBITS 11`, `RMOVE 5`), 12-state machine, **matched literals**, four repeated distances, three-segment length tree (low/mid/high), distance posSlot + reverse tree + direct bits + align, lazy matching |

**Step-by-step progression (dataset A)**

| Configuration | Output | Ratio | Time |
|---|---:|---:|---:|
| 2 MB block, 4 candidates | 1,665,156,420 | 1.3528x | 24.86 s |
| + 16 candidates | 1,662,201,703 | 1.3552x | 26.50 s |
| + lazy matching | 1,659,581,564 | 1.3574x | 26.35 s |
| + 8 MB block | 1,647,219,308 | 1.3676x | 86.57 s |
| **+ hash table H20→H23 + 32 candidates** | 1,645,417,772 | **1.3691x** | **22.80 s** |
| + 16 MB block / H24 | 1,634,842,750 | 1.3779x | 25.07 s |
| + lc=4 lp=1 | 1,632,743,446 | 1.3797x | 25.43 s |
| + 32 MB block / H25 | 1,629,696,680 | 1.3823x | 30.30 s |

**Key finding**: the hash-table width must scale together with the block size. With an 8 MB block and 1M buckets (H20), each bucket held eight collisions and the chain was full of invalid candidates — **slow and poor**; enlarging to 8M buckets (H23) gave `89.14 s → 22.20 s` (4x faster) and a better ratio as well.

### 3.5 lcmx / lcmxn_v3 — context mixing (CM)

| Version | Ratio (A) | Time | Round-trip check |
|---|---:|---:|---|
| lcmx | 1.3975x | 1039.9 s (17.3 min) | Byte-level pak + SHA-256 ✅ |
| **lcmxn_v3** | **1.4211x** | 2251.9 s (37.5 min) | Full SHA-256 over 17,429 files ✅ |

**Established fact**: block size has no effect at all on CM ratio (8→32 MB +0.00%, 8→64 MB −0.01%); lcmxn_v3's advantage comes from 19 ICM tables + a 30-model NIN mixer (lcmx has 15 tables + 3 match models).

### 3.6 zfuse_opt — BT4 binary tree + cost-driven optimal parsing (final main engine)

**Architecture**

| Component | Role |
|---|---|
| `bt4_insert_find()` | Returns **all** match lengths (strictly increasing) plus distance in one call; the traversal carries the known common prefixes `len0/len1`, avoiding a rescan from zero for each candidate |
| `ProbPrices[128]` + price_* | Bit-cost table and price functions |
| `best_action_at()` | Enumerates literals / four rep distances / all BT4 lengths, selecting by **bits-per-byte** |
| Look-ahead | Only when the current best is a true match, considers "emit d literals first, then take the match" |
| **Adaptation** | Block-level sampling; blocks with a hit rate below 5% take the greedy fast path |

**Measured (three datasets)**

| Dataset | Output | Ratio | Time | 7z -mx1 baseline |
|---|---:|---:|---:|---:|
| Multi-file 60.1 MB | 17,184,364 | **3.6687x** | 2.46 s | 3.4699x / 1.21 s |
| Silesia 33.5 MB | 11,859,080 | **2.8294x** | 3.38 s | 2.6993x / 0.32 s |
| Backup set 2.25 GB | 1,631,100,757 | **1.3811x** | 32.78 s | 1.3621x / 16.78 s |

**Round-trip check**: all three passed (7,419 files / Silesia / 17,429 files; full SHA-256, **0 mismatch**)

---

## 4. Full measured comparison tables

### 4.1 Multi-file benchmark 60.1 MB (7,419 files)

| Compressor | Output | Ratio | Time |
|---|---:|---:|---:|
| zfuse-core (zpack) | not measured | — | — |
| 7z -mx1 | 18,168,998 | 3.4699x | 1.21 s |
| 7z -mx9 | 15,454,933 | 4.0793x | 14.84 s |
| Old greedy zfuse_l | 18,948,260 | 3.3272x | 1.69 s |
| **zfuse_opt** | **17,184,364** | **3.6687x** | 2.46 s |

### 4.2 Silesia sample 33.5 MB

| Compressor | Output | Ratio | Time |
|---|---:|---:|---:|
| zpaq -m5 | 9,338,500 | 3.5931x | 103.52 s |
| 7z -mx9 | 10,908,958 | 3.0759x | 8.03 s |
| 7z -mx1 | 12,430,796 | 2.6993x | 0.32 s |
| **zfuse_opt** | **11,859,080** | **2.8294x** | 3.38 s |
| Old greedy zfuse_l | 13,000,516 | 2.5810x | 0.51 s |

### 4.3 Backup set 2.25 GB (17,429 files)

| Compressor | Output | Ratio | Time |
|---|---:|---:|---:|
| zfuse-core | 1,761,919,415 | 1.2785x | 2.32 s |
| zfuse-mid | 1,688,445,253 | 1.3342x | 7.45 s |
| 7z -mx1 | 1,653,798,043 | 1.3621x | 16.78 s |
| Old greedy zfuse_l | 1,642,488,372 | 1.3715x | 25.8 s |
| **zfuse_opt (adaptive)** | **1,631,100,757** | **1.3811x** | **32.78 s** |
| lcmx | 1,611,910,309 | 1.3975x | 17.3 min |
| lcmxn_v3 | 1,585,138,247 | 1.4211x | 37.5 min |

### 4.4 7-Zip dictionary-size controlled experiment (multi-file benchmark)

| 7z configuration | Output | Ratio | Time |
|---|---:|---:|---:|
| `-md=64k` | 18,981,374 | 3.3214x | 1.36 s |
| **`-md=256k` (`-mx1` default)** | 18,168,998 | **3.4699x** | **1.21 s** |
| `-md=1m` | 17,578,288 | 3.5865x | 1.79 s |
| `-md=2m` | 17,334,330 | 3.6370x | 2.35 s |
| `-md=16m` | 17,065,957 | 3.6942x | 7.43 s |

**Inference**: the default `-mx1` time of 1.21 s matches `-md=256k` exactly, so its default dictionary is **256 KB**. This implementation used a 2 MB dictionary (eight times larger) and reached only 3.2666x, a 6.2% gap → **confirming the gap lies in parsing quality, not dictionary size**.

---

## 5. Record of failed / ineffective attempts

### 5.1 On zpack (pure LZ)

| Attempt | Gain | Cost | Verdict |
|---|---:|---:|---|
| Bitwise arithmetic coding order-1 | +1.26% | 2.17x slower | ❌ |
| Bitwise arithmetic coding order-0 | +0.64% | 2.0x slower | ❌ |
| Block 2→8 MB | +0.85% | 23% slower | ❌ |
| Block 2→16 MB | +1.32% | 26% slower | ❌ |
| Hash table 2²⁰→2²² | +0.11% | 14% slower | ❌ |
| Lazy matching | +0.004% | — | ❌ |
| Multi-threaded parallel file read | +1% | — | ❌ |
| Sort by extension | +0.18% | 0 | ✅ adopted |
| Match distance 1→2 MB | +0.12% | 0 | ✅ adopted |

### 5.2 On lcmx (CM)

| Attempt | Gain | Cost | Verdict |
|---|---:|---:|---|
| tbits 20→22 | +0.10% | +31% time | ❌ |
| tbits 20→24 | +0.18% | +38% time | ❌ |
| Block 8→32 MB | +0.00% | 0 | ❌ |
| Block 8→64 MB | −0.01% | 0 | ❌ |

### 5.3 On zfuse_l / zfuse_opt (speed)

| Attempt | Result |
|---|---|
| 64-bit match length + `__builtin_ctzll` | 87.17 → 88.42 s, **ineffective** |
| 4-byte equality fast filter on chain + bestLen pruning | 87.85 → 89.35 s, **ineffective** |
| Compiler `-march=native` | 30.56 → 30.61 s, **ineffective** |
| Compiler `-Ofast -funroll-loops` | 30.56 → 31.20 s, **ineffective** |
| Software prefetch (`__builtin_prefetch` on chain node + data) | 0.94 → 0.99 s, **slower** |
| Cost-driven single-step look-ahead | Silesia 2.5927 → 2.5771x, **worse** |
| Corrected matched-literal price | Output bytes identical, **no change** |
| BTVAL 64→12 (BT4 tree depth) | Dataset A 87.81 vs 87.82 s, **zero difference** |
| LAZYD 4→1 (look-ahead depth) | Only 5% |
| 8-byte scan replacing per-byte expansion | 3.29 → 3.31 s, **zero difference** |
| Hash chain + cost/byte (bypassing BT4) | 3.3218x, **worse than greedy 3.3272x** |
| SONBITS: son working set 64→8 MB | 10% faster, ratio drops 0.8%, **not worthwhile** |
| Removed redundant zero-write on empty buckets | 61.97 → 63.23 s, **zero difference** (reverted) |

### 5.4 Other architectural explorations

| Direction | Result | Verdict |
|---|---|---|
| Content deduplication (4 KB blocks) | Duplicate rate **0.11%** | ❌ |
| Content deduplication (64 KB blocks) | **0.00%** | ❌ |
| LSTM mixer (full BPTT) | 1.032x but **18.6 KB/s** | ❌ |
| cmix match model | Already have three match models (limit 4095 vs 255) | ❌ regression |
| precomp + `zpack` | **−29.46% (worse)** | ❌ |
| GPU-accelerated CM | see Chapter 7 | ❌ |
| GPU-accelerated match lookup | see Chapter 8 | ❌ |

---

## 6. Bugs located and fixed

### 6.1 Container / codec class

| # | Symptom | Root cause | Fix |
|---|---|---|---|
| 1 | `bad magic` / heap overflow | Huffman `hl` code-length table allocated for 128 symbols, but there are 256 | Allocation / write / read / counting all changed to 256 |
| 2 | Block 0 (containing `Z`=0x5A) was written out as file data | `do_unpack` **wrote before reading the next block** at loop entry | Changed to read the next block first at loop entry |
| 3 | `NUMREPS` undefined | Missing macro | Added `#define NUMREPS 4` |

### 6.2 BT4 + optimal parsing class (four critical bugs)

| # | Symptom | Root cause | Fix |
|---|---|---|---|
| **4** | Price inflated ~350x (`litCost=502360`, should be ~144) | The `ProbPrices` generation formula was copied incorrectly: it used `w=i`, but should be `w=(i<<4)+8` then square and take the high bits; **32-bit overflow caused negative wraparound** | **Switched to a logarithmic formula** `ProbPrices[i]=round(-log2(((i<<4)+8)/2048)*16)` (PP[0]=128, PP[64]=16, PP[127]=0 verified correct) |
| **5** | Ratio only 1.69x, `match=0` (almost all literals) | `best_action_at` compared **total cost**: an 8-byte match 193 vs one literal 129 → the match always lost | Changed to **cost per byte**: `c*bestLen < bestCost*L`. After the fix, match=115,409 |
| **6** | Decompression desync / `bad block0` | BT4 returned `delta = pos-c`, while the encode/decode convention is `dist = pos-c-1` (decoder `from=op-d-1`) | `dists[n] = delta - 1u` |
| **7** | Single-byte error, no subsequent drift (`png.h` offset 130,033) | The `len0/len1` prefix assumption in the BT4 traversal did not hold; it **reported a match longer than the true length** (reported 13, actual 11) | Before recording, `match_len(pb,cb,lenLimit)` **re-checks the true length**; when the guard is exhausted, `*ptr0=*ptr1=0` terminates the new node |

**How bug 5 was found**: BT4 found 2.39 million match pairs, average length 8.2, yet selected none. A statistics probe printing `lit/match/rep` counts revealed it (`lit=1048201, match=0`).

**How bug 7 was found**: single-file round-trip failure on `png.h` (143 KB) → bisected to offset 130,033 → decision tracing showed `ip=130022, len=13, dist=75063`: the first 11 bytes matched, the error began at byte 12 → the true match was judged to be only 11.

### 6.3 Cross-configuration compatibility (**data race**)

| Item | Content |
|---|---|
| Symptom | An archive written with configuration A could not be read by B; the lc=4 configuration could not even read its own archive |
| Surface cause | Block size / HBITS / lc / lp were compile-time constants, and the decompressor allocated buffers from its own constants |
| **True root cause** | **`g_lc`/`g_lp` were global variables.** Worker thread 0 temporarily changed `g_lc` to 3 while compressing the header block, and **other threads read and wrote it concurrently** → it was polluted.<br>lc=3 configuration: the rewrite amounted to no change → the race was benign and looked normal;<br>**lc=4 configuration: polluted → literal context scrambled → all 7,419 files were wrong** |
| Fix | ① Move `lc`/`lp` into the `Models` structure (per-block, eliminating global state)<br>② Pack block size + lc + lp into the header word (low 25 bits BSZ, bit 28 stores `lc-3`, bit 30 stores lp)<br>③ The decoder **reallocates buffers** according to the header BSZ<br>④ **The header block is fixed to lc=3/lp=0** for encode/decode, decoupled from the block configuration (resolving the circular dependency of "the configuration is not yet known when decoding the header") |
| Verification | **3×3 cross matrix, 9/9 all passed** (any inter-decompress among 2MB lc3lp0 / 4MB lc4lp0 / 8MB lc4lp1) |

---

## 7. GPU-accelerated CM (rejected)

### 7.1 Test kernel

Only "predict + mix + update per bit": K model table lookups + online mixer update, NS concurrent streams.

### 7.2 Measured throughput

| K (models) | Table bits | Table VRAM | Throughput |
|---|---:|---:|---:|
| 4 | 14 | 268 MB | 46.2 MB/s |
| 6 | 14 | 403 MB | 28.8 MB/s |
| 12 | 14 | 805 MB | 13.5 MB/s |
| 20 | 14 | 1,342 MB | 7.7 MB/s |
| 6 | 18 | 3,221 MB | 16.5 MB/s |
| 12 | 18 | 6,443 MB | 8.2 MB/s |
| 20 | 18 | 5,369 MB | 2.7 MB/s |
| 32 | 16 | 4,295 MB | 2.3 MB/s |

### 7.3 Reasons for rejection

`lcmxn_v3` has 19 ICM tables × 2²⁰ × 4 bytes = **79.7 MB per stream**.

| Concurrent streams | VRAM required | 8 GB VRAM |
|---|---|---|
| 256 | 20.4 GB | Does not fit |
| 100 | 8.0 GB | Just fills it |
| 64 | 5.1 GB | Fits |

Along the K≈20 curve, throughput is about **2.7 MB/s**. **Configurations that reach above 15 MB/s use model scales far weaker than the CPU CM; those close to a real CM reach only 2.7–7.7 MB/s.**

**Root cause**: CM ratio relies on "large model tables per stream," while GPU throughput relies on "many concurrent streams"; **the two compete for the same VRAM and cancel each other out**.

---

## 8. GPU-accelerated match lookup (rejected)

### 8.1 Test design (two distortions once made the data completely invalid)

| Pitfall | Symptom | Root cause | How to detect |
|---|---|---|---|
| Too many hash buckets | Reported **2311x / 26 GB/s** | HBITS=23 with an 8 MB block → 2²³ buckets hold 8 million positions, **nominal chain length ≈ 1, kernel spinning idle** | When latency and theoretical throughput are out of scale, compute the nominal chain length first |
| Wrong chain start | "Visited nodes 0.0", time did not vary with K at all | `head[h]` stores the **last** position for that hash, usually ≥ p → `c>=p` breaks immediately; the walk should start from `prev[p]` | Must verify that time grows linearly with K and the number of visited nodes |

### 8.2 Valid data after correction

| Data | K | Search throughput | Visited nodes | CPU BT4 baseline | Speedup |
|---|---:|---:|---:|---:|---:|
| dickens text | 16 | 1199.9 MB/s | 9.9 | 11.4 MB/s | 105x |
| | **64** | **241.2 MB/s** | 35.1 | 11.4 MB/s | **21x** |
| | 256 | 87.8 MB/s | 109.7 | 11.4 MB/s | 7.7x |
| Incompressible zip | 16 | 1128.8 MB/s | 11.5 | 5.3 MB/s | 213x |
| | **64** | **711.3 MB/s** | 15.9 | 5.3 MB/s | **134x** |
| | 256 | 674.7 MB/s | 16.3 | 5.3 MB/s | 127x |

### 8.3 End-to-end test

| Data | End-to-end | CPU baseline (single thread) | Speedup | Ratio |
|---|---:|---:|---:|---:|
| dickens text | 883.8 ms | 6014.4 ms | **6.80x** | 2.5961x |
| Incompressible zip | 1733.9 ms | 2121.8 ms | 1.22x | 1.0302x |

**Breakdown**: GPU chain build 0.5/0.3 ms + GPU search 29.0/11.5 ms + PCIe transfer-back 17.2/16.0 ms = **46.7/27.8 ms**; **CPU parsing 781.2/1638.1 ms**.

### 8.4 Reasons for rejection (three, all measured)

**① Ratio is inferior to the existing greedy version across the board**

| Data | GPU single match | Greedy zfuse_l | BT4 optimal |
|---|---:|---:|---:|
| dickens text | 2.5978x | **2.6202x** | 3.2550x |
| Multi-file source | 3.7247x | **4.5363x** | 5.5353x |
| Compressed zip | 1.0301x | 1.0307x | 1.0308x |

**② Real speedup is only 1.3–2.8x** (originally estimated 4.6–9.6x from "parsing throughput 5–10 MB/s × 24 threads"; measured parsing on incompressible data was only 4.9 MB/s)

**③ No nvcc; cannot be integrated into the product**
The compressor is a pure-C standalone executable compiled by gcc. Using the GPU would require: nvcc to compile CUDA (**not installed**), embedded NVRTC in C (extremely complex), or relying on Python scheduling (breaking standalone distribution).

**Position check** (showing it is squeezed from both sides):

| Scheme | Throughput | Ratio (multi-file source) |
|---|---:|---:|
| zfuse-core (pure LZ) | **971 MB/s** | Low |
| GPU version (est.) | ~120–245 MB/s | 3.72x |
| zfuse_l (greedy) | 87 MB/s | **4.54x** |

---

## 9. Precomp pipeline

### 9.1 Standalone tool

`zfuse_precomp.py`, two modes:
```
python zfuse_precomp.py build  <input directory> <output directory>
python zfuse_precomp.py verify <output directory> <original directory>
```

| Step | Description |
|---|---|
| 1 Scan | Identify files containing deflate/zlib streams (.zip/.apk/.jar/.gz/.tgz/.docx/.xlsx/.pptx/.epub/.swf) |
| 2 **Per-file trial** | Scheme A: compress directly; scheme B: expand with `precomp -cn -t+zg` → compress the expanded stream. **Keep the smaller output** |
| 3 Assemble | Staging directory + `manifest.json` recording the method |
| 4 Restore | Decompress archive → `precomp -r -o<out> <pcf>` → SHA-256 comparison |

### 9.2 Measured results

**Results differ completely by backend**

| Backend | Gain |
|---|---:|
| `zpack` (pure LZ, no entropy coding) | **−29.46%** |
| **`zfuse_l` (LZMA-class)** | **+6.87%** |
| `precomp -cl` (built-in LZMA2) | +21.69% |

**Per-file detail**

| File | Original | Direct | After precomp | Gain |
|---|---:|---:|---:|---:|
| tar.gz sample (196.8 MB) | 206,383,106 | 205,860,092 | **183,280,638** | **+11.0%** |
| zip sample (92.2 MB) | 96,650,928 | 94,702,757 | **91,804,435** | **+3.1%** |
| zip sample (42.7 MB) | 44,776,336 | 44,776,441 | 44,764,765 | +0.0% |

**Round-trip check**: 5/5 files, 0 missing, 0 mismatch ✅

### 9.3 Integrated into the product

`precomp.exe` (828 KB) is packaged into the product directory; the GUI adds a checkbox "Enable precomp preprocessing".

**GUI additions**: `_precomp_trial()` (per-file trial), `_cw_precomp()` (staging + manifest), `_dw_precomp()` (reverse restore per manifest), `precomp_path()`, `PRECOMP_CAND`.

**End-to-end verification (through the GUI's own code path)**: the manifest correctly records 2 direct + 2 precomp; archive 232,695,534 bytes; **4 files, 0 mismatch ✅**

**Bug fixed along the way**: in `_cw_precomp`, non-candidate files were **not written to the manifest**, so they were skipped on restore (first test: `dickens.txt` missing → FAIL).

---

## 10. Solving the speed issue: adaptive parsing

### 10.1 Segmented timing (locating the root cause)

| Data | Positions | rep | **BT4** | lit |
|---|---:|---:|---:|---:|
| Incompressible (zip 8 MB) | 7,991,256 | 4% | **81%** (1.51 s) | 14% |
| Highly compressible (dickens 8 MB) | 880,683 | 2% | **94%** (0.70 s) | 4% |

**BT4 is the sole bottleneck**, and its cost — four random memory accesses per byte — is an inherent property; the thirteen earlier optimizations targeting it were all ineffective.

### 10.2 Approach

Instead of optimizing a single operation, **reduce the number of calls**:

| Component | Approach |
|---|---|
| `block_hit_rate()` | Sample 256 KB at the block start; use a 2¹⁶ small hash to measure the "percentage of positions that find a 3-byte match within 64 KB" |
| Decision | `hitRate < ADAPT_TH` (default **5%**) → the block takes the fast path |
| `greedy_fast_block()` | Greedy + hash-chain parsing (no BT4 tree built, no cost DP), retaining the match gain |

### 10.3 Threshold sweep (backup set 2.25 GB)

| Threshold | Ratio | Time |
|---|---:|---:|
| Original (all optimal) | 1.3835x | 63.89 s |
| 2% | 1.3814x | 35.82 s |
| **5% (adopted)** | **1.3811x** | **32.78 s** |
| 10% | 1.3807x | 32.02 s |
| 20% | 1.3806x | 32.03 s |

### 10.4 Final effect

| Data | Original | **Adaptive 5%** | Change |
|---|---|---|---|
| **Backup set 2.25 GB** | 1.3835x / 63.89 s | **1.3811x / 32.78 s** | **1.95x faster**, ratio −0.17% |
| **Multi-file 60 MB** | 3.6687x / 2.46 s | **3.6687x** | **fully lossless** |

**Round-trip check**: full SHA-256 over 17,429 files, **0 mismatch ✅**

---

## 11. Current product state

### 11.1 Five-tier ladder (engine directory)

| Tier | Engine | kind | Ratio (backup set) | Time |
|---|---|---|---:|---:|
| Fastest | zfuse-core | zp | 1.2785x | 2.32 s |
| Balanced | zfuse-mid | dir | 1.3342x | 7.45 s |
| **Optimal-fast** | **zfuse-opt** | zp | **1.3811x** | **32.78 s** |
| High | lcmx | cm | 1.3975x | 17.3 min |
| Extreme | lcmxn_v3 | cm | 1.4211x | 37.5 min |

Ladder: 2.32 s → 7.45 s → 32.78 s → 17.3 min → 37.5 min.

### 11.2 Product directory

```
zfuse\
├─ zfuse.exe            GUI (PyInstaller build)
├─ zfuse_gui.py         GUI source
├─ precomp.exe          preprocessing stage (828 KB)
├─ zfuse-pack.exe       two-stage packer
├─ zfuse-core.c / zfuse-pack.c   source
├─ bench_ab.py / bench_verify.py  reproducible scripts
├─ zfuse-检测报告.html
├─ zfuse-严格审计报告.md
└─ 引擎\
    ├─ zfuse-core.exe   109 KB
    ├─ zfuse-mid.exe    110 KB
    ├─ zfuse-opt.exe    145 KB
    ├─ lcmx.exe         117 KB
    └─ lcmxn_v3.exe     134 KB
```

### 11.3 Software end-to-end verification

Through the GUI's own code path (`App._cw` / `App._dw`), the `zfuse-opt` tier was tested: compression 4.07 s, archive 3,679,616 bytes; **after decompression, 2 files, 0 mismatch ✅**

### 11.4 Known defects / migration cost

**Legacy archives are unreadable**: the header format has changed (BSZ + lc + lp packed into one word); archives with `lc≠3` or the old layout cannot be read by the new build; the deleted `zfuse-lz` archives cannot be decompressed either.

**`zfuse-opt` block size is 8 MB**; although cross-configuration decompression now works, the archive size is independent of the decompressor configuration (the decoder works from the header BSZ).

---

## 12. Reproducible scripts and tools

| File | Purpose |
|---|---|
| `bench_ab.py` | Alternating rounds, take the minimum (remove disk-cache bias) |
| `bench_verify.py` | Full round-trip check (files / directories / bytes + full SHA-256) |
| `gpu_match2.py` | GPU match-lookup throughput test (chain-length / K sweep) |
| `gpu_e2e.py` | GPU end-to-end test driver (segmented timing) |
| `gpu_ratio_cmp.py` | GPU vs. each tier ratio comparison |
| `gpu_cm_test.py` / `_gpusweep.py` | GPU CM throughput test |
| `zfuse_prof.c` | Segmented-timing build (locates BT4 at 81–94%) |
| `zfuse_pre.c` / `zpre.exe` | Parser consuming an external match table (with decompression check) |

---

## 13. Methodology notes

| # | Practice | Reason it arose |
|---|---|---|
| 1 | **Alternate execution + take the minimum over rounds** | Two opposite conclusions once appeared — "Huffman faster" and "Huffman slower"; alternating measurement stabilized the result |
| 2 | **Report throughput on multiple dimensions** | The three samples differ 18x in MB/s, but convert to roughly 8,000 files/s in every case |
| 3 | **Slices measure only relative strength** | Slice 1.09x vs. full 1.40x, a 28% gap |
| 4 | **Built-in sanity assertions in measurement scripts** | A half-finished file read after a process kill once produced an absurd 51x ratio |
| 5 | **Re-calibrate baseline in long sessions** | The same configuration varied between 30.30 s / 50.99 s / 62 s / 90 s / 154 s; discard the batch when baseline drift exceeds 20% |
| 6 | **A product counts only if its output can be restored** | `zpackx` has no decompressor and was rejected |
| 7 | **If three consecutive optimizations under the same bottleneck hypothesis fail, re-measure the stage share** | Only after all thirteen BT4-related attempts failed was segmented timing revisited |
| 8 | **Before replacing a component, confirm whether it also carries a quality role** | The BT4 tree outputs all lengths, which is precisely the source of the ratio; switching to a hash chain that gives only a single match drops the ratio immediately |
| 9 | **Accelerator proposals must estimate data movement alongside** | On the GPU, each block transfers 64 MB back (eight times the input) |
| 10 | **GPU benchmarks must verify the kernel is actually doing work** | Two distortions: nominal chain length ≈ 1 spinning idle; wrong chain start |

---

## 14. Conclusions

**Completed**
- Five-tier product, covering 2.32 seconds to 37.5 minutes
- `zfuse-opt` beats 7-Zip -mx1 on **all three independent datasets** (multi-file +5.7%, Silesia +4.8%, backup set +1.4%)
- All tiers pass the full SHA-256 round-trip check
- Cross-configuration compatibility defect fixed (3×3 matrix 9/9)
- Precomp pipeline integrated (tar.gz saves 11.0%)
- Adaptive parsing (1.95x faster on the backup set, ratio only −0.17%, zero loss on compressible data)

**Not achieved**
- Did not beat zpaq (on Silesia, zpaq 3.5931x vs. this implementation 2.8294x, a 21% gap; but zpaq is 30x slower)
- Did not beat 7-Zip -mx9 (multi-file 4.0793x vs. 3.6687x; this implementation is 4.4x faster)
- Both GPU routes were measured and rejected
- `zfuse-opt` still carries an unresolved 1.95x remaining speed gap (inherent BT4 overhead)

---

*All data in this report was measured locally. Failed items are listed one by one. Estimates and measurements are distinguished. Untested items are labeled.*

---

## 15. 2026-12-10/11: single binary with five levels + A / B / BT4 / D + official benchmark

> This chapter records the code **currently in this repository** (`src/zfuse-core.c`, one binary with five levels, plus `src/zfuse-bwt.c`).
> The engines of chapters 1–14 (`zfuse-mid` / `zfuse-opt` / `lcmx` / `lcmxn_v3`) and Precomp are not in this repository, so their figures are not reproducible.

### 15.1 Level configuration (`apply_level`)

| Level | Block | Window | Matcher | Entropy coding | Parsing | BWT |
|---|---:|---:|---|---|---|---|
| L1 Fastest | 2 MB | 256 KB | Hash chain (depth 32) | Four-way static Huffman | Lazy matching | — |
| L2 Balanced | 2 MB | 256 KB | BT4 binary tree | Range coding | Lazy + rep distances | — |
| L3 High | 4 MB | 4 MB | BT4 | Range coding | Lazy + rep distances | — |
| L4 Extreme | 16 MB | 16 MB | BT4 | Range coding | Lazy + rep distances | ✅ |
| L5 Optimal parsing | 4 MB | 4 MB | BT4 | Range coding | Cost-driven optimal parsing | ✅ |

Switches: `g_use_bt4 = (lv >= 2)`, `g_use_bwt = (lv >= 4)`. The x86 BCJ prefilter is decided per block (only when machine code makes up more than half the block), so any level can trigger it.

### 15.2 A — similarity ordering

Files are bucketed by content class, and within a class a greedy chain over CDC block signatures pulls cross-file duplicates into the same window. Only the file order changes; the archive format is untouched.

### 15.3 B — x86 BCJ prefilter: two bugs, not one

**Bug 1**: the decoder decides whether position i was transformed by reading `d[i+4]`, but `d[i+4]` may already have been rewritten by a transform at i+1..i+3. The encoder sees the original value, so the two sides disagree.

**Bug 2 (more subtle)**: forcing the top byte into a sign extension the way the LZMA SDK does (`0-((v>>24)&1)`) is itself **lossy** — it is reversible only when the transformed top byte happens to be 00 or FF; otherwise the decoder is off by 2^24.

**Fix**: the transform writes only `d[i+1..i+3]` (the low 24 bits) and never touches `d[i+4]`. A mask `mask` is added (bit k = position i-1-k is an untransformed E8/E9); when `mask != 0` the transform is skipped. The decision depends only on `d[i]`, `d[i+4]` and `mask` — **never on a transformed value**.

**Verification**: 3004 cases (including 88 MB of real machine code) round-trip with 0 failures; on real machine code the mask blocks only 0.59%–2.47% of transforms.

**Attempts that failed**:

| Attempt | Result |
|---|---|
| Encoding direction written as `v -= i` | Ratio worse across the board (L4 4.5695 → 4.4921) |
| "Flip check" added on the encoder side | Still 300/300 failures; the root cause was that only the encoder got it, the decoder was not mirrored |
| Mask + write all 4 bytes (decision depends on `v`) | 304/3004 failures |
| Mask + write all 4 bytes (decision does not depend on `v`) | 304/3004 failures; once the top byte becomes an arbitrary value the decoder can no longer recognise the transform point |
| BCJ "condition 3" (require `d[i+1..i+3]` not to be E8/E9) | 304/3004 failures; the decoder reads the transformed bytes, not the originals |

### 15.4 BT4 binary-tree matcher: negative optimisation on the greedy path, and the L1 fallback

BT4 makes "insert" a full tree descent as well, once per position inside a match, which made L1 2.2x slower.

**Decision** `g_use_bt4 = (lv >= 2)`: L1 uses the hash chain, L2 and above use BT4.

| Configuration | Ratio | Time |
|---|---:|---:|
| L1 hash chain | 3.5132x | 1.71 s |
| L1 BT4 | 3.5127x | 3.54 s |
| L2 hash chain (depth 32) | 3.9201x | 2.06 s |
| L2 hash chain (depth 64) | 3.9374x | 2.45 s |
| L2 BT4 | 3.9585x | 4.17 s |

L1 gets the same ratio 2.2x faster, so it falls back to the hash chain. On L2 the hash chain trades 1% ratio for 2x speed, so BT4 is kept because ratio is prioritised.

Supporting change: `chain_search` / `chain_insert` were reimplemented (the `Matcher.prev` array is allocated only when `!g_use_bt4`, `son` only when `g_use_bt4`).

### 15.5 D — BWT block mode: the threshold experiment proved useless

New files `src/zfuse-bwt.c` / `src/zfuse-bwt.h`: SA-IS suffix sorting + its own LZMA-style range coder + order-1 context + MTF. Independently verified: 285 cases round-trip with 0 failures.

**Integration**: after LZ77 produces a result, the worker writes it into a separate buffer `bwtbuf` and tries BWT; if BWT wins it replaces the LZ77 output (if it loses, LZ77 is not re-encoded). Bit 30 of the frame header `rl` is the BWT flag, and the decoder follows it to `zfuse_bwt_decode`.

**Threshold experiment (important)**: the original threshold "only try BWT when the LZ77 ratio is below 2" triggered on just 3 blocks. Disabling the threshold showed there is **no clean boundary** — a block at 12.3x lost, a block at 13.3x won, and a block at 4.1x won three times in a row. Every block is now tried.

**Decision** `g_use_bwt = (lv >= 4)`: L3+BWT (4.3688x @ 18.6 s) was beaten by L4 (4.7013x @ 14.8 s) on both axes.

Hits on the Python 3.14 dataset: L4 tried 32 blocks, won 13, saved 3,336,166 bytes; L5 tried 125 blocks, won 28, saved 1,095,440 bytes.

**Cost**: L4 decompression went from 9.4 s to 19.2 s (BWT decoding is twice as slow).

### 15.6 Five levels before and after, on the Python 3.14 install directory

14,799 files / 1,690 directories / 520,981,265 bytes, 24 threads, warm cache.

| Level | Baseline | Final (A+B+BT4+D) |
|---|---:|---:|
| L1 | 3.4122x @ 1.18 s | 3.5132x @ 1.71 s |
| L2 | 3.7975x @ 1.72 s | 3.9585x @ 4.21 s |
| L3 | 4.0141x @ 5.44 s | 4.2424x @ 8.37 s |
| L4 | 4.2772x @ 8.79 s | 4.8472x @ 27.85 s (+13.3%) |
| L5 | 4.3191x @ 27.2 s | 4.6031x @ 21.37 s |

L4 step by step: baseline 4.2772x @ 8.79 s → +A 4.4790x @ 8.67 s (+4.7%, time −0.12 s) → +BT4 4.5695x @ 14.82 s (+2.0%, +71%) → +B 4.7013x @ 14.64 s (+2.9%, −0.2 s) → +D 4.8472x @ 27.85 s (+3.1%, +90%).

### 15.7 Official benchmark on the full Silesia corpus

Corpus: 12 files / 211,938,580 bytes, sizes and MD5 values matching the officially published ones one by one (the official site served only about 3.7 KB/s, so it was fetched from the Gitee mirror `leiqing10/SilesiaCorpus`).

Whole-directory archive, 24 threads, minimum of 2 rounds (output bytes were identical across rounds):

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

On the per-file measurement L5 is 48,588,356 bytes (4.3619x @ 25.32 s), ahead of 7-Zip -mx9 at 48,759,225 bytes (4.3466x @ 43.52 s).

**Conclusion**: L5 beats 7-Zip -mx5 (+1.29%) while running 2.29x faster; it is 0.57% behind -mx9 but 5.03x faster. On Silesia L5 overtakes L4, the opposite of the Python 3.14 result — whether optimal parsing or a larger window pays off depends on the data.

Full data, the per-file measurement and the zstd comparison are in the [Silesia official benchmark report](zfuse-Silesia基准报告.md).

### 15.8 Verification

| Item | Result |
|---|---|
| Python 3.14 dataset, five levels, full round-trip + SHA-256 | 14,799/14,799 files, 1,690/1,690 directories, 520,981,265 bytes, **0 mismatches** |
| Silesia, five levels, full round-trip + SHA-256 | 12/12 files, 211,938,580 bytes, **0 mismatches** |
| BCJ brute-force test | 3004 cases (including 88 MB of real machine code), 0 failures |
| BWT round-trip test | 285 cases, 0 failures |
| `regress.py` | All PASS |

### 15.9 Known gaps and unverified directions

| Direction | Status |
|---|---|
| L4 uses greedy + lazy rather than optimal parsing; optimal parsing exists only at L5, whose window is just 4 MB | **Not measured** |
| Blocks are compressed independently, so cross-block duplicates are out of reach (on Python 3.14, 4.76% of bytes are exact duplicates further than 16 MB away) | **Not measured** |
| 7-Zip uses BCJ2 rather than BCJ | **Not measured** |
| The model is reset for every block | **Not measured** |
| Speeding up BWT decoding | **Not done**; it is currently the decompression bottleneck (L4 14.71 s vs 7-Zip 0.95 s) |

### 15.10 Documentation and release

- `README.md` / `README.en.md` rewritten to match what is actually in the repository; the old five-engine and Precomp content is kept but labelled "release package, sources not in this repository, figures not reproducible".
- Added `docs/zfuse-Silesia基准报告.md` and `bench_silesia.py`.
- A "how to read this" banner was added to the top of the four historical documents.
- `src/zfuse-core.c`: corrected the wrong L4 description in the command-line help (8 MB window → 16 MB window + BWT); strings and comments only.
- Commits `f4e7052` and `b5d1cdb`, pushed to `origin/main`.
- Release `v1.2.0`: `zfuse-core.exe` + `zfuse-pack.exe`, rebuilt from the current repository sources, round-trip verified with 0 mismatches.
