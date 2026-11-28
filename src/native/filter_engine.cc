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

// ---- Precomputed 5-filter row table (V6) ----
// All five filtered rows for every row, computed ONCE per image and
// shared by every candidate generator (multi-scale, Viterbi, BandRefine)
// instead of being rebuilt per candidate. Layout: table[(r*5+f)*rowBytes].
struct FilterTable {
  int width = 0, height = 0, bpp = 0, rowBytes = 0, stride = 0;
  std::vector<uint8_t> t;
  const uint8_t* row(int r, int f) const {
    return &t[((size_t)r * 5 + (size_t)f) * (size_t)rowBytes];
  }
};

static FilterTable BuildFilterTable(const uint8_t* samples, int width, int height, int bpp) {
  FilterTable tab;
  tab.width = width;
  tab.height = height;
  tab.bpp = bpp;
  tab.rowBytes = width * bpp;
  tab.stride = tab.rowBytes + 1;
  tab.t.assign((size_t)height * 5 * (size_t)tab.rowBytes, 0);
  for (int r = 0; r < height; r++) {
    const uint8_t* row = samples + (size_t)r * tab.rowBytes;
    const uint8_t* prev = r > 0 ? samples + (size_t)(r - 1) * tab.rowBytes : nullptr;
    for (int f = 0; f < 5; f++) {
      FilterRow(f, row, prev, tab.rowBytes, bpp,
                &tab.t[((size_t)r * 5 + (size_t)f) * (size_t)tab.rowBytes]);
    }
  }
  return tab;
}

// Forward declaration (defined below FilterCandidates' helpers).
static std::vector<uint8_t> BuildStreamFromTable(const FilterTable& tab,
                                                 const uint8_t* filters);

// One multi-scale pass. `forward` = top-to-bottom (window = strips above);
// backward = bottom-to-top with bottom-aligned strips (window = below).
// Returns the full filtered stream (height * (1 + rowBytes)).
static std::vector<uint8_t> MultiScalePass(const FilterTable& tab, const uint8_t* samples,
                                           int width, int height, int bpp, int H, bool forward) {
  const int rowBytes = tab.rowBytes;
  const int stride = tab.stride;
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
        std::memcpy(&cand[off + 1], tab.row(r, f), (size_t)rowBytes);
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
      chosen.insert(chosen.end(), tab.row(r, bestF), tab.row(r, bestF) + rowBytes);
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
        std::memcpy(&out[off + 1], tab.row(r, f), (size_t)rowBytes);
      }
    }
  }
  return out;
}

// ---- 5-state Viterbi DP filter assignment (V6) ----
// Per-row filter choice with a switch penalty, so the assignment does
// not thrash filters (each switch breaks LZ77 matches across the row
// boundary). Row costs come from a greedy LZ77 walk against a fixed
// reference window (the previous 32 KB of a reference stream) with
// per-row adaptive literal costs, mirroring StripScorer. The window
// hash is built once per row and shared across the five filters; head
// modifications are undone after each filter's row score, so scoring a
// filter costs O(rowBytes), not O(32 KiB).
struct ViterbiRowScorer {
  std::vector<uint8_t> window;
  std::vector<int32_t> winHead;  // 32 KiB hash over window positions
  std::vector<int32_t> winPrev;  // prev links for window positions
  std::vector<int32_t> head;     // working hash (restored after each row)
  std::vector<int32_t> prev;     // working prev (W + max row length)
  std::vector<std::pair<int, int32_t>> undo;  // (hash, old head) pairs
  int32_t litQ[256];
  // V7 (EhybEnt): when set, literal costs come from the reference
  // stream's GLOBAL byte frequencies (marginal-context entropy) instead
  // of each row's own frequencies. V6's per-row adaptive costs let a row
  // re-price its own rare bytes cheaply, which mis-ranks filters whose
  // bytes are rare globally but common in that row.
  bool globalLit = false;
  int32_t globalLitQ[256];
  size_t W = 0;

  void SetLitCosts(const int32_t q[256]) {
    globalLit = true;
    for (int b = 0; b < 256; b++) globalLitQ[b] = q[b];
  }

  int matchQ(int len, int dist) const {
    return (kLenSymBits[kLenSymOfLen[len]] + kDistCost[dist]) * 16;
  }

  void SetWindow(const uint8_t* w, size_t n) {
    window.assign(w, w + n);
    W = n;
    const int kHashBits = 15;
    const int kHashSize = 1 << kHashBits;
    const int kHashMask = kHashSize - 1;
    winHead.assign(kHashSize, -1);
    winPrev.assign(W, -1);
    auto hashAt = [&](size_t i) -> int {
      return ((window[i] << 10) ^ (window[i + 1] << 5) ^ window[i + 2]) & kHashMask;
    };
    for (size_t p = 0; p + 2 < W; p++) {
      int h = hashAt(p);
      winPrev[p] = winHead[h];
      winHead[h] = (int32_t)p;
    }
    head = winHead;
    prev.assign(W + 8192, -1);
    for (size_t p = 0; p < W; p++) prev[p] = winPrev[p];
  }

