// filter_engine.cc — C++ filter-candidate generators + fast DEFLATE cost
// estimator for the png-squeeze V4 entry. Deterministic: fixed budgets
// only, no clock, no threads, no I/O.
#include "filter_engine.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

// ---- RFC 1951 tables (subset needed for fixed-Huffman cost estimates) ----
static const int kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const int kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const int kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const int kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static uint8_t kLenSymOfLen[259];
static uint8_t kDistSymOfDist[32769];
static int32_t kLitCost[256];     // fixed-Huffman literal bit cost
static int32_t kLenSymBits[29];   // fixed-Huffman length-symbol bit cost (incl. extra)
static int32_t kDistCost[32769];  // fixed-Huffman distance bit cost (incl. extra)

static void InitCostTables() {
  static bool done = false;
  if (done) return;
  done = true;
  std::memset(kLenSymOfLen, 0, sizeof(kLenSymOfLen));
  for (int s = 0; s < 29; s++) {
    int lo = kLenBase[s];
    int hi = s == 28 ? 258 : kLenBase[s] + ((1 << kLenExtra[s]) - 1);
    for (int l = lo; l <= hi; l++) kLenSymOfLen[l] = (uint8_t)s;
  }
  std::memset(kDistSymOfDist, 0, sizeof(kDistSymOfDist));
  for (int s = 0; s < 30; s++) {
    int lo = kDistBase[s];
    int hi = s == 29 ? 32768 : kDistBase[s] + ((1 << kDistExtra[s]) - 1);
    for (int d = lo; d <= hi; d++) kDistSymOfDist[d] = (uint8_t)s;
  }
  for (int i = 0; i < 256; i++) kLitCost[i] = (i < 144) ? 8 : 9;
  for (int s = 0; s < 29; s++) {
    int sym = 257 + s;
    int bits = (sym < 280) ? 7 : 8;
    kLenSymBits[s] = bits + kLenExtra[s];
  }
  for (int d = 1; d <= 32768; d++) {
    int s = kDistSymOfDist[d];
    kDistCost[d] = 5 + kDistExtra[s];
  }
  kDistCost[0] = 0;
}

// ---- PNG row filter (types 0..4), byte arithmetic mod 256 ----
static inline uint8_t PaethPredictor(int a, int b, int c) {
  int p = a + b - c;
  int pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
  if (pa <= pb && pa <= pc) return (uint8_t)a;
  if (pb <= pc) return (uint8_t)b;
  return (uint8_t)c;
}

// Filter one row (rowBytes = width*bpp). `prev` is the previous row's RAW
// bytes (nullptr for the first row, treated as zeros). Output `out`.
static void FilterRow(int f, const uint8_t* row, const uint8_t* prev, int rowBytes,
                      int bpp, uint8_t* out) {
  switch (f) {
    case 0:
      std::memcpy(out, row, (size_t)rowBytes);
      return;
    case 1:
      for (int i = 0; i < rowBytes; i++) {
        int left = i >= bpp ? row[i - bpp] : 0;
        out[i] = (uint8_t)(row[i] - left);
      }
      return;
    case 2:
      for (int i = 0; i < rowBytes; i++) {
        int up = prev ? prev[i] : 0;
        out[i] = (uint8_t)(row[i] - up);
      }
      return;
    case 3:
      for (int i = 0; i < rowBytes; i++) {
        int left = i >= bpp ? row[i - bpp] : 0;
        int up = prev ? prev[i] : 0;
        out[i] = (uint8_t)(row[i] - ((left + up) >> 1));
      }
      return;
    default:  // 4 = Paeth
      for (int i = 0; i < rowBytes; i++) {
        int left = i >= bpp ? row[i - bpp] : 0;
        int up = prev ? prev[i] : 0;
        int upLeft = (i >= bpp && prev) ? prev[i - bpp] : 0;
        out[i] = (uint8_t)(row[i] - PaethPredictor(left, up, upLeft));
      }
      return;
  }
}

}  // namespace

