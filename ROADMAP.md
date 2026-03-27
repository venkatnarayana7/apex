# ROADMAP

## Immediate Goal

Keep the ratio win while closing the speed gap honestly.

## Near-Term Work

### 1. Replace dense 256-byte context tables

Most contexts only see a small subset of bytes. The biggest single architecture win is to replace dense per-context tables with sparse symbol storage.

Expected effect:

- much smaller memory footprint
- better cache locality
- less wasted scanning per prediction

### 2. Separate hot and cold context data

Right now counts, keys, and metadata live together in a way that is easy to code but not ideal for locality.

Expected effect:

- tighter hot structures
- fewer cache lines touched per symbol
- better branch behavior

### 3. Avoid full frequency rebuilds on every symbol

The rANS quantization path currently recomputes integer tables for each byte.

Expected effect:

- lower arithmetic overhead
- fewer scans of 256 entries
- better encode and decode speed

### 4. Profile after each structural change

Do not optimize blindly. After each architecture change:

- measure ratio
- measure compression speed
- measure decompression speed
- check cache and branch behavior where possible

## Medium-Term Work

### 5. Introduce a custom arena and tighter pools

The model should use compact native pools designed around the final context format, not the current prototype layout.

### 6. Reduce context duplication

Many neighboring contexts share structure. There is likely room for better suffix reuse or parent-linked layouts.

### 7. Add corpus diversity

The current headline result is on real English text. The next step is to test:

- source code
- JSON
- logs
- binaries
- mixed corpora

That will show whether the current advantage is broad or domain-specific.

## What Not To Pretend

There is no honest path where APEX jumps from `0.0179 MB/s` to ZIP-class speed through small tweaks.

Closing that gap means months of serious systems work:

- memory design
- locality work
- lower-level profiling
- repeated algorithm/implementation tradeoffs

That is normal. The important thing is that the current version gives a real baseline worth improving.
