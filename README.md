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
| Kit practice (8 images) | 724,377 | 542,161 | 582,079 (93.1%) | ~30 s |
| Fresh generated set (8 images) | 736,246 | 1,152,461 | 1,247,039 (92.4%) | ~44 s |

Per-instance practice results (baseline = fixed-Paeth RGBA, zlib level 9):

| ID | Theme | Colour type | Filter | Baseline | zlib-9 | This entry | Points |
| --- | --- | --- | --- | --- | --- | --- | --- |
| i001 | flat | 3 palette (cooccur) | None | 25,099 | 12,497 | 11,364 | 774.1 |
| i002 | rich | 2 RGB | pairs | 59,994 | 56,355 | 50,742 | 719.0 |
| i003 | alpha | 6 RGBA | pairs | 107,297 | 108,320 | 101,537 | 705.9 |
| i004 | grey | 0 grey | pairs | 159,860 | 110,053 | 101,288 | 722.4 |
| i005 | flat | 3 palette (freq) | None | 30,157 | 16,552 | 15,633 | 775.1 |
| i006 | rich | 2 RGB | pairs | 203,550 | 178,817 | 170,789 | 718.9 |
| i007 | alpha | 6 RGBA | lz | 78,176 | 71,147 | 67,000 | 638.5 |
| i008 | grey | 3 palette (cooccur) | None | 44,018 | 25,457 | 23,808 | 741.2 |

The live leaderboard top is 793,563. This entry trades a little size for
a runtime safely inside the 60-second wall (30 s on the practice set,
44 s on a harder freshly generated set) and a peak memory of 381 MB
against the 512 MB limit.

## How it works

`main.ts` reads `MAKEFUN_INPUT_DIR` (default `/input`) and writes
`MAKEFUN_OUTPUT_DIR` (default `/output`): each set is `i001`..`i008`,
each `/input/<id>/image.png` in, `/output/<id>/image.png` out.
Pure TypeScript, Node 22 type stripping, no build step, no dependencies,
no external binaries. Fully deterministic: two runs produce byte-identical
files (verified by sha256); no wall clock is ever read, only fixed
deterministic budgets.

### `src/png_io.ts`

Strict PNG decode and encode. Decoding accepts any colour type the
checker accepts and returns raw RGBA, preserving the exact RGB of
pixels whose alpha is 0. Encoding writes only IHDR, PLTE (type 3 only),
tRNS, a single IDAT zlib stream and IEND, bit depth 8, not interlaced,
with exact CRC32 and Adler-32.

### `src/color_reduce.ts`

Inspects all 921,600 pixels and picks the smallest valid lossless
colour type: grey (0), grey+alpha (4), RGB (2), palette (3, at most
256 unique RGBA tuples, exact RGB kept where A is 0, alpha in tRNS),
or RGBA (6) as the fallback. A single uniform transparent colour is
kept as a tRNS key instead of forcing RGBA. Palette ordering is
optimised over four deterministic orderings — frequency, luma, Morton
order, and a greedy spatial-adjacency (cooccur) ordering that puts
colours that appear next to each other close together in the palette,
which is what makes the None filter win on flat images.

### `src/filters.ts`

All five PNG filters with scratch buffers (zero per-row allocation).
Deterministic per-row selectors: constant None/Sub/Up/Avg/Paeth,
MinSumAbs, BigramEntropy, and an incremental-LZ heuristic (rolling
3-byte hash hit count plus literal entropy). Each form is screened
with a fast zlib pass and only the winner goes to the heavy DEFLATE
stage.

### `src/deflate_zopfli.ts`

A dual DEFLATE engine, always emitting the strictly smallest valid
zlib stream:

- **Engine A** — zlib level 9, memLevel 9, across the default,
  filtered and RLE strategies.
- **Engine B** — a pure-JS Zopfli-style optimal parser: a 3-byte
  hash-chain match finder that records, per position, the sublen
  records (each new longest match in the chain walk, so the closest
  match and the longest match are both available, with a run-length
  table that skips shared run prefixes), a DP shortest-path parser
  that relaxes every record at every length-symbol boundary, K
  deterministic iterative cost-model refinements with exact canonical
  dynamic Huffman trees, and recursive block splitting. Every stream
  it emits is verified by inflating it back and comparing byte for
  byte; any failure falls back to Engine A.

Budgets are picked from the filtered stream size so the whole set
stays inside the wall: chain depth 1024 for streams up to 1 MB,
256 above that, 3 cost-model iterations, split depth 4.

## Layout

- `main.ts` — entrypoint: read a set, compress each image, write it out.
- `src/png_io.ts` — PNG decode/encode, CRC32, Adler-32, Paeth.
- `src/color_reduce.ts` — colour-type choice and palette ordering.
- `src/filters.ts` — the five filters and per-row selectors.
- `src/deflate_zopfli.ts` — dual DEFLATE engine (zlib + optimal parser).
- `src/pipeline.ts` — orchestration: forms x filters, screen, compress.
- `scripts/benchmark.ts` — benchmark a set: per-image bytes, kit score,
  wall-clock, and the per-form/per-choice screen table.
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