// ---- Greedy LZ77 + frequency-based cost estimate ----
// Literal costs come from the stream's own byte frequencies (Laplace
// smoothed, -log2, quantized to 1/16 bit): a fixed-Huffman model badly
// mis-ranks palette/grey streams, where a handful of byte values dominate
// and dynamic Huffman charges them ~1-3 bits instead of 8-9 (measured
// 2026-11-27: fixed-cost estimator ranked the oracle-best filter 10th of
// 11 on i005/i008). Length/distance symbols use the fixed model (their
// alphabets are small and far less skewed). Match taken when its cost beats
// the literal cost of the same span (prefix sums give O(1) span costs).
// Returns estimated total bits (data only; block headers are
// near-identical across candidates and are omitted).
double EstimateCost(const uint8_t* data, size_t n) {
  InitCostTables();
  if (n == 0) return 0;
  // Literal costs in 1/16-bit units, from smoothed byte frequencies.
  std::vector<uint32_t> freq(256, 0);
  for (size_t i = 0; i < n; i++) freq[data[i]]++;
  int32_t litCostQ[256];
  for (int b = 0; b < 256; b++) {
    double p = (double)(freq[b] + 1) / (double)(n + 256);
    double bits = -std::log2(p);
    if (bits < 1) bits = 1;
    if (bits > 15) bits = 15;
    litCostQ[b] = (int32_t)std::lround(bits * 16.0);
  }
  // Prefix sums of literal costs (1/16-bit units).
  std::vector<int32_t> pref(n + 1, 0);
  for (size_t i = 0; i < n; i++) pref[i + 1] = pref[i] + litCostQ[data[i]];
  const int kHashBits = 15;
  const int kHashSize = 1 << kHashBits;
  const int kHashMask = kHashSize - 1;
  auto hashAt = [&](size_t i) -> int {
    return ((data[i] << 10) ^ (data[i + 1] << 5) ^ data[i + 2]) & kHashMask;
  };
  std::vector<int32_t> head(kHashSize, -1);
  std::vector<int32_t> prev(n, -1);
  int64_t bitsQ = 0;  // total in 1/16-bit units
  size_t i = 0;
  while (i < n) {
    int bestLen = 0;
    int bestDist = 0;
    if (i + 2 < n) {
      int h = hashAt(i);
      int32_t j = head[h];
      int chain = 4;
      int maxLen = (int)std::min<size_t>(258, n - i);
      while (j >= 0 && chain-- > 0) {
        int dist = (int)i - (int)j;
        if (dist > 32768) break;
        int len = 0;
        while (len < maxLen && data[(size_t)j + len] == data[i + len]) len++;
        if (len > bestLen) {
          bestLen = len;
          bestDist = dist;
          if (len >= maxLen) break;
        }
        j = prev[(size_t)j];
      }
    }
    if (bestLen >= 3) {
      int ls = kLenSymOfLen[bestLen];
      int32_t matchQ = (kLenSymBits[ls] + kDistCost[bestDist]) * 16;
      int32_t spanQ = pref[i + (size_t)bestLen] - pref[i];
      if (matchQ < spanQ) {
        bitsQ += matchQ;
        for (int k = 0; k < bestLen; k++) {
          size_t p = i + (size_t)k;
          if (p + 2 < n) {
            int h = hashAt(p);
            prev[p] = head[h];
            head[h] = (int32_t)p;
          }
        }
        i += (size_t)bestLen;
        continue;
      }
    }
    bitsQ += litCostQ[data[i]];
    if (i + 2 < n) {
      int h = hashAt(i);
      prev[i] = head[h];
      head[h] = (int32_t)i;
    }
    i++;
  }
  return (double)bitsQ / 16.0;
}

// ---- Public API (definitions in filter_engine.h) ----
// (Multi-scale generator + strip scorer live above, at namespace scope.)

// ---- Multi-scale snapped-band filter generator ----
// For strips of H rows, pick one filter per strip by a greedy LZ77+entropy
// score against a rolling 32 KB window of already-chosen filtered bytes
// (forward pass: strips above; backward pass: strips below, bottom-
// aligned). A small continuity bonus prefers keeping the previous strip's
// filter when the scores are close, so repeating structure keeps matching
// across strip boundaries. H in {4, 8, 16}; both directions.
// Strip scores use per-strip frequency-based literal costs (same model as
// EstimateCost) so filters that concentrate the byte distribution win.

