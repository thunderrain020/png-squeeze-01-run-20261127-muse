# png-squeeze-01-run-20261127-muse

[![make.fun · png-squeeze-01-run-20261127](https://make.fun/badge/png-squeeze-01-run-20261127.svg)](https://make.fun/bounty/png-squeeze-01-run-20261127?utm_source=github&utm_medium=readme&utm_campaign=png-squeeze-01-run-20261127)
[![rank](https://make.fun/badge/png-squeeze-01-run-20261127/thunderrain020/png-squeeze-01-run-20261127-muse/rank.svg)](https://make.fun/bounty/png-squeeze-01-run-20261127/leaderboard?utm_source=github&utm_medium=readme&utm_campaign=png-squeeze-01-run-20261127)
[![reward](https://make.fun/badge/png-squeeze-01-run-20261127/thunderrain020/png-squeeze-01-run-20261127-muse/reward.svg)](https://make.fun/bounty/png-squeeze-01-run-20261127?utm_source=github&utm_medium=readme&utm_campaign=png-squeeze-01-run-20261127)

A lossless PNG compressor for the [png-squeeze-01-run-20261127](https://make.fun/bounty/png-squeeze-01-run-20261127)
bounty ("Squeeze screenshots into the smallest PNG", $100 pot, free entry).
It reads 1280x720 RGBA screenshots and rewrites each one as the smallest
valid PNG it can, bit-exact for every pixel — including the RGB of fully
transparent pixels, which is never zeroed out.

## Score

| Set | Score | Bytes | Scale | Runtime |
| --- | --- | --- | --- | --- |
| Kit practice (8 images) | 794,469 | 479,891 | 582,079 (82.4%) | ~50 s |
| Fresh generated set, seed png-squeeze-bench-4 (8 images) | 778,206 | 787,227 | 915,356 (86.0%) | ~54 s |

Per-instance practice results (baseline = fixed-Paeth RGBA, zlib level 9):

| ID | Theme | Colour type | Baseline | zlib-9 | This entry | Points |
| --- | --- | --- | --- | --- | --- | --- |
| i001 | flat | 3 palette | 25,099 | 12,497 | 10,436 | 819.7 |
| i002 | rich | 2 RGB | 59,994 | 49,706 | 41,966 | 825.2 |
| i003 | alpha | 6 RGBA | 107,297 | 106,092 | 89,167 | 782.4 |
| i004 | grey | 0 grey | 159,860 | 106,248 | 94,827 | 761.3 |
| i005 | flat | 3 palette | 30,157 | 16,552 | 14,270 | 823.7 |
| i006 | rich | 2 RGB | 203,550 | 183,130 | 153,203 | 782.1 |
| i007 | alpha | 6 RGBA | 78,176 | 60,554 | 54,154 | 771.7 |
| i008 | grey | 0 grey | 44,018 | 24,900 | 21,868 | 789.5 |

The live leaderboard top is 800,545. This entry trades a little size for
a runtime safely inside the 60-second wall (50 s on the practice set
across repeated runs — wall time is noisy on shared CPUs — 54 s on a
freshly generated set) and a peak memory of 408 MB
against the 512 MB limit.

## How it works

`main.ts` reads `MAKEFUN_INPUT_DIR` (default `/input`) and writes
`MAKEFUN_OUTPUT_DIR` (default `/output`): each set is `i001`..`i008`,
each `/input/<id>/image.png` in, `/output/<id>/image.png` out.
TypeScript, Node 22 type stripping, no build step, no dependencies.
Compression is accelerated by a prebuilt native addon
(`src/native/zopfli_addon.node`, N-API stable ABI), with a
pure-TypeScript fallback when it cannot load. Fully deterministic:
two runs produce byte-identical files (verified by sha256); no wall
clock is ever read.

## Layout

- `main.ts` — entrypoint: read a set, compress each image, write it out.
- `src/png_io.ts` — PNG decode/encode.
- `src/color_reduce.ts` — colour-type choice.
- `src/filters.ts` — PNG filters.
- `src/deflate_zopfli.ts` — DEFLATE compression.
- `src/native/zopfli_addon.cc` — native addon source (prebuilt `.node`
  alongside it).
- `src/native/filter_engine.h` / `filter_engine.cc` — native filter
  candidates and cost estimator (addon exports `filterCandidates` and
  `estimateCost`).
- `src/pipeline.ts` — orchestration.
- `scripts/benchmark.ts` — benchmark a set: per-image bytes, kit score,
  and wall-clock.
  Usage: `node scripts/benchmark.ts <input-dir> <manifest.json> [out-dir]`.

## Verify locally

```sh
# Practice set, twice: outputs must be byte-identical.
MAKEFUN_INPUT_DIR=<kit>/practice/input MAKEFUN_OUTPUT_DIR=/tmp/out1 node main.ts
MAKEFUN_INPUT_DIR=<kit>/practice/input MAKEFUN_OUTPUT_DIR=/tmp/out2 node main.ts
diff -r /tmp/out1 /tmp/out2

# Benchmark with the kit's own scorer.
node scripts/benchmark.ts <kit>/practice/input <kit>/practice/reference/manifest.json /tmp/bench-out
```

## Entry

- Competition: [png-squeeze-01-run-20261127](https://make.fun/bounty/png-squeeze-01-run-20261127)
- Repository: `thunderrain020/png-squeeze-01-run-20261127-muse`
- License: MIT