  // Score one stream row (filter byte + filtered bytes, length n) against
  // the window. Returns estimated bits in 1/16-bit units.
  int64_t ScoreRow(const uint8_t* row, size_t n) {
    if (prev.size() < W + n) prev.resize(W + n, -1);
    // Literal costs: global marginal costs when set (EhybEnt), else the
    // V6 per-row adaptive costs from this row's own byte frequencies.
    if (globalLit) {
      for (int b = 0; b < 256; b++) litQ[b] = globalLitQ[b];
    } else {
      uint32_t freq[256] = {};
      for (size_t i = 0; i < n; i++) freq[row[i]]++;
      for (int b = 0; b < 256; b++) {
        double p = (double)(freq[b] + 1) / (double)(n + 256);
        double bits = -std::log2(p);
        if (bits < 1) bits = 1;
        if (bits > 15) bits = 15;
        litQ[b] = (int32_t)std::lround(bits * 16.0);
      }
    }
    std::vector<int32_t> pref(n + 1, 0);
    for (size_t i = 0; i < n; i++) pref[i + 1] = pref[i] + litQ[row[i]];
    const int kHashBits = 15;
    const int kHashMask = (1 << kHashBits) - 1;
    auto byteAt = [&](size_t pos) -> uint8_t {
      return pos < W ? window[pos] : row[pos - W];
    };
    auto hashAt = [&](size_t pos) -> int {
      return ((byteAt(pos) << 10) ^ (byteAt(pos + 1) << 5) ^ byteAt(pos + 2)) & kHashMask;
    };
    undo.clear();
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
          while (len < maxLen && byteAt((size_t)j + len) == row[i + len]) len++;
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
              undo.emplace_back(h, head[h]);
              prev[p] = head[h];
              head[h] = (int32_t)p;
            }
          }
          i += (size_t)bestLen;
          continue;
        }
      }
      bitsQ += litQ[row[i]];
      if (pos + 2 < W + n) {
        int h = hashAt(pos);
        undo.emplace_back(h, head[h]);
        prev[pos] = head[h];
        head[h] = (int32_t)pos;
      }
      i++;
    }
    // Restore the window hash (reverse order: same bucket may repeat).
    for (size_t k = undo.size(); k-- > 0;) head[undo[k].first] = undo[k].second;
    return bitsQ;
  }
};

// One Viterbi pass. `forward` = top-to-bottom (window = reference bytes
// above the row); backward = bottom-to-top (window = reference bytes
// below). Returns the chosen filter per row.
static std::vector<uint8_t> ViterbiPass(const FilterTable& tab,
                                        const std::vector<uint8_t>& refStream,
                                        int switchPenaltyQ, bool forward) {
  const int height = tab.height;
  const int stride = tab.stride;
  const int rowBytes = tab.rowBytes;
  std::vector<uint8_t> filters((size_t)height, 0);
  std::vector<std::vector<uint8_t>> back((size_t)height, std::vector<uint8_t>(5, 0));
  int64_t dp[5];
  for (int f = 0; f < 5; f++) dp[f] = 0;
  ViterbiRowScorer scorer;
  std::vector<uint8_t> rowBuf((size_t)stride);
  const size_t refLen = refStream.size();
  for (int oi = 0; oi < height; oi++) {
    int r = forward ? oi : height - 1 - oi;
    // Reference window: bytes before this row (forward) / after it (backward).
    size_t wStart, wLen;
    if (forward) {
      size_t rowOff = (size_t)r * stride;
      wStart = rowOff > 32768 ? rowOff - 32768 : 0;
      wLen = rowOff - wStart;
    } else {
      size_t rowOff = (size_t)(r + 1) * stride;
      wStart = rowOff;
      wLen = refLen > rowOff ? std::min<size_t>(32768, refLen - rowOff) : 0;
    }
    scorer.SetWindow(refStream.data() + wStart, wLen);
    int64_t rowCost[5];
    for (int f = 0; f < 5; f++) {
      rowBuf[0] = (uint8_t)f;
      std::memcpy(&rowBuf[1], tab.row(r, f), (size_t)rowBytes);
      rowCost[f] = scorer.ScoreRow(rowBuf.data(), (size_t)stride);
    }
    int64_t ndp[5];
    for (int f = 0; f < 5; f++) {
      int64_t best = INT64_MAX;
      uint8_t bestG = 0;
      for (int g = 0; g < 5; g++) {
        int64_t c = dp[g] + (g == f ? 0 : (int64_t)switchPenaltyQ);
        if (c < best) { best = c; bestG = (uint8_t)g; }
      }
      ndp[f] = rowCost[f] + best;
      back[(size_t)r][f] = bestG;
    }
    for (int f = 0; f < 5; f++) dp[f] = ndp[f];
  }
  // Backtrack from the cheapest final state.
  int bestF = 0;
  for (int f = 1; f < 5; f++) if (dp[f] < dp[bestF]) bestF = f;
  for (int oi = height - 1; oi >= 0; oi--) {
    int r = forward ? oi : height - 1 - oi;
    filters[(size_t)r] = (uint8_t)bestF;
    bestF = back[(size_t)r][bestF];
  }
  return filters;
}