struct StripScorer {
  // Window: last <=32768 chosen filtered bytes (linear, rebuilt per strip).
  std::vector<uint8_t> window;
  // Literal costs (1/16-bit) from the strip being scored.
  int32_t litQ[256];
  int32_t matchQ(int len, int dist) const {
    return (kLenSymBits[kLenSymOfLen[len]] + kDistCost[dist]) * 16;
  }
  void SetWindow(const std::vector<uint8_t>& w) { window = w; }
  void SetStripFreq(const uint8_t* strip, size_t n) {
    std::vector<uint32_t> freq(256, 0);
    for (size_t i = 0; i < n; i++) freq[strip[i]]++;
    for (int b = 0; b < 256; b++) {
      double p = (double)(freq[b] + 1) / (double)(n + 256);
      double bits = -std::log2(p);
      if (bits < 1) bits = 1;
      if (bits > 15) bits = 15;
      litQ[b] = (int32_t)std::lround(bits * 16.0);
    }
  }
  // Greedy-walk `strip` (length n) with matches into window+strip-so-far.
  // Returns estimated bits (1/16-bit units).
  int64_t ScoreStrip(const uint8_t* strip, size_t n) const {
    const int kHashBits = 15;
    const int kHashSize = 1 << kHashBits;
    const int kHashMask = kHashSize - 1;
    const size_t W = window.size();
    auto byteAt = [&](size_t pos) -> uint8_t {
      return pos < W ? window[pos] : strip[pos - W];
    };
    auto hashAt = [&](size_t pos) -> int {
      return ((byteAt(pos) << 10) ^ (byteAt(pos + 1) << 5) ^ byteAt(pos + 2)) & kHashMask;
    };
    std::vector<int32_t> head(kHashSize, -1);
    std::vector<int32_t> prev(W + n, -1);
    for (size_t p = 0; p + 2 < W; p++) {
      int h = hashAt(p);
      prev[p] = head[h];
      head[h] = (int32_t)p;
    }
    std::vector<int32_t> pref(n + 1, 0);
    for (size_t i = 0; i < n; i++) pref[i + 1] = pref[i] + litQ[strip[i]];
    int64_t bitsQ = 0;
    size_t i = 0;
    while (i < n) {
      size_t pos = W + i;
      int bestLen = 0;
      int bestDist = 0;
      if (i + 2 < n) {
        int h = hashAt(pos);
        int32_t j = head[h];
        int chain = 4;
        int maxLen = (int)std::min<size_t>(258, n - i);
        while (j >= 0 && chain-- > 0) {
          int dist = (int)pos - (int)j;
          if (dist > 32768) break;
          int len = 0;
          while (len < maxLen && byteAt((size_t)j + len) == strip[i + len]) len++;
          if (len > bestLen) {
            bestLen = len;
            bestDist = dist;
            if (len >= maxLen) break;
          }
          j = prev[(size_t)j];
        }
      }
      if (bestLen >= 3) {
        int32_t mq = matchQ(bestLen, bestDist);
        int32_t spanQ = pref[i + (size_t)bestLen] - pref[i];
        if (mq < spanQ) {
          bitsQ += mq;
          for (int k = 0; k < bestLen; k++) {
            size_t p = W + i + (size_t)k;
            if (p + 2 < W + n) {
              int h = hashAt(p);
              prev[p] = head[h];
              head[h] = (int32_t)p;
            }
          }
          i += (size_t)bestLen;
          continue;
        }
      }
      bitsQ += litQ[strip[i]];
      if (pos + 2 < W + n) {
        int h = hashAt(pos);
        prev[pos] = head[h];
        head[h] = (int32_t)pos;
      }
      i++;
    }
    return bitsQ;
  }
};

