# APEX v0.1

APEX is a research-grade lossless compressor built around an order-8 PPM model with exclusion backoff and a native rANS entropy coder.

This repository is not a production compressor yet. It is a compact research artifact that proves three things on real English text:

- The PPM-8 + exclusion model is working correctly.
- The full native C compression pipeline round-trips byte-for-byte.
- On `Pride and Prejudice`, APEX currently compresses smaller than ZIP, ZSTD, and LZMA in this benchmark configuration.

## What APEX Is

APEX models the probability of each next byte using the last `0..8` bytes of history.

- Longest matching context first.
- Clean escape/backoff when a symbol is unseen.
- Exclusion of symbols already assigned probability mass at higher orders.
- rANS turns those probabilities into a compact bitstream.

The result is a compressor that is strong on ratio because its probability model is sharp.

## Why This Repo Exists

Most compression work optimizes for speed first. APEX is starting from the opposite direction: prove that the model can win on compression ratio, then document honestly why speed is still far behind mature tools.

That makes this repository a useful baseline:

- It is small enough to read.
- It is native end-to-end in C on the hot path.
- It is reproducible on a single machine.

## Repository Layout

- [src/apex_core.c](C:/Users/Intel/Downloads/Compressor/apex_v2/src/apex_core.c) contains the native hash map, PPM model, and rANS coder.
- [src/setup.py](C:/Users/Intel/Downloads/Compressor/apex_v2/src/setup.py) builds the extension.
- [benchmarks/bench.py](C:/Users/Intel/Downloads/Compressor/apex_v2/benchmarks/bench.py) builds and benchmarks everything with one command.
- [DESIGN.md](C:/Users/Intel/Downloads/Compressor/apex_v2/DESIGN.md) explains the algorithmic design.
- [ROADMAP.md](C:/Users/Intel/Downloads/Compressor/apex_v2/ROADMAP.md) lists the next engineering steps.

## One-Command Benchmark

From the repository root:

```bash
python benchmarks/bench.py
```

What this does:

- builds `apex_core`
- uses `data/samples/pride_and_prejudice.txt`
- benchmarks APEX, ZIP, ZSTD levels `1/10/19`, and LZMA
- verifies that APEX decompresses to the exact original bytes

If `zstandard` is missing, the benchmark script installs it automatically.

Build requirement:

- Windows: Visual Studio 2022 Build Tools or Community edition with the C++ toolchain
- Linux/macOS: a working C compiler toolchain

## Benchmark Results

Benchmark corpus:

- [data/samples/pride_and_prejudice.txt](C:/Users/Intel/Downloads/Compressor/apex_v2/data/samples/pride_and_prejudice.txt)
- Project Gutenberg, `738,046 bytes`

Results on this machine:

| Compressor | Compressed Size | Ratio | Compress Speed (MB/s) |
|---|---:|---:|---:|
| APEX | 192,085 | 0.2603 | 0.0394 |
| ZIP | 265,949 | 0.3603 | 19.3932 |
| ZSTD 1 | 294,199 | 0.3986 | 215.5760 |
| ZSTD 10 | 234,288 | 0.3174 | 35.8745 |
| ZSTD 19 | 218,703 | 0.2963 | 4.5661 |
| LZMA | 216,036 | 0.2927 | 3.9548 |

APEX decompression speed on this run: `0.0394 MB/s`

## Honest Limitations

APEX wins on ratio here, but it is nowhere near production speed.

- The current context pool is large and cache-unfriendly.
- Every symbol still touches a lot of model state.
- The data structures favor correctness and clarity over locality.
- This is closer to a research prototype than a shipping compressor.

In plain terms: the compression result is real, but the current implementation is not yet a practical replacement for ZIP or ZSTD.

## Current Status

- Ratio result: real
- Round trip: verified
- Full native C path: working
- Performance gap: still dominated by memory architecture and locality

For a technical explanation of that gap, read [DESIGN.md](C:/Users/Intel/Downloads/Compressor/apex_v2/DESIGN.md). For the next engineering steps, read [ROADMAP.md](C:/Users/Intel/Downloads/Compressor/apex_v2/ROADMAP.md).