// ---- Marginal-Context Entropy (EhybEnt) Viterbi (V7) ----
// Same 5-state DP as ViterbiPass, but (a) literal costs are the GLOBAL
// marginal costs from the reference stream's byte frequencies (see
// GlobalLitCosts), not per-row adaptive costs, and (b) Smart Exact-Up:
// a row byte-identical to the row above it in the image is FORCED to
// filter 2 (Up), which makes the whole filtered row zero bytes —
// provably optimal for that row, and it stops the DP from paying a
// switch penalty to stay on a worse filter. The force applies in both
// pass directions (filter 2 references the image row above, regardless
// of pass order). The V6 Viterbi (+25,335 B under full DEFLATE) used
// per-row adaptive costs and no Exact-Up; this variant is a different
// cost model, so it is benchmarked on its own merits.
static void GlobalLitCosts(const std::vector<uint8_t>& ref, int32_t litQ[256]) {
  uint64_t freq[256] = {};
  for (uint8_t b : ref) freq[b]++;
  double N = (double)ref.size();
  for (int b = 0; b < 256; b++) {
    double p = (double)(freq[b] + 1) / (N + 256.0);
    double bits = -std::log2(p);
    if (bits < 1) bits = 1;
    if (bits > 15) bits = 15;
    litQ[b] = (int32_t)std::lround(bits * 16.0);
  }
}

static std::vector<uint8_t> EhybEntViterbiPass(const FilterTable& tab,
                                               const uint8_t* samples,
                                               const std::vector<uint8_t>& refStream,
                                               const int32_t globalLitQ[256],
                                               int switchPenaltyQ, bool forward) {
  const int height = tab.height;
  const int stride = tab.stride;
  const int rowBytes = tab.rowBytes;
  std::vector<uint8_t> filters((size_t)height, 0);
  std::vector<std::vector<uint8_t>> back((size_t)height, std::vector<uint8_t>(5, 0));
  int64_t dp[5];
  for (int f = 0; f < 5; f++) dp[f] = 0;
  ViterbiRowScorer scorer;
  scorer.SetLitCosts(globalLitQ);
  std::vector<uint8_t> rowBuf((size_t)stride);
  const size_t refLen = refStream.size();
  // Rows byte-identical to the row above: forced to filter 2 (Up).
  std::vector<char> exactUp((size_t)height, 0);
  for (int r = 1; r < height; r++) {
    if (std::memcmp(samples + (size_t)r * rowBytes,
                    samples + (size_t)(r - 1) * rowBytes, (size_t)rowBytes) == 0)
      exactUp[(size_t)r] = 1;
  }
  const int64_t kInf = (int64_t)4e12;  // far above any real total, no overflow on add
  for (int oi = 0; oi < height; oi++) {
    int r = forward ? oi : height - 1 - oi;
    size_t wStart, wLen;
    if (forward) {
      size_t rowOff = (size_t)r * stride;
      wStart = rowOff > 32768 ? rowOff - 32768 : 0;
      wLen = rowOff - wStart;
    } else {
      size_t rowOff = (size_t)(r + 1) * stride;
      wStart = rowOff;
      wLen = refLen > rowOff ? std::min<size_t>(32768, refLen - rowOff) : 0;
    }
    scorer.SetWindow(refStream.data() + wStart, wLen);
    int64_t rowCost[5];
    if (exactUp[(size_t)r]) {
      for (int f = 0; f < 5; f++) rowCost[f] = kInf;
      rowBuf[0] = 2;
      std::memcpy(&rowBuf[1], tab.row(r, 2), (size_t)rowBytes);
      rowCost[2] = scorer.ScoreRow(rowBuf.data(), (size_t)stride);
    } else {
      for (int f = 0; f < 5; f++) {
        rowBuf[0] = (uint8_t)f;
        std::memcpy(&rowBuf[1], tab.row(r, f), (size_t)rowBytes);
        rowCost[f] = scorer.ScoreRow(rowBuf.data(), (size_t)stride);
      }
    }
    int64_t ndp[5];
    for (int f = 0; f < 5; f++) {
      int64_t best = INT64_MAX;
      uint8_t bestG = 0;
      for (int g = 0; g < 5; g++) {
        int64_t c = dp[g] + (g == f ? 0 : (int64_t)switchPenaltyQ);
        if (c < best) { best = c; bestG = (uint8_t)g; }
      }
      ndp[f] = rowCost[f] + best;
      back[(size_t)r][f] = bestG;
    }
    for (int f = 0; f < 5; f++) dp[f] = ndp[f];
  }
  int bestF = 0;
  for (int f = 1; f < 5; f++) if (dp[f] < dp[bestF]) bestF = f;
  for (int oi = height - 1; oi >= 0; oi--) {
    int r = forward ? oi : height - 1 - oi;
    filters[(size_t)r] = (uint8_t)bestF;
    bestF = back[(size_t)r][bestF];
  }
  return filters;
}

// ---- Filter refiner (V6: incremental, V5-validated bands/level) ----
// Refines an initial per-row filter array in fixed bands, accepting a
// flip only when it strictly reduces the measured size. Deterministic.
// Flipping a band is a memcpy from the precomputed table (no whole-stream
// rebuild per flip), the stream is updated in place for accepted flips,
// and one z_stream is reused for every size measurement.
// Bands {32,16,8} and zlib level 1 throughout: the V5-validated setting.
// (Bands 4/2/1 and level 4 were measured and REJECTED: they overfit the
// zlib proxy and lose under full optimal DEFLATE on i004/i006/i007.)
#include <zlib.h>

