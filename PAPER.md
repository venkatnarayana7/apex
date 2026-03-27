# APEX: A Ratio-First Native PPM-8 + rANS Compressor for Text and Structured Data

Author: Venkata  
Artifact baseline: commit `b7fa127` (`APEX v0.2 - 56x speed improvement, 0.678 MB/s, ratio 0.2603 intact`)

## 1. Abstract

APEX is a native lossless compressor built around an order-8 Prediction by Partial Matching (PPM) model with exclusion backoff and an rANS entropy coder. The goal of the project was not to beat mature compressors on throughput first, but to test whether a laptop-scale implementation could achieve competitive or superior compression ratio on real text-like data while remaining fully reproducible and byte-exact. On a `738,046` byte Project Gutenberg copy of *Pride and Prejudice*, APEX compressed to `192,195` bytes (ratio `0.2604`), outperforming ZIP (`0.3603`), ZSTD level 19 (`0.2963`), and LZMA (`0.2927`) in this benchmark configuration. On Python source code and a structured JSON metadata file, APEX also beat ZIP and mid-level ZSTD configurations on ratio, but it did not beat the best tested ZSTD or LZMA results on those files. On binary data, APEX was not competitive. The main limitation is speed: on the primary text benchmark, APEX compressed at `0.6781 MB/s`, far below ZIP at `19.3932 MB/s`. The result is therefore not a universal compressor, but an honest and reproducible demonstration that a native PPM-8 + exclusion + rANS design can win on ratio for text and structured data while retaining clear architectural limits.

## 2. Introduction

Modern general-purpose compressors such as ZIP, ZSTD, and LZMA are engineered for practical throughput, portability, and robust performance across mixed data types. At the same time, the history of statistical compression has shown that ratio-first designs, including PPM-family and PAQ-family compressors, can model text with remarkable sharpness at the cost of speed. The engineering gap is well known: compressors that approach very strong entropy modeling often become too slow or too memory-intensive for ordinary use.

APEX was built to explore that gap directly. The project asked a narrow question: can a fully native C implementation of a high-order context model, built from scratch and measured honestly, beat mainstream compressors on ratio for text-like data on a single machine? The answer is yes, but only within a specific domain. APEX wins on ratio for the primary natural-language benchmark and remains competitive on source code and JSON. It does not generalize to binary data, and it does not close the throughput gap to ZIP or ZSTD.

That makes APEX useful as a research artifact rather than a finished product. Its value is in a clear set of measured findings: where strict exclusion PPM helps, where it costs too much, and which attempted shortcuts failed.

## 3. Architecture

APEX v0.2 is composed of three native parts:

1. A custom open-addressed hash map for context lookup.
2. An order-8 PPM model with exclusion backoff.
3. An rANS entropy coder.

The compressor predicts the next byte from contexts of order `8` down to `0`. For each symbol, APEX:

1. Extracts the active contexts from the previous `0..8` bytes.
2. Assigns probability mass from the longest matching context downward.
3. Excludes symbols already accounted for at higher orders.
4. Quantizes the resulting distribution to integer frequencies.
5. Encodes the byte with rANS.
6. Updates all contexts with the observed byte.

This design was chosen for specific reasons.

- PPM-8 was chosen because long byte contexts are effective on natural language, source code, and structured text.
- Exclusion backoff was chosen because it sharpens high-order predictions instead of blending strong matches with weaker lower-order counts.
- rANS was chosen because it provides an efficient integer entropy coder with exact decoder symmetry once frequencies are fixed.

The core technical claim of APEX is not that any one of these ideas is new, but that the combination can be implemented natively, measured end-to-end, and shown to win on ratio in a reproducible way on text-like data.

## 4. Methodology

### 4.1 Environment

All measurements reported here were taken on one Windows 64-bit machine using:

- Python `3.13.5`
- `zstandard` Python package `0.25.0`
- Visual Studio 2022 MSVC toolchain for building the native extension

ZIP and LZMA results were obtained through the Python 3.13 standard library (`zipfile` with DEFLATE level 9, and `lzma` preset 6). ZSTD results were obtained through `zstandard` at levels `1`, `10`, and `19`.

### 4.2 APEX Measurement Procedure

