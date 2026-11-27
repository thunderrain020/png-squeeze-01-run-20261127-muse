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

// Greedy LZ77 walk (3-byte hash, short chain) + fixed-Huffman bit cost.
// Fast proxy for the optimal-parse cost; used to RANK candidate streams.
double EstimateCost(const uint8_t* data, size_t n);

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
// stream (height * (1 + rowBytes)).
std::vector<uint8_t> BandRefine(const uint8_t* samples, int width, int height, int bpp,
                                const uint8_t* initFilters, size_t initLen);