// Reusable zlib sizer: one z_stream, reset per call, fixed output buffer.
struct ZlibSizer {
  z_stream strm{};
  std::vector<uint8_t> out;
  ZlibSizer() {
    out.resize(1 << 22);  // 4 MB: far above any band buffer (~240 KB max)
    deflateInit2(&strm, 1, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY);
  }
  ~ZlibSizer() { deflateEnd(&strm); }
  size_t Size(const uint8_t* data, size_t n, int level) {
    return SizeDict(data, n, level, nullptr, 0);
  }
  // V7: size `data` at `level` with `dict` as the preset dictionary
  // (brute6 / banded selectors: the 32 KiB already written before the
  // trial row/band). Dictionary bytes are NOT part of the output.
  size_t SizeDict(const uint8_t* data, size_t n, int level, const uint8_t* dict, size_t dictLen) {
    return SizeDictStrat(data, n, level, Z_DEFAULT_STRATEGY, dict, dictLen);
  }
  // V8: size with an explicit strategy (Z_FILTERED for the L6 Viterbi:
  // per-row zlib costs with the filtered-data strategy).
  size_t SizeDictStrat(const uint8_t* data, size_t n, int level, int strategy, const uint8_t* dict, size_t dictLen) {
    deflateReset(&strm);
    deflateParams(&strm, level, strategy);
    if (dict != nullptr && dictLen > 0) deflateSetDictionary(&strm, dict, (uInt)dictLen);
    strm.next_in = const_cast<Bytef*>(data);
    strm.avail_in = (uInt)n;
    strm.next_out = out.data();
    strm.avail_out = (uInt)out.size();
    int rc = deflate(&strm, Z_FINISH);
    if (rc != Z_STREAM_END) return SIZE_MAX;
    return strm.total_out;
  }
};

// ---- L6 / Z_FILTERED Viterbi (V8) ----
// Same 5-state DP as ViterbiPass, but each row's cost under each filter
// is the ACTUAL zlib size at level 6 with Z_FILTERED strategy and the
// 32 KiB reference window as preset dictionary — a far closer proxy for
// the final DEFLATE cost than the greedy LZ77 walk (V6 Viterbi) or the
// global-entropy literal costs (V7 EhybEnt), both of which were
// rejected. Row costs are in 1/16-bit units (bytes * 8 bits * 16), so
// the switch penalty is on the same scale as ViterbiPass.
static std::vector<uint8_t> ZlibViterbiPass(const FilterTable& tab,
                                            const std::vector<uint8_t>& refStream,
                                            int switchPenaltyQ, bool forward) {
  const int height = tab.height;
  const int stride = tab.stride;
  const int rowBytes = tab.rowBytes;
  std::vector<uint8_t> filters((size_t)height, 0);
  std::vector<std::vector<uint8_t>> back((size_t)height, std::vector<uint8_t>(5, 0));
  int64_t dp[5];
  for (int f = 0; f < 5; f++) dp[f] = 0;
  ZlibSizer sizer;
  std::vector<uint8_t> rowBuf((size_t)stride);
  const size_t refLen = refStream.size();
  for (int oi = 0; oi < height; oi++) {
    int r = forward ? oi : height - 1 - oi;
    size_t wStart, wLen;
    if (forward) {
      size_t rowOff = (size_t)r * stride;
      wStart = rowOff > 32768 ? rowOff - 32768 : 0;
      wLen = rowOff - wStart;
    } else {
      size_t rowOff = (size_t)(r + 1) * stride;
      wStart = rowOff;
      wLen = refLen > rowOff ? std::min<size_t>(32768, refLen - rowOff) : 0;
    }
    const uint8_t* dict = refStream.data() + wStart;
    int64_t rowCost[5];
    for (int f = 0; f < 5; f++) {
      rowBuf[0] = (uint8_t)f;
      std::memcpy(&rowBuf[1], tab.row(r, f), (size_t)rowBytes);
      size_t sz = sizer.SizeDictStrat(rowBuf.data(), (size_t)stride, 6, Z_FILTERED, dict, wLen);
      rowCost[f] = (int64_t)sz * 128;  // bytes -> bits -> 1/16-bit units
    }
    int64_t ndp[5];
    for (int f = 0; f < 5; f++) {
      int64_t best = INT64_MAX;
      uint8_t bestG = 0;
      for (int g = 0; g < 5; g++) {
        int64_t c = dp[g] + (g == f ? 0 : (int64_t)switchPenaltyQ);
        if (c < best) { best = c; bestG = (uint8_t)g; }
      }
      ndp[f] = rowCost[f] + best;
      back[(size_t)r][f] = bestG;
    }
    for (int f = 0; f < 5; f++) dp[f] = ndp[f];
  }
  int bestF = 0;
  for (int f = 1; f < 5; f++) if (dp[f] < dp[bestF]) bestF = f;
  for (int oi = height - 1; oi >= 0; oi--) {
    int r = forward ? oi : height - 1 - oi;
    filters[(size_t)r] = (uint8_t)bestF;
    bestF = back[(size_t)r][bestF];
  }
  return filters;
}