APEX was measured as a native C extension built from [src/apex_core.c](C:/Users/Intel/Downloads/Compressor/apex_v2/src/apex_core.c) using [src/setup.py](C:/Users/Intel/Downloads/Compressor/apex_v2/src/setup.py). Compression speed was measured as wall-clock input throughput in MB/s. For APEX, decompression was also verified byte-for-byte against the original input on every benchmark run.

### 4.3 Benchmark Files

Four files were used across the reported experiments:

- Natural language text: `pride_and_prejudice.txt`, Project Gutenberg copy, `738,046` bytes
- Python source code: `asyncio/base_events.py` from the local Python 3.13 standard library, `82,312` bytes
- JSON: generated metadata dump of installed Python packages, `851,324` bytes
- Binary: `python313.dll` from the local Python 3.13 installation, `6,110,416` bytes

The first file is stored in the main repository at [data/samples/pride_and_prejudice.txt](C:/Users/Intel/Downloads/Compressor/apex_v2/data/samples/pride_and_prejudice.txt). The latter three were generated or copied locally in a clean `v0.2` benchmark worktree and measured with the same competitor settings.

### 4.4 Measurement Scope

The benchmark is intentionally narrow:

- one machine
- one primary natural-language file in the repository
- one representative file each for source code, JSON, and binary

This is enough to establish a real result, but not enough to claim universal superiority.

## 5. Results

### 5.1 Natural Language Text

File: `pride_and_prejudice.txt`, `738,046` bytes

| Compressor | Compressed Size | Ratio | Compress Speed (MB/s) |
|---|---:|---:|---:|
| APEX | 192,195 | 0.2604 | 0.6781 |
| ZIP | 265,949 | 0.3603 | 19.3932 |
| ZSTD 1 | 294,199 | 0.3986 | 215.5760 |
| ZSTD 10 | 234,288 | 0.3174 | 35.8745 |
| ZSTD 19 | 218,703 | 0.2963 | 4.5661 |
| LZMA | 216,036 | 0.2927 | 3.9548 |

APEX decompression speed on this run was `0.4810 MB/s`.

### 5.2 Python Source Code

File: `python_source_sample.py`, `82,312` bytes

| Compressor | Compressed Size | Ratio | Compress Speed (MB/s) |
|---|---:|---:|---:|
| APEX | 17,448 | 0.2120 | 0.4671 |
| ZIP | 18,720 | 0.2274 | 39.3705 |
| ZSTD 1 | 21,197 | 0.2575 | 46.8640 |
| ZSTD 10 | 17,814 | 0.2164 | 41.0554 |
| ZSTD 19 | 16,779 | 0.2038 | 2.9783 |
| LZMA | 16,672 | 0.2025 | 4.2958 |

### 5.3 JSON

File: `python_packages_metadata.json`, `851,324` bytes

| Compressor | Compressed Size | Ratio | Compress Speed (MB/s) |
|---|---:|---:|---:|
| APEX | 92,141 | 0.1082 | 1.1528 |
| ZIP | 110,968 | 0.1303 | 77.2358 |
| ZSTD 1 | 120,223 | 0.1412 | 601.3874 |
| ZSTD 10 | 100,431 | 0.1180 | 71.3587 |
| ZSTD 19 | 90,501 | 0.1063 | 4.0655 |
| LZMA | 88,764 | 0.1043 | 5.5691 |

### 5.4 Binary

File: `python313.dll`, `6,110,416` bytes

| Compressor | Compressed Size | Ratio | Compress Speed (MB/s) |
|---|---:|---:|---:|
| APEX | 4,294,784 | 0.7029 | 1.4355 |
| ZIP | 2,504,167 | 0.4098 | 27.7071 |
| ZSTD 1 | 2,825,455 | 0.4624 | 425.3979 |
| ZSTD 10 | 2,305,471 | 0.3773 | 46.3722 |
| ZSTD 19 | 2,109,822 | 0.3453 | 5.2910 |
| LZMA | 1,952,892 | 0.3196 | 4.5694 |

### 5.5 Summary of What Won

- On the primary natural-language benchmark, APEX achieved the best ratio of all tested compressors.
- On Python source and JSON, APEX beat ZIP and ZSTD levels `1` and `10`, but lost to ZSTD `19` and LZMA.
- On binary data, APEX was not competitive.