// One multi-scale pass. `forward` = top-to-bottom (window = strips above);
// backward = bottom-to-top with bottom-aligned strips (window = below).
// Returns the full filtered stream (height * (1 + rowBytes)).
static std::vector<uint8_t> MultiScalePass(const uint8_t* samples, int width, int height,
                                           int bpp, int H, bool forward) {
  const int rowBytes = width * bpp;
  const int stride = rowBytes + 1;
  std::vector<uint8_t> filt((size_t)height * 5 * rowBytes);
  for (int r = 0; r < height; r++) {
    const uint8_t* row = samples + (size_t)r * rowBytes;
    const uint8_t* prev = r > 0 ? samples + (size_t)(r - 1) * rowBytes : nullptr;
    for (int f = 0; f < 5; f++) {
      FilterRow(f, row, prev, rowBytes, bpp, &filt[((size_t)r * 5 + f) * rowBytes]);
    }
  }
  std::vector<std::pair<int, int>> strips;
  if (forward) {
    for (int s = 0; s < height; s += H) strips.emplace_back(s, std::min(height, s + H));
  } else {
    int rem = height % H;
    int s = 0;
    if (rem > 0) { strips.emplace_back(0, rem); s = rem; }
    for (; s < height; s += H) strips.emplace_back(s, std::min(height, s + H));
  }
  std::vector<int> stripFilter(strips.size(), 0);
  std::vector<uint8_t> chosen;
  chosen.reserve((size_t)height * stride);
  StripScorer scorer;
  const int64_t kContinuityBonusQ = 16 * 8;  // 8 bits per strip for keeping the filter
  int prevFilter = -1;  // filter of the previously processed strip (pass order)
  // Process strips in pass order: top-to-bottom for forward (window = strips
  // above), bottom-to-top for backward (window = strips below).
  for (size_t oi = 0; oi < strips.size(); oi++) {
    size_t si = forward ? oi : strips.size() - 1 - oi;
    int r0 = strips[si].first, r1 = strips[si].second;
    int rows = r1 - r0;
    size_t wStart = chosen.size() > 32768 ? chosen.size() - 32768 : 0;
    scorer.SetWindow(std::vector<uint8_t>(chosen.begin() + (ptrdiff_t)wStart, chosen.end()));
    int bestF = 0;
    int64_t bestScore = INT64_MAX;
    // Snapped Exact-Up: if every row in the strip is identical to its
    // predecessor, filter 2 (Up) makes the whole strip zero bytes.
    bool allSameAsPrev = r0 > 0;
    for (int r = r0; allSameAsPrev && r < r1; r++) {
      if (std::memcmp(samples + (size_t)r * rowBytes,
                      samples + (size_t)(r - 1) * rowBytes, (size_t)rowBytes) != 0)
        allSameAsPrev = false;
    }
    std::vector<uint8_t> cand((size_t)rows * stride);
    if (allSameAsPrev) {
      bestF = 2;
    } else
    for (int f = 0; f < 5; f++) {
      for (int r = r0; r < r1; r++) {
        size_t off = (size_t)(r - r0) * stride;
        cand[off] = (uint8_t)f;
        std::memcpy(&cand[off + 1], &filt[((size_t)r * 5 + f) * rowBytes], (size_t)rowBytes);
      }
      scorer.SetStripFreq(cand.data(), cand.size());
      int64_t score = scorer.ScoreStrip(cand.data(), cand.size());
      if (prevFilter >= 0 && f == prevFilter) score -= kContinuityBonusQ;
      if (score < bestScore) { bestScore = score; bestF = f; }
    }
    stripFilter[si] = bestF;
    prevFilter = bestF;
    for (int r = r0; r < r1; r++) {
      chosen.push_back((uint8_t)bestF);
      chosen.insert(chosen.end(), &filt[((size_t)r * 5 + bestF) * rowBytes],
                    &filt[((size_t)r * 5 + bestF) * rowBytes] + rowBytes);
    }
  }
  std::vector<uint8_t> out((size_t)height * stride);
  if (forward) {
    out = chosen;
  } else {
    for (size_t si = 0; si < strips.size(); si++) {
      int r0 = strips[si].first, r1 = strips[si].second;
      int f = stripFilter[si];
      for (int r = r0; r < r1; r++) {
        size_t off = (size_t)r * stride;
        out[off] = (uint8_t)f;
        std::memcpy(&out[off + 1], &filt[((size_t)r * 5 + f) * rowBytes], (size_t)rowBytes);
      }
    }
  }
  return out;
}

// ---- Filter refiner ----
// Refines an initial per-row filter array in fixed bands, accepting a
// flip only when it strictly reduces the measured size. Deterministic.
#include <zlib.h>

static size_t Zlib1Size(const uint8_t* data, size_t n) {
  uLongf bound = compressBound((uLong)n);
  std::vector<uint8_t> out(bound);
  uLongf outLen = bound;
  if (compress2(out.data(), &outLen, data, (uLong)n, 1) != Z_OK) return SIZE_MAX;
  return (size_t)outLen;
}

static std::vector<uint8_t> BuildStream(const uint8_t* samples, int width, int height,
                                        int bpp, const uint8_t* filters) {
  const int rowBytes = width * bpp;
  const int stride = rowBytes + 1;
  std::vector<uint8_t> out((size_t)height * stride);
  std::vector<uint8_t> filtRow((size_t)rowBytes);
  for (int r = 0; r < height; r++) {
    const uint8_t* row = samples + (size_t)r * rowBytes;
    const uint8_t* prev = r > 0 ? samples + (size_t)(r - 1) * rowBytes : nullptr;
    FilterRow(filters[r], row, prev, rowBytes, bpp, filtRow.data());
    size_t off = (size_t)r * stride;
    out[off] = filters[r];
    std::memcpy(&out[off + 1], filtRow.data(), (size_t)rowBytes);
  }
  return out;
}