std::vector<uint8_t> BandRefine(const uint8_t* samples, int width, int height, int bpp,
                                const uint8_t* initFilters, size_t initLen, int level) {
  FilterTable tab = BuildFilterTable(samples, width, height, bpp);
  const int rowBytes = tab.rowBytes;
  const int stride = tab.stride;
  std::vector<uint8_t> filters(initFilters, initFilters + initLen);
  if ((int)filters.size() != height) filters.assign((size_t)height, 0);
  std::vector<uint8_t> stream = BuildStreamFromTable(tab, filters.data());
  ZlibSizer sizer;
  std::vector<uint8_t> bandBuf;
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
      size_t bestSize = sizer.Size(bandBuf.data(), bandBuf.size(), level);
      int bestF = -1;
      // Try each constant filter for the whole band (memcpy from the table).
      for (int f = 0; f < 5; f++) {
        bandBuf.clear();
        bandBuf.insert(bandBuf.end(), stream.begin() + (ptrdiff_t)ctxStart,
                       stream.begin() + (ptrdiff_t)(ctxStart + ctxLen));
        for (int r = r0; r < r1; r++) {
          bandBuf.push_back((uint8_t)f);
          const uint8_t* trow = tab.row(r, f);
          bandBuf.insert(bandBuf.end(), trow, trow + rowBytes);
        }
        bandBuf.insert(bandBuf.end(), stream.begin() + (ptrdiff_t)lookOff,
                       stream.begin() + (ptrdiff_t)(lookOff + lookLen));
        size_t s = sizer.Size(bandBuf.data(), bandBuf.size(), level);
        if (s < bestSize) {
          bestSize = s;
          bestF = f;
        }
      }
      if (bestF >= 0) {
        for (int r = r0; r < r1; r++) {
          filters[r] = (uint8_t)bestF;
          size_t off = (size_t)r * stride;
          stream[off] = (uint8_t)bestF;
          std::memcpy(&stream[off + 1], tab.row(r, bestF), (size_t)rowBytes);
        }
      }
    }
  }
  return stream;
}

// Build a filtered stream from the precomputed table + one filter per row
// (memcpy only, no FilterRow calls).
static std::vector<uint8_t> BuildStreamFromTable(const FilterTable& tab,
                                                 const uint8_t* filters) {
  std::vector<uint8_t> out((size_t)tab.height * (size_t)tab.stride);
  for (int r = 0; r < tab.height; r++) {
    size_t off = (size_t)r * (size_t)tab.stride;
    out[off] = filters[r];
    std::memcpy(&out[off + 1], tab.row(r, filters[r]), (size_t)tab.rowBytes);
  }
  return out;
}

std::vector<FilterCandidate> FilterCandidates(const uint8_t* samples, int width,
                                              int height, int bpp,
                                              int switchPenaltyBits) {
  FilterTable tab = BuildFilterTable(samples, width, height, bpp);
  std::vector<FilterCandidate> out;
  std::vector<uint8_t> msFwd8, msBwd8;
  // Windowed per-row selectors, H = window height in rows, both directions.
  for (int H : {1, 4, 8, 16, 32}) {
    for (bool fwd : {true, false}) {
      FilterCandidate c;
      c.name = std::string("ms-") + (fwd ? "fwd-" : "bwd-") + std::to_string(H);
      c.stream = MultiScalePass(tab, samples, width, height, bpp, H, fwd);
      if (H == 8 && fwd) msFwd8 = c.stream;
      if (H == 8 && !fwd) msBwd8 = c.stream;
      c.estimateBits = EstimateCost(c.stream.data(), c.stream.size());
      out.push_back(std::move(c));
    }
  }
  // Viterbi DP (forward + backward), reference windows from the ms-8 streams.
  const int switchQ = switchPenaltyBits * 16;
  for (bool fwd : {true, false}) {
    const std::vector<uint8_t>& ref = fwd ? msFwd8 : msBwd8;
    std::vector<uint8_t> filters = ViterbiPass(tab, ref, switchQ, fwd);
    FilterCandidate c;
    c.name = std::string("viterbi-") + (fwd ? "fwd" : "bwd");
    c.stream = BuildStreamFromTable(tab, filters.data());
    c.estimateBits = EstimateCost(c.stream.data(), c.stream.size());
    out.push_back(std::move(c));
  }
  return out;
}

// ---- V7 screen: one FilterTable + one ZlibSizer, ~29 candidates ----

static double RowEntropy(const uint8_t* row, int n) {
  uint32_t freq[256] = {};
  for (int i = 0; i < n; i++) freq[row[i]]++;
  double h = 0;
  for (int b = 0; b < 256; b++) {
    if (freq[b] == 0) continue;
    double p = (double)freq[b] / (double)n;
    h -= p * std::log2(p);
  }
  return h;
}

static int64_t RowSignedSum(const uint8_t* row, int n) {
  int64_t s = 0;
  for (int i = 0; i < n; i++) {
    int v = row[i];
    s += v < 128 ? v : 256 - v;
  }
  return s;
}

static int RowPairs(const uint8_t* row, int n, uint32_t* seen, uint32_t stamp) {
  int c = 0;
  for (int i = 1; i < n; i++) {
    int pair = ((int)row[i - 1] << 8) | row[i];
    if (seen[pair] != stamp) {
      seen[pair] = stamp;
      c++;
    }
  }
  return c;
}

