// filter_engine.h — C++ filter-candidate generators + fast DEFLATE cost
// estimator for the png-squeeze V4 entry. Deterministic: fixed budgets
// only, no clock, no threads, no I/O. Pure functions over byte buffers.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct FilterCandidate {
  std::string name;                 // e.g. "viterbi", "ms-fwd-8", "ms-bwd-16"
  std::vector<uint8_t> stream;      // filtered rows: height * (1 + rowBytes)
  double estimateBits = 0;          // greedy LZ77 + fixed-Huffman estimate
};

struct ScreenCandidate {
  std::string name;                 // e.g. "const-2", "brute6", "banded32-bwd", "ehybent-fwd"
  std::vector<uint8_t> stream;      // filtered rows: height * (1 + rowBytes)
  size_t zlib6Bytes = 0;            // full-stream zlib level-6 size (the ranking key)
};

// V7: the full filter screen for one image's raw samples, built from ONE
// FilterTable and sized with ONE reused ZlibSizer at level 6 (the
// validated decider — zlib-6 ranks the same as zlib-9 on every measured
// image, and EstimateCost is 1/8, so it is NOT used here). Candidates:
// constants 0..4; per-row minsum / entropy / pairs; brute6 (per-row
// zlib-6 with the 32 KiB already written as dictionary); banded64/32/16/8
// forward + backward (Dual-Start, one filter per band by zlib-6 with
// dictionary); multi-scale fwd/bwd H {1,4,8,16,32}; EhybEnt Viterbi
// fwd/bwd (global marginal literal costs + Smart Exact-Up). The caller
// ranks by zlib6Bytes and runs full native DEFLATE on the Top-2/3
// distinct streams. switchPenaltyBits: Viterbi switch cost in bits.
// `trimmed` (V7 pipeline): skip the candidates that never win the screen
// on either set (constants 1..4, minsum, entropy, pairs, ms H=1/32, both
// EhybEnt Viterbi passes — the Viterbi is also the most expensive part,
// ~half the screen time) and keep only banded64/32/16/8 fwd+bwd,
// ms fwd/bwd H {4,8,16}, brute6, const-0. The trimmed set keeps every
// screen winner observed on practice + fresh seed 4.
std::vector<ScreenCandidate> ScreenCandidates(const uint8_t* samples, int width,
                                              int height, int bpp,
                                              int switchPenaltyBits = 16,
                                              bool trimmed = false);

// Filter refiner: starting from `initFilters` (one filter byte per row),

// Greedy LZ77 walk (3-byte hash, short chain) + fixed-Huffman bit cost.
// Fast proxy for the optimal-parse cost; used to RANK candidate streams.
double EstimateCost(const uint8_t* data, size_t n);

// Band recombination over pre-built candidate streams: per bandH-row
// band, the lowest token-distribution bit-cost plan wins (StripScorer
// with the rolling 32 KiB of already-chosen bytes as history).
// Deterministic: fixed band grid, ties keep the lowest plan index.
struct RecombineResult {
  std::vector<uint8_t> stream;  // recombined filtered stream
  std::vector<int> choices;     // winning plan index per band
};

RecombineResult RecombineStreams(const std::vector<std::vector<uint8_t>>& plans,
                                 int height, int stride, int bandH);

// Lightweight recombination for large forms: trimmed 4-plan pool
// (const-0, const-4, banded16-fwd, banded8-fwd), recombined per bandH.
RecombineResult RecombineLargePlans(const uint8_t* samples, int width,
                                    int height, int bpp, int bandH);

// Generate Viterbi + multi-scale filter candidates for one image's raw
// samples (unfiltered, bpp bytes per pixel, row-major, no filter bytes).
// Returns the new candidates (Viterbi, multi-scale fwd/bwd H=4/8/16) with
// their estimates filled in. The caller ranks them against the existing
// candidates and runs full optimal DEFLATE on the best.
// switchPenaltyBits: cost (in bits) of changing filter between adjacent
// rows in the Viterbi DP; default 16.
std::vector<FilterCandidate> FilterCandidates(const uint8_t* samples, int width,
                                              int height, int bpp,
                                              int switchPenaltyBits = 16);

// Filter refiner: starting from `initFilters` (one filter byte per row),
// sweep fixed bands, replacing each band with the constant filter that
// strictly reduces the measured size. Returns the refined filtered
// stream (height * (1 + rowBytes)). `level` is the zlib level used for
// the size measurements (V6: 1; V7: 6 — a better proxy for the optimal
// parser; bands stay {32,16,8} — bands 4/2/1 + level 4 were rejected in V5).
std::vector<uint8_t> BandRefine(const uint8_t* samples, int width, int height, int bpp,
                                const uint8_t* initFilters, size_t initLen, int level = 1);
