# DESIGN

## Overview

APEX v0.1 is a lossless compressor built from three native pieces:

1. A custom hash map for context lookup.
2. An order-8 PPM model with exclusion backoff.
3. An rANS entropy coder.

The compression pipeline is:

1. Read the next byte.
2. Predict a 256-symbol probability distribution from the last `0..8` bytes.
3. Quantize that distribution to integer frequencies.
4. Encode the byte with rANS.
5. Update all contexts from order `0` through the available history depth.

Decompression runs the exact reverse process with the same model updates, so the stream is self-synchronizing as long as encoder and decoder use identical probability construction.

## PPM-8 With Exclusion Backoff

The model searches contexts from order `8` down to order `0`.

- If a context exists, it contributes probability only for symbols seen in that context.
- Symbols already explained by higher orders are excluded from lower orders.
- Any remaining mass escapes downward.
- Residual unseen mass is distributed uniformly at the base.

This matters because it keeps high-order contexts sharp instead of diluting them with blended lower-order estimates.

That sharpness is the main reason APEX wins on ratio in this repo.

## Why Ratio Wins

The model is strong on structured English text because long contexts often recur with only a few plausible next bytes.

That gives APEX two advantages:

- The probability of the correct byte gets concentrated more aggressively than in dictionary-based codecs.
- rANS can turn that sharper distribution into fewer bits with little coding overhead.

ZIP, ZSTD, and LZMA are excellent general-purpose tools, but they are not directly optimizing the same per-symbol probability model that PPM is.

## Why Speed Loses

The current speed gap is not because the implementation is “buggy.” It is mainly a systems design problem.

### 1. Memory layout is expensive

Each context stores a dense 256-byte frequency table. That is simple and correct, but it is large. With hundreds of thousands of contexts, the working set becomes much bigger than the CPU caches.

### 2. Cache misses dominate

Compression walks a sequence of contexts that are scattered across a large pool. That means many random memory touches per byte. Mature codecs avoid this much more aggressively.

### 3. The model is adaptive and sequential

Every byte depends on the model state created by earlier bytes. That makes the hot path hard to vectorize and hard to parallelize without changing the algorithm.

### 4. Quantization still costs real work

The current implementation rebuilds integer coding frequencies for every symbol. That preserves determinism, but it adds extra per-byte overhead.

## Why This Still Matters

The important result here is not that APEX is fast. It is that:

- the algorithm is coherent,
- the native pipeline is working,
- and the compression ratio result is reproducible.

That makes v0.1 a strong baseline for further work. The remaining problem is engineering depth, not whether the core idea is valid.