// One filter per band of B rows, chosen by zlib-6 with the 32 KiB already
// chosen before (forward) or after (backward) the band as dictionary.
// `stream` is the output buffer (already holds the chosen part for the
// backward pass's suffix, or the prefix for the forward pass).
static void BandedPass(const FilterTable& tab, const uint8_t* samples, int bandRows,
                       bool forward, ZlibSizer& sizer, std::vector<uint8_t>& stream) {
  const int height = tab.height;
  const int rowBytes = tab.rowBytes;
  const int stride = tab.stride;
  std::vector<uint8_t> bandBuf;
  if (forward) {
    for (int r0 = 0; r0 < height; r0 += bandRows) {
      int r1 = std::min(height, r0 + bandRows);
      size_t bandOff = (size_t)r0 * stride;
      size_t ctxStart = bandOff > 32768 ? bandOff - 32768 : 0;
      const uint8_t* dict = stream.data() + ctxStart;
      size_t dictLen = bandOff - ctxStart;
      int bestF = 0;
      size_t bestSize = SIZE_MAX;
      for (int f = 0; f < 5; f++) {
        bandBuf.clear();
        for (int r = r0; r < r1; r++) {
          bandBuf.push_back((uint8_t)f);
          const uint8_t* trow = tab.row(r, f);
          bandBuf.insert(bandBuf.end(), trow, trow + rowBytes);
        }
        size_t s = sizer.SizeDict(bandBuf.data(), bandBuf.size(), 6, dict, dictLen);
        if (s < bestSize) {
          bestSize = s;
          bestF = f;
        }
      }
      for (int r = r0; r < r1; r++) {
        size_t off = (size_t)r * stride;
        stream[off] = (uint8_t)bestF;
        std::memcpy(&stream[off + 1], tab.row(r, bestF), (size_t)rowBytes);
      }
    }
  } else {
    // Bottom-to-top: bands are aligned to the bottom (like MultiScalePass
    // backward); the dictionary is the 32 KiB already chosen BELOW the band.
    int rem = height % bandRows;
    std::vector<std::pair<int, int>> bands;
    int s = 0;
    if (rem > 0) {
      bands.emplace_back(0, rem);
      s = rem;
    }
    for (; s < height; s += bandRows) bands.emplace_back(s, std::min(height, s + bandRows));
    for (size_t bi = bands.size(); bi-- > 0;) {
      int r0 = bands[bi].first, r1 = bands[bi].second;
      size_t bandOff = (size_t)r0 * stride;
      size_t bandEnd = (size_t)r1 * stride;
      size_t dictLen = std::min<size_t>(32768, (size_t)height * stride - bandEnd);
      const uint8_t* dict = stream.data() + bandEnd;
      int bestF = 0;
      size_t bestSize = SIZE_MAX;
      for (int f = 0; f < 5; f++) {
        bandBuf.clear();
        for (int r = r0; r < r1; r++) {
          bandBuf.push_back((uint8_t)f);
          const uint8_t* trow = tab.row(r, f);
          bandBuf.insert(bandBuf.end(), trow, trow + rowBytes);
        }
        size_t sz = sizer.SizeDict(bandBuf.data(), bandBuf.size(), 6, dict, dictLen);
        if (sz < bestSize) {
          bestSize = sz;
          bestF = f;
        }
      }
      for (int r = r0; r < r1; r++) {
        size_t off = (size_t)r * stride;
        stream[off] = (uint8_t)bestF;
        std::memcpy(&stream[off + 1], tab.row(r, bestF), (size_t)rowBytes);
      }
    }
  }
}