std::vector<uint8_t> BandRefine(const uint8_t* samples, int width, int height, int bpp,
                                const uint8_t* initFilters, size_t initLen) {
  const int rowBytes = width * bpp;
  const int stride = rowBytes + 1;
  std::vector<uint8_t> filters(initFilters, initFilters + initLen);
  if ((int)filters.size() != height) return BuildStream(samples, width, height, bpp, filters.data());
  std::vector<uint8_t> stream = BuildStream(samples, width, height, bpp, filters.data());
  std::vector<uint8_t> bandBuf;
  std::vector<uint8_t> filtRow((size_t)rowBytes);
  const int kLookRows = 8;
  for (int band : {32, 16, 8}) {
    int step = std::max(1, band / 2);
    for (int r0 = 0; r0 < height; r0 += step) {
      int r1 = std::min(height, r0 + band);
      size_t bandOff = (size_t)r0 * stride;
      size_t bandLen = (size_t)(r1 - r0) * stride;
      size_t ctxStart = bandOff > 32768 ? bandOff - 32768 : 0;
      size_t ctxLen = bandOff - ctxStart;
      int lookEnd = std::min(height, r1 + kLookRows);
      size_t lookOff = (size_t)r1 * stride;
      size_t lookLen = (size_t)(lookEnd - r1) * stride;
      // Current band score (with the band's present, possibly mixed, filters).
      bandBuf.clear();
      bandBuf.insert(bandBuf.end(), stream.begin() + (ptrdiff_t)ctxStart,
                     stream.begin() + (ptrdiff_t)(ctxStart + ctxLen));
      bandBuf.insert(bandBuf.end(), stream.begin() + (ptrdiff_t)bandOff,
                     stream.begin() + (ptrdiff_t)(bandOff + bandLen));
      bandBuf.insert(bandBuf.end(), stream.begin() + (ptrdiff_t)lookOff,
                     stream.begin() + (ptrdiff_t)(lookOff + lookLen));
      size_t bestSize = Zlib1Size(bandBuf.data(), bandBuf.size());
      int bestF = -1;
      // Try each constant filter for the whole band.
      for (int f = 0; f < 5; f++) {
        bandBuf.clear();
        bandBuf.insert(bandBuf.end(), stream.begin() + (ptrdiff_t)ctxStart,
                       stream.begin() + (ptrdiff_t)(ctxStart + ctxLen));
        for (int r = r0; r < r1; r++) {
          const uint8_t* row = samples + (size_t)r * rowBytes;
          const uint8_t* prev = r > 0 ? samples + (size_t)(r - 1) * rowBytes : nullptr;
          FilterRow(f, row, prev, rowBytes, bpp, filtRow.data());
          bandBuf.push_back((uint8_t)f);
          bandBuf.insert(bandBuf.end(), filtRow.begin(), filtRow.end());
        }
        bandBuf.insert(bandBuf.end(), stream.begin() + (ptrdiff_t)lookOff,
                       stream.begin() + (ptrdiff_t)(lookOff + lookLen));
        size_t s = Zlib1Size(bandBuf.data(), bandBuf.size());
        if (s < bestSize) {
          bestSize = s;
          bestF = f;
        }
      }
      if (bestF >= 0) {
        for (int r = r0; r < r1; r++) filters[r] = (uint8_t)bestF;
        stream = BuildStream(samples, width, height, bpp, filters.data());
      }
    }
  }
  return stream;
}

std::vector<FilterCandidate> FilterCandidates(const uint8_t* samples, int width,
                                              int height, int bpp) {
  std::vector<FilterCandidate> out;
  // Windowed per-row selectors, H = window height in rows, both directions.
  for (int H : {1, 4, 8, 16, 32}) {
    for (bool fwd : {true, false}) {
      FilterCandidate c;
      c.name = std::string("ms-") + (fwd ? "fwd-" : "bwd-") + std::to_string(H);
      c.stream = MultiScalePass(samples, width, height, bpp, H, fwd);
      c.estimateBits = EstimateCost(c.stream.data(), c.stream.size());
      out.push_back(std::move(c));
    }
  }
  return out;
}