## 6. Negative Results

Negative results were essential to understanding the real bottleneck in APEX.

### 6.1 PPMD-Style Escape Experiment

A separate branch replaced strict exclusion backoff with a cheaper PPMD-style escape rule while keeping rANS unchanged. On the same `738,046` byte `pride_and_prejudice.txt` benchmark used for the main text result, that experiment produced:

- compressed size: `208,925` bytes
- ratio: `0.2831`
- compression speed: `0.2769 MB/s`
- decompression speed: `0.2214 MB/s`

This was worse than the strict-exclusion `v0.2` result on both ratio and speed. The experiment showed that strict exclusion was not incidental overhead; it was doing useful modeling work that the cheaper escape approximation failed to replace.

### 6.2 MTF and SEE Experiment

A later optimization pass tested two classic PPMd ideas:

- move-to-front (MTF) promotion for sparse symbol arrays
- secondary escape estimation (SEE)

Those measurements were taken on a later Gutenberg copy of *Pride and Prejudice* of `752,583` bytes in a separate worktree, because the experiment happened after the `v0.2` baseline was already published.

Measured results on that later copy were:

- baseline `v0.2` core in the experiment worktree: ratio `0.2558`, speed `0.6748 MB/s`
- after MTF: ratio `0.2558`, speed `0.5373 MB/s`
- after MTF + SEE: ratio `0.2547`, speed `0.5128 MB/s`

Both optimizations slowed the current APEX core. This negative result mattered because it showed that APEX is not slow for the same reasons classic pointer-heavy PPMd implementations were slow. APEX already uses direct symbol indexing and cumulative prefix tables, so there was little linear-search cost left for MTF to save. SEE also failed to outperform the existing integer escape path.

## 7. Discussion

APEX wins when the data has strong local predictability in byte space. Natural language, source code, and structured JSON all contain recurring context patterns where the next byte is constrained by a relatively small set of possibilities. In those cases, high-order PPM with exclusion can assign more concentrated probability mass to the correct symbol than general-purpose dictionary codecs.

This is exactly what the natural-language benchmark showed. The strongest single result in the study was on the Project Gutenberg text benchmark, where APEX beat every tested mainstream competitor on ratio.

However, the broader results are also clear. APEX is not a universal winner. On code and JSON it remained competitive but did not beat the strongest tested ZSTD or LZMA settings. On binary data it failed badly because byte-level high-order context modeling is the wrong inductive bias for that domain. Binary files often benefit more from repetition-oriented models than from expensive context exclusion over raw bytes.

The speed result is equally clear. The remaining throughput gap is not explained by a missing compiler flag or a trivial micro-optimization. The dominant cost is the multi-level context traversal required for exact exclusion backoff, combined with the locality cost of the context store. That is why multiple plausible optimizations either helped only modestly or failed outright.

## 8. Limitations

This work has important limitations.

- The benchmark set is small. There is one primary file per content class, not a large corpus study.
- All measurements were taken on a single machine.
- Competitor implementations were invoked through Python bindings or the Python standard library rather than dedicated command-line binaries.
- APEX is not competitive on binary data in its current form.
- APEX remains far slower than ZIP and ZSTD on compression throughput.

These limitations matter because they narrow the claim. APEX should not be described as a universal best compressor. The correct claim is that it is a strong ratio-first native compressor for text and structured data, with well-documented limits.

## 9. Conclusion

APEX v0.2 proved that a fully native PPM-8 + exclusion + rANS compressor can beat mainstream general-purpose compressors on compression ratio for at least one real natural-language benchmark, and can remain competitive on source code and JSON. It also proved what it is not: it is not a fast compressor, and it is not a strong binary compressor. The most credible part of the result is therefore its honesty. The wins are real, the losses are real, and the negative experiments narrowed the path forward instead of being hidden.

## 10. References

1. C. E. Shannon. "A Mathematical Theory of Communication." *Bell System Technical Journal*, 1948.
2. D. Shkarin. "PPM: One Step to Practicality." Data Compression Conference, 2002.
3. J. Duda. "Asymmetric Numeral Systems." arXiv:1311.2540, 2014.
4. A. Moffat. "Implementing the PPM Data Compression Scheme." *IEEE Transactions on Communications*, 1990.