std::vector<ScreenCandidate> ScreenCandidates(const uint8_t* samples, int width,
                                              int height, int bpp,
                                              int switchPenaltyBits, bool trimmed) {
  FilterTable tab = BuildFilterTable(samples, width, height, bpp);
  const int rowBytes = tab.rowBytes;
  const int stride = tab.stride;
  ZlibSizer sizer;
  std::vector<ScreenCandidate> out;
  auto size6 = [&](const std::vector<uint8_t>& st) {
    return sizer.Size(st.data(), st.size(), 6);
  };
  auto push = [&](const std::string& name, std::vector<uint8_t> stream) {
    ScreenCandidate c;
    c.name = name;
    c.zlib6Bytes = size6(stream);
    c.stream = std::move(stream);
    out.push_back(std::move(c));
  };
  // Constants 0..4 (trimmed: only 0 — constants 1..4 never win a screen).
  for (int f = 0; f < 5; f++) {
    if (trimmed && f != 0) continue;
    std::vector<uint8_t> filters((size_t)height, (uint8_t)f);
    push("const-" + std::to_string(f), BuildStreamFromTable(tab, filters.data()));
  }
  // Per-row selectors: minsum / entropy / pairs (lowest wins, ties keep
  // the lowest filter type). Trimmed: skipped (never in a Top-5 on either set).
  if (!trimmed) {
    std::vector<uint32_t> seen(65536, 0);
    std::vector<uint8_t> fMin((size_t)height, 0), fEnt((size_t)height, 0), fPair((size_t)height, 0);
    uint32_t stamp = 0;
    for (int r = 0; r < height; r++) {
      int64_t bestSum = INT64_MAX;
      double bestEnt = 1e30;
      int bestPairs = INT_MAX;
      for (int f = 0; f < 5; f++) {
        const uint8_t* trow = tab.row(r, f);
        int64_t s = RowSignedSum(trow, rowBytes);
        if (s < bestSum) {
          bestSum = s;
          fMin[(size_t)r] = (uint8_t)f;
        }
        double e = RowEntropy(trow, rowBytes);
        if (e < bestEnt) {
          bestEnt = e;
          fEnt[(size_t)r] = (uint8_t)f;
        }
        int p = RowPairs(trow, rowBytes, seen.data(), ++stamp);
        if (p < bestPairs) {
          bestPairs = p;
          fPair[(size_t)r] = (uint8_t)f;
        }
      }
    }
    push("minsum", BuildStreamFromTable(tab, fMin.data()));
    push("entropy", BuildStreamFromTable(tab, fEnt.data()));
    push("pairs", BuildStreamFromTable(tab, fPair.data()));
  }
  // brute6: per-row zlib-6 with the 32 KiB already written as dictionary.
  {
    std::vector<uint8_t> stream((size_t)height * stride);
    std::vector<uint8_t> trial((size_t)stride);
    for (int r = 0; r < height; r++) {
      size_t off = (size_t)r * stride;
      size_t ctxStart = off > 32768 ? off - 32768 : 0;
      const uint8_t* dict = stream.data() + ctxStart;
      size_t dictLen = off - ctxStart;
      int bestF = 0;
      size_t bestSize = SIZE_MAX;
      for (int f = 0; f < 5; f++) {
        trial[0] = (uint8_t)f;
        std::memcpy(&trial[1], tab.row(r, f), (size_t)rowBytes);
        size_t s = sizer.SizeDict(trial.data(), trial.size(), 6, dict, dictLen);
        if (s < bestSize) {
          bestSize = s;
          bestF = f;
        }
      }
      stream[off] = (uint8_t)bestF;
      std::memcpy(&stream[off + 1], tab.row(r, bestF), (size_t)rowBytes);
    }
    push("brute6", std::move(stream));
  }
  // tok5 (V9): per-row 5-filter stream scored by the token-distribution
  // model (ViterbiRowScorer: greedy LZ77 walk against the 32 KiB already
  // written, per-row adaptive literal costs) instead of zlib-6 dict
  // sizing (brute6). Same rolling-history idea as the band
  // recombination, at row granularity. UNTRIMMED ONLY: it wins a screen
  // (practice i007, -109 B) but costs ~4 s/set of per-row scoring, and
  // the ship config's runtime budget is already spent by the
  // recombination — the 4 s buys more safety margin than the 109 B
  // buys score. Kept here for holdout analysis.
  if (!trimmed) {
    std::vector<uint8_t> stream((size_t)height * stride);
    std::vector<uint8_t> trial((size_t)stride);
    ViterbiRowScorer scorer;
    for (int r = 0; r < height; r++) {
      size_t off = (size_t)r * stride;
      size_t ctxStart = off > 32768 ? off - 32768 : 0;
      scorer.SetWindow(stream.data() + ctxStart, off - ctxStart);
      int bestF = 0;
      int64_t bestScore = INT64_MAX;
      for (int f = 0; f < 5; f++) {
        trial[0] = (uint8_t)f;
        std::memcpy(&trial[1], tab.row(r, f), (size_t)rowBytes);
        int64_t s = scorer.ScoreRow(trial.data(), (size_t)stride);
        if (s < bestScore) {
          bestScore = s;
          bestF = f;
        }
      }
      stream[off] = (uint8_t)bestF;
      std::memcpy(&stream[off + 1], tab.row(r, bestF), (size_t)rowBytes);
    }
    push("tok5", std::move(stream));
  }
  // hyst4 (V8): per-row zlib-4 with the 32 KiB already written as
  // dictionary, keeping the current filter unless another beats it by
  // more than a margin. Untrimmed only: it reaches #2-#3 in screens
  // (fresh i002/i003) but LOSES under full DEFLATE both times (+160 B
  // on fresh i002, far worse on fresh i003), so it never wins — keeping
  // it in the trimmed screen would cost ~1 s/image of sizing for
  // nothing. brute6 over-switches less than feared; the margin does
  // not buy a better filter assignment.
  if (!trimmed) {
    std::vector<uint8_t> stream((size_t)height * stride);
    std::vector<uint8_t> trial((size_t)stride);
    const size_t kHystMargin = 8;
    int curF = 0;
    for (int r = 0; r < height; r++) {
      size_t off = (size_t)r * stride;
      size_t ctxStart = off > 32768 ? off - 32768 : 0;
      const uint8_t* dict = stream.data() + ctxStart;
      size_t dictLen = off - ctxStart;
      trial[0] = (uint8_t)curF;
      std::memcpy(&trial[1], tab.row(r, curF), (size_t)rowBytes);
      size_t bestSize = sizer.SizeDict(trial.data(), trial.size(), 4, dict, dictLen);
      int bestF = curF;
      for (int f = 0; f < 5; f++) {
        if (f == curF) continue;
        trial[0] = (uint8_t)f;
        std::memcpy(&trial[1], tab.row(r, f), (size_t)rowBytes);
        size_t s = sizer.SizeDict(trial.data(), trial.size(), 4, dict, dictLen);
        if (s + kHystMargin < bestSize) {
          bestSize = s;
          bestF = f;
        }
      }
      stream[off] = (uint8_t)bestF;
      std::memcpy(&stream[off + 1], tab.row(r, bestF), (size_t)rowBytes);
      curF = bestF;
    }
    push("hyst4", std::move(stream));
  }
  // Banded64/32/16/12/8, forward + backward (Dual-Start). V8 adds 12:
  // the 12-row band sits between the 16- and 8-row bands and wins on
  // images whose structure changes every ~12 rows.
  for (int band : {64, 32, 16, 12, 8}) {
    for (bool fwd : {true, false}) {
      std::vector<uint8_t> stream((size_t)height * stride, 0);
      BandedPass(tab, samples, band, fwd, sizer, stream);
      push(std::string("banded") + std::to_string(band) + (fwd ? "-fwd" : "-bwd"), std::move(stream));
    }
  }
  // Multi-scale fwd/bwd H {1,4,8,16,32} (trimmed: H {4,8,16} only —
  // H=1/32 never win a screen; the H=8 pair is the Viterbi reference).
  std::vector<uint8_t> msFwd8, msBwd8;
  for (int H : {1, 4, 8, 16, 32}) {
    if (trimmed && (H == 1 || H == 32)) continue;
    for (bool fwd : {true, false}) {
      std::vector<uint8_t> st = MultiScalePass(tab, samples, width, height, bpp, H, fwd);
      if (H == 8 && fwd) msFwd8 = st;
      if (H == 8 && !fwd) msBwd8 = st;
      push(std::string("ms-") + (fwd ? "fwd-" : "bwd-") + std::to_string(H), std::move(st));
    }
  }
  // EhybEnt Viterbi fwd/bwd (global marginal literal costs + Smart Exact-Up).
  // Trimmed: skipped — it never wins a screen on either set (best is
  // +145/+367 behind the banded/ms winner on i007/i003; it even loses to
  // the V6 winner on i007), and the two passes are ~half the screen time.
  if (!trimmed) {
    const int switchQ = switchPenaltyBits * 16;
    for (bool fwd : {true, false}) {
      const std::vector<uint8_t>& ref = fwd ? msFwd8 : msBwd8;
      int32_t litQ[256];
      GlobalLitCosts(ref, litQ);
      std::vector<uint8_t> filters = EhybEntViterbiPass(tab, samples, ref, litQ, switchQ, fwd);
      push(std::string("ehybent-") + (fwd ? "fwd" : "bwd"),
           BuildStreamFromTable(tab, filters.data()));
    }
  }
  // L6 / Z_FILTERED Viterbi fwd/bwd (V8): per-row zlib-6 Z_FILTERED costs
  // with the 32 KiB reference window as dictionary, in the 5-state DP.
  // Untrimmed only: it reaches #2 in a screen (fresh i003, 25 B behind
  // banded16-fwd) but LOSES under full DEFLATE (+344 B), and is #4/#5
  // (~7 kB behind) on fresh i002 — the zlib cost model ranks no better
  // than the greedy walk, so the two passes (~1-2 s/image) are not
  // worth keeping in the trimmed screen.
  if (!trimmed) {
    const int switchQ = switchPenaltyBits * 16;
    for (bool fwd : {true, false}) {
      const std::vector<uint8_t>& ref = fwd ? msFwd8 : msBwd8;
      std::vector<uint8_t> filters = ZlibViterbiPass(tab, ref, switchQ, fwd);
      push(std::string("zvit-") + (fwd ? "fwd" : "bwd"),
           BuildStreamFromTable(tab, filters.data()));
    }
  }
  return out;
}

// ---- 16-row token-distribution band recombination (V9 §2) ----
// For each bandH-row band, score every candidate plan's band bytes with
// the token-distribution model (StripScorer: greedy LZ77 + entropy
// bit-cost, rolling 32 KiB window = the recombined bytes already
// chosen) and splice the lowest-cost plan's rows into one stream.
// Deterministic: fixed band grid, ties keep the lowest plan index.
RecombineResult RecombineStreams(const std::vector<std::vector<uint8_t>>& plans,
                                 int height, int stride, int bandH) {
  RecombineResult res;
  if (plans.empty() || height <= 0 || stride <= 0 || bandH <= 0) return res;
  const size_t n = (size_t)height * (size_t)stride;
  for (const auto& p : plans) {
    if (p.size() != n) return res;
  }
  res.stream.reserve(n);
  StripScorer scorer;
  const int nb = (height + bandH - 1) / bandH;
  for (int b = 0; b < nb; b++) {
    int r0 = b * bandH;
    int r1 = std::min(height, r0 + bandH);
    int rows = r1 - r0;
    size_t off = (size_t)r0 * stride;
    size_t len = (size_t)rows * stride;
    size_t wStart = res.stream.size() > 32768 ? res.stream.size() - 32768 : 0;
    scorer.SetWindow(std::vector<uint8_t>(res.stream.begin() + (ptrdiff_t)wStart, res.stream.end()));
    int bestP = 0;
    int64_t bestScore = INT64_MAX;
    for (size_t pi = 0; pi < plans.size(); pi++) {
      const uint8_t* band = plans[pi].data() + off;
      scorer.SetStripFreq(band, len);
      int64_t s = scorer.ScoreStrip(band, len);
      if (s < bestScore) {
        bestScore = s;
        bestP = (int)pi;
      }
    }
    res.choices.push_back(bestP);
    res.stream.insert(res.stream.end(), plans[bestP].data() + off,
                      plans[bestP].data() + off + len);
  }
  return res;
}

// Lightweight recombination for large forms (V9 §2.3): only a trimmed
// 4-plan pool (const-0, const-4/Paeth, banded16-fwd, banded8-fwd) is
// built — no zlib-6 sizing of 18 candidates, no Viterbi/ms passes —
// then recombined per bandH rows. Cheaper than the full trimmed screen
// that the 150k skip exists to avoid.
RecombineResult RecombineLargePlans(const uint8_t* samples, int width,
                                    int height, int bpp, int bandH) {
  FilterTable tab = BuildFilterTable(samples, width, height, bpp);
  const int stride = tab.stride;
  std::vector<std::vector<uint8_t>> plans;
  for (int f : {0, 4}) {
    std::vector<uint8_t> filters((size_t)height, (uint8_t)f);
    plans.push_back(BuildStreamFromTable(tab, filters.data()));
  }
  ZlibSizer sizer;
  for (int band : {16, 8}) {
    std::vector<uint8_t> stream((size_t)height * stride, 0);
    BandedPass(tab, samples, band, true, sizer, stream);
    plans.push_back(std::move(stream));
  }
  return RecombineStreams(plans, height, stride, bandH);
}
