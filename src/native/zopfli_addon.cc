// zopfli_addon.cc — native port of the pure-TS optimal DEFLATE engine
// (src/deflate_zopfli.ts). N-API stable ABI (NAPI_VERSION=8, so the
// prebuilt .node loads on Node 22 as well as Node 24), -O3 -flto.
// Deterministic: fixed budgets only, no clock, no threads, no I/O.
// The TS engine stays as the fallback when the addon cannot load.
// Ported function by function; given identical inputs and budgets the
// output is byte-identical to the TS engine (verified in testing).
#define NAPI_VERSION 8
#include <node_api.h>

#include "filter_engine.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <utility>
#include <vector>

namespace {

// ---- DEFLATE length / distance tables (RFC 1951) ----
static const int kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const int kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const int kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const int kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static uint8_t kLenSymOfLen[259];
static uint8_t kDistSymOfDist[32769];
static uint8_t kFixedLitLen[288];

static void InitTables() {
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
  for (int i = 0; i < 144; i++) kFixedLitLen[i] = 8;
  for (int i = 144; i < 256; i++) kFixedLitLen[i] = 9;
  for (int i = 256; i < 280; i++) kFixedLitLen[i] = 7;
  for (int i = 280; i < 288; i++) kFixedLitLen[i] = 8;
}

static uint32_t Adler32(const uint8_t* data, size_t n) {
  uint32_t a = 1, b = 0;
  size_t i = 0;
  while (i < n) {
    size_t end = n < i + 5552 ? n : i + 5552;
    for (; i < end; i++) {
      a += data[i];
      b += a;
    }
    a %= 65521;
    b %= 65521;
  }
  return (b << 16) | a;
}

// ---- Huffman code lengths (two-queue + zlib overflow redistribution) ----
// Faithful port of huffmanLengths(): same tie-breaking, same overflow
// count (every node deeper than maxBits, leaves and internal alike).
static std::vector<uint8_t> HuffmanLengthsTQ(const std::vector<uint32_t>& freq, int maxBits) {  const int n = (int)freq.size();
  std::vector<uint8_t> lens(n, 0);
  std::vector<int> leaves;
  for (int i = 0; i < n; i++) if (freq[i] > 0) leaves.push_back(i);
  if (leaves.empty()) return lens;
  if (leaves.size() == 1) {
    lens[leaves[0]] = 1;
    return lens;
  }
  std::sort(leaves.begin(), leaves.end(), [&](int a, int b) {
    if (freq[a] != freq[b]) return freq[a] < freq[b];
    return a < b;
  });
  // Nodes: index < n are leaves; internal nodes appended after.
  std::vector<int32_t> nodeFreq;
  std::vector<int> nodeLeft, nodeRight;
  nodeFreq.reserve(2 * n);
  nodeLeft.reserve(2 * n);
  nodeRight.reserve(2 * n);
  for (int i = 0; i < n; i++) {
    nodeFreq.push_back((int32_t)freq[i]);
    nodeLeft.push_back(-1);
    nodeRight.push_back(-1);
  }
  std::vector<int> q = leaves;
  size_t qh = 0;
  std::vector<int> mq;
  size_t mh = 0;
  auto takeSmallest = [&]() -> int {
    if (mh < mq.size() && (qh >= q.size() || nodeFreq[mq[mh]] <= nodeFreq[q[qh]])) return mq[mh++];
    return q[qh++];
  };
  while ((q.size() - qh) + (mq.size() - mh) > 1) {
    int a = takeSmallest();
    int b = takeSmallest();
    int next = (int)nodeFreq.size();
    nodeFreq.push_back(nodeFreq[a] + nodeFreq[b]);
    nodeLeft.push_back(a);
    nodeRight.push_back(b);
    mq.push_back(next);
  }
  int root = !mq.empty() ? mq.back() : q.back();
  const int total = (int)nodeFreq.size();
  std::vector<int16_t> depthOf(total, 0);
  // DFS depths (iterative stack).
  std::vector<std::pair<int, int>> stack;
  stack.emplace_back(root, 0);
  while (!stack.empty()) {
    auto [node, d] = stack.back();
    stack.pop_back();
    depthOf[node] = (int16_t)d;
    if (nodeLeft[node] != -1) {
      stack.emplace_back(nodeLeft[node], d + 1);
      stack.emplace_back(nodeRight[node], d + 1);
    }
  }
  for (int s : leaves) lens[s] = (uint8_t)depthOf[s];
  int overflow = 0;
  for (int node = 0; node < total; node++) if (depthOf[node] > maxBits) overflow++;
  std::vector<int32_t> blCount(maxBits + 1, 0);
  for (int s : leaves) {
    if (lens[s] > maxBits) lens[s] = (uint8_t)maxBits;
    blCount[lens[s]]++;
  }
  if (overflow > 0) {
    do {
      int m = maxBits - 1;
      while (blCount[m] == 0) m--;
      blCount[m]--;
      blCount[m + 1] += 2;
      blCount[maxBits]--;
      overflow -= 2;
    } while (overflow > 0);
    std::vector<int> byFreq = leaves;
    std::sort(byFreq.begin(), byFreq.end(), [&](int a, int b) {
      if (freq[a] != freq[b]) return freq[a] > freq[b];
      return a < b;
    });
    size_t k = 0;
    for (int bits = 1; bits <= maxBits; bits++) {
      for (int32_t j = 0; j < blCount[bits]; j++) lens[byFreq[k++]] = (uint8_t)bits;
    }
  }
  return lens;
}

// ---- Length-limited Huffman lengths (package-merge) ----
// Optimal code lengths for `freq` with at most `maxBits` bits. Same
// result as the two-queue + overflow fix when the unconstrained tree
// already fits, strictly optimal when it does not. Scratch arena reused
// across calls (single-threaded addon; deterministic).
struct PMNode {
  size_t weight = 0;
  int32_t tail = -1;  // index into the pool, -1 = none
  int32_t count = 0;  // leaf symbol index, or leaves before this chain
};

struct PMArena {
  std::vector<PMNode> pool;
  size_t next = 0;
  std::vector<PMNode> leaves;
  // lists[l][0..1]: two lookahead chains per level.
  std::vector<std::array<int32_t, 2>> lists;
};

static void PMBoundary(PMArena& a, const std::vector<PMNode>& leaves, int numsymbols, int index) {
  int lastcount = a.pool[a.lists[index][1]].count;
  if (index == 0 && lastcount >= numsymbols) return;
  int32_t newIdx = (int32_t)a.next++;
  int32_t oldIdx = a.lists[index][1];
  a.lists[index][0] = oldIdx;
  a.lists[index][1] = newIdx;
  if (index == 0) {
    a.pool[newIdx].weight = leaves[lastcount].weight;
    a.pool[newIdx].count = lastcount + 1;
    a.pool[newIdx].tail = -1;
  } else {
    size_t sum = a.pool[a.lists[index - 1][0]].weight + a.pool[a.lists[index - 1][1]].weight;
    if (lastcount < numsymbols && sum > leaves[lastcount].weight) {
      a.pool[newIdx].weight = leaves[lastcount].weight;
      a.pool[newIdx].count = lastcount + 1;
      a.pool[newIdx].tail = a.pool[oldIdx].tail;
    } else {
      a.pool[newIdx].weight = sum;
      a.pool[newIdx].count = lastcount;
      a.pool[newIdx].tail = a.lists[index - 1][1];
      PMBoundary(a, leaves, numsymbols, index - 1);
      PMBoundary(a, leaves, numsymbols, index - 1);
    }
  }
}

static std::vector<uint8_t> HuffmanLengthsPM(const std::vector<uint32_t>& freq, int maxBits) {
  const int n = (int)freq.size();
  std::vector<uint8_t> lens(n, 0);
  std::vector<int> syms;
  for (int i = 0; i < n; i++) if (freq[i] > 0) syms.push_back(i);
  const int numsymbols = (int)syms.size();
  if (numsymbols == 0) return lens;
  if (numsymbols == 1) {
    lens[syms[0]] = 1;
    return lens;
  }
  if (numsymbols == 2) {
    lens[syms[0]] = 1;
    lens[syms[1]] = 1;
    return lens;
  }
  if ((1 << maxBits) < numsymbols) return HuffmanLengthsTQ(freq, maxBits);
  int mb = maxBits;
  if (numsymbols - 1 < mb) mb = numsymbols - 1;
  // Leaves sorted by (weight, symbol) ascending.
  std::vector<PMNode> leaves(numsymbols);
  for (int i = 0; i < numsymbols; i++) {
    leaves[i].weight = freq[syms[i]];
    leaves[i].count = syms[i];
  }
  std::sort(leaves.begin(), leaves.end(), [](const PMNode& a, const PMNode& b) {
    if (a.weight != b.weight) return a.weight < b.weight;
    return a.count < b.count;
  });
  static thread_local PMArena arena;
  // Reuse the pool across calls: nodes are fully overwritten before use,
  // so only grow the vector (never re-zero it per call).
  const size_t needPool = (size_t)mb * 2 * (size_t)numsymbols + 4;
  if (arena.pool.size() < needPool) arena.pool.resize(needPool);
  arena.next = 0;
  arena.lists.assign(mb, {0, 0});
  int32_t node0 = (int32_t)arena.next++;
  int32_t node1 = (int32_t)arena.next++;
  arena.pool[node0].weight = leaves[0].weight;
  arena.pool[node0].count = 1;
  arena.pool[node0].tail = -1;
  arena.pool[node1].weight = leaves[1].weight;
  arena.pool[node1].count = 2;
  arena.pool[node1].tail = -1;
  for (int i = 0; i < mb; i++) {
    arena.lists[i][0] = node0;
    arena.lists[i][1] = node1;
  }
  const int runs = 2 * numsymbols - 4;
  for (int i = 0; i < runs - 1; i++) PMBoundary(arena, leaves, numsymbols, mb - 1);
  // BoundaryPMFinal.
  {
    int index = mb - 1;
    int lastcount = arena.pool[arena.lists[index][1]].count;
    size_t sum = arena.pool[arena.lists[index - 1][0]].weight + arena.pool[arena.lists[index - 1][1]].weight;
    if (lastcount < numsymbols && sum > leaves[lastcount].weight) {
      int32_t newIdx = (int32_t)arena.next;
      int32_t oldTail = arena.pool[arena.lists[index][1]].tail;
      arena.lists[index][1] = newIdx;
      arena.pool[newIdx].weight = 0;
      arena.pool[newIdx].count = lastcount + 1;
      arena.pool[newIdx].tail = oldTail;
    } else {
      arena.pool[arena.lists[index][1]].tail = arena.lists[index - 1][1];
    }
  }
  // Extract bit lengths from the last chain of the last list.
  int counts[16] = {0};
  unsigned end = 16;
  unsigned ptr = 15;
  unsigned value = 1;
  {
    std::vector<int> chainCounts;
    for (int32_t node = arena.lists[mb - 1][1]; node >= 0; node = arena.pool[node].tail) {
      chainCounts.push_back(arena.pool[node].count);
    }
    // counts[] holds the chain's counts from the deepest level up.
    int k = 0;
    for (int i = (int)chainCounts.size() - 1; i >= 0; i--) counts[--end] = chainCounts[k++];
    (void)k;
  }
  int val = counts[15];
  while (ptr >= end) {
    for (; val > counts[ptr - 1]; val--) {
      lens[leaves[val - 1].count] = (uint8_t)value;
    }
    ptr--;
    value++;
  }
  return lens;
}

// Dispatcher: package-merge when the opts flag asks for it (set per
// DeflateOptimalNative call), else the two-queue + overflow fix.
static bool g_usePackageMerge = false;
static std::vector<uint8_t> HuffmanLengths(const std::vector<uint32_t>& freq, int maxBits) {
  if (g_usePackageMerge) return HuffmanLengthsPM(freq, maxBits);
  return HuffmanLengthsTQ(freq, maxBits);
}

// Canonical Huffman codes for `lens`.
static void CanonicalCodes(const std::vector<uint8_t>& lens, std::vector<uint32_t>& codes) {
  int maxBits = 1;
  for (uint8_t l : lens) if (l > maxBits) maxBits = l;
  std::vector<int32_t> blCount(maxBits + 1, 0);
  for (uint8_t l : lens) if (l > 0) blCount[l]++;
  std::vector<int32_t> nextCode(maxBits + 1, 0);
  int32_t code = 0;
  for (int bits = 1; bits <= maxBits; bits++) {
    code = (code + blCount[bits - 1]) << 1;
    nextCode[bits] = code;
  }
  codes.assign(lens.size(), 0);
  for (size_t i = 0; i < lens.size(); i++) {
    int len = lens[i];
    if (len > 0) codes[i] = (uint32_t)nextCode[len]++;
  }
}

// ---- Bit writer (LSB-first stream; Huffman codes go MSB-first) ----
struct BitWriter {
  std::vector<uint8_t> buf;
  uint64_t bitbuf = 0;
  int bitcnt = 0; // bits currently in bitbuf (low bits are next to emit)
  void PutBits(uint32_t value, int len) {
    if (len == 0) return;
    bitbuf |= (uint64_t)(value & (len == 32 ? 0xffffffffu : ((1u << len) - 1u))) << bitcnt;
    bitcnt += len;
    while (bitcnt >= 8) {
      buf.push_back((uint8_t)(bitbuf & 0xff));
      bitbuf >>= 8;
      bitcnt -= 8;
    }
  }
  static uint32_t ReverseBits(uint32_t code, int len) {
    uint32_t r = 0;
    for (int i = 0; i < len; i++) {
      r = (r << 1) | (code & 1u);
      code >>= 1;
    }
    return r;
  }
  // Write a Huffman `code` of `len` bits, most-significant bit first.
  void WriteCode(uint32_t code, int len) {
    if (len == 0) return;
    PutBits(ReverseBits(code, len), len);
  }
  void AlignByte() {
    if (bitcnt > 0) {
      buf.push_back((uint8_t)(bitbuf & 0xff));
      bitbuf = 0;
      bitcnt = 0;
    }
  }
  void PutBytes(const uint8_t* data, size_t n) {
    AlignByte();
    buf.insert(buf.end(), data, data + n);
  }
};

// ---- LZ77 hash-chain match finder (sublen milestones) ----
static const int kMilPerPos = 6;

struct Matches {
  std::vector<uint16_t> milLen;
  std::vector<uint16_t> milDist;
  std::vector<uint8_t> nMil;
};

struct Opts {
  int maxChain = 1024;
  int goodLen = 258;
  int iterations = 15;
  int splitDepth = 5;
  int minSplit = 1024;
  int hashBytes = 3;
  int breakLen = 0;
  int hashBits = 21;
  bool reparse = true;
  int maxBlocks = 30;
  bool packageMerge = false;
  bool perturb = false;
  bool entropyModel = false;
  bool head2 = false;
  /** V6: prev/prev2 as 32 KiB ring buffers (position & 32767) instead of
      n-sized arrays. Links are only followed while dist <= 32768, and a
      slot can only be overwritten by a position >= 32768 later, so every
      followed link is exact. */
  bool ringPrev = false;
  /** V6: per-block IterateParse iterations after splitting (0 = off,
      ReparseBlocks path is used instead). */
  int perBlockIter = 0;
  /** V6: adjacent-block optimization merge after SplitBlocks. */
  bool mergeBlocks = false;
  /** V6: mix 0.5*last model freqs into per-block iteration models. */
  bool perBlockMix = false;
  /** V6: one perturbed retry inside per-block iteration after a stall. */
  bool perBlockPerturb = false;
  /** V7: binary-tree (BT3) match finder instead of the hash-chain walk.
      Positions sharing a 3-byte hash live in a binary tree ordered by
      suffix; a descent visits O(log n) nodes instead of up to maxChain
      chain links. The DP sees the same milestone layout as the chain
      finder (see BuildMilestones). */
  bool bt3 = false;
  /** V7: add run-aware split candidates (starts/ends of len >= 32
      matches) to SplitBlocks' candidate grid. */
  bool runAwareSplit = false;
  /** V8: root-inserting BT3 (Bt3Zip) match finder instead of the
      leaf-inserting V7 BT3 or the hash-chain walk. Every position is
      inserted as the new root; the descent splits the old tree. */
  bool bt3root = false;
  /** V8: in the root-inserting BT3 descent, break at the first node
      with dist > 32768 instead of continuing past it (Thunder's
      literal spec; the default continues, since a suffix BST is
      ordered by suffix, not recency). */
  bool bt3StopDist = false;
  /** V8: bytes per pixel of the filtered stream (for the dual-stride
      bpp probe in the root-inserting BT3 finder). */
  int bpp = 4;
  /** V8: descent step cap in the root-inserting BT3 finder (48). */
  int bt3Steps = 48;
  /** V9: Hybrid BT4+HC3+streak finder instead of chain/BT3 (see
      FindMatchesHybrid). */
  bool hybrid = false;
  /** V9: HC3 recency-first 3-byte chain walk cap (16). */
  int hc3Steps = 16;
  /** V9: HC3 hash bits (17). */
  int hc3Bits = 17;
  /** V9: BT4 root-inserting 4-byte BST descent step cap (96). */
  int bt4Steps = 96;
  /** V9: BT4 hash bits (17). */
  int bt4Bits = 17;
  /** V9: 258-streak fast path skips HC3/BT4 descent inside runs. */
  bool hybridStreak = true;
  /** V8: which cost-model seed basins ComputeParse runs (bit 0 = fixed,
      bit 1 = Laplace, bit 2 = greedy-seed). Default 3 (fixed + Laplace).
      The minimum-bit parse across enabled basins is kept. */
  int basinMask = 3;
  /** V8: hill-climb polish of SplitBlocks' partition (boundary shifts,
      splits, merges) with exact block costs. Default off. */
  bool polishBlocks = false;
};

// Length of the longest common prefix of data[a..] and data[b..],
// starting at offset `start`, capped at maxLen. Compares 8 bytes at a
// time (unaligned loads via memcpy); the differing word falls back to
// a byte loop, so the result is endianness-independent.
static inline int ExtendMatch(const uint8_t* data, size_t a, size_t b, int start, int maxLen) {
  int len = start;
  while (len + 8 <= maxLen) {
    uint64_t w1, w2;
    std::memcpy(&w1, data + a + len, 8);
    std::memcpy(&w2, data + b + len, 8);
    if (w1 != w2) break;
    len += 8;
  }
  while (len < maxLen && data[a + len] == data[b + len]) len++;
  return len;
}

static Matches FindMatches(const uint8_t* data, size_t n, const Opts& o) {
  const int hashSize = 1 << o.hashBits;
  const int hashMask = hashSize - 1;
  auto hashAt = [&](size_t i) -> int {
    if (o.hashBytes == 4) {
      uint8_t b3 = i + 3 < n ? data[i + 3] : 0;
      return ((data[i] << 12) ^ (data[i + 1] << 8) ^ (data[i + 2] << 4) ^ b3) & hashMask;
    }
    return ((data[i] << 10) ^ (data[i + 1] << 5) ^ data[i + 2]) & hashMask;
  };
  // Ring mode (V6): prev/prev2 are 32 KiB circular buffers indexed by
  // position & 32767 instead of n-sized arrays (see Opts.ringPrev).
  const int kRingBits = 15;
  const int kRingSize = 1 << kRingBits;
  const int kRingMask = kRingSize - 1;
  const size_t prevSize = o.ringPrev ? (size_t)kRingSize : n;
  auto pidx = [&](size_t p) -> size_t { return o.ringPrev ? (p & (size_t)kRingMask) : p; };
  std::vector<int32_t> head(hashSize, -1);
  std::vector<int32_t> prev(prevSize, -1);
  // Second chain, keyed by (run-length bucket XOR hash). Only built when
  // the flag is on.
  std::vector<int32_t> head2;
  std::vector<int32_t> prev2;
  if (o.head2) {
    head2.assign(hashSize, -1);
    prev2.assign(prevSize, -1);
  }
  std::vector<uint16_t> same(n + 1, 0);
  for (size_t ii = n; ii-- > 0;) {
    size_t i = ii;
    same[i] = (i + 1 < n && data[i] == data[i + 1])
        ? (uint16_t)std::min<int>(same[i + 1] + 1, 258)
        : 1;
  }
  // Single pass (V6): walk the chain from head[h] (positions < i only),
  // then insert i. Equivalent to the old two-pass build, and required
  // for ring prev: head[h] at walk time is exactly the old prev[i].
  Matches m;
  m.milLen.assign(n * kMilPerPos, 0);
  m.milDist.assign(n * kMilPerPos, 0);
  m.nMil.assign(n, 0);
  for (size_t i = 0; i + 2 < n; i++) {
    int h = hashAt(i);
    int maxLen = (int)std::min<size_t>(258, n - i);
    int bl = 0;
    int nr = 0;
    bool hasLongest = false;
    int32_t j = head[h];
    const std::vector<int32_t>* prevPtr = &prev;
    bool onChain2 = false;
    int chain = o.maxChain;
    while (j >= 0 && chain-- > 0) {
      int dist = (int)i - (int)j;
      if (dist > 32768) break;
      if (bl > 0 && bl < maxLen && data[j + bl] != data[i + bl]) {
        // Switch to the second chain once the best match already covers
        // the whole run at this position.
        if (o.head2 && !onChain2 && bl >= same[i]) {
          j = head2[(((same[i] - 3) & 255) ^ h) & hashMask];
          prevPtr = &prev2;
          onChain2 = true;
          continue;
        }
        j = (*prevPtr)[pidx((size_t)j)];
        continue;
      }
      int len = 0;
      if (same[i] > 2 && data[j] == data[i]) {
        int s = std::min<int>(same[i], same[j]);
        if (s >= maxLen) {
          len = maxLen;
        } else {
          len = ExtendMatch(data, j, i, s, maxLen);
        }
      } else {
        len = ExtendMatch(data, j, i, 0, maxLen);
      }
      if (len >= 3 && len > bl) {
        bl = len;
        if (nr < kMilPerPos - 1) {
          m.milLen[i * kMilPerPos + nr] = (uint16_t)len;
          m.milDist[i * kMilPerPos + nr] = (uint16_t)dist;
          nr++;
        } else {
          m.milLen[i * kMilPerPos + kMilPerPos - 1] = (uint16_t)len;
          m.milDist[i * kMilPerPos + kMilPerPos - 1] = (uint16_t)dist;
          hasLongest = true;
        }
        if (len >= maxLen) break;
        if (o.breakLen > 0 && len >= o.breakLen) break;
        if (len >= o.goodLen) chain >>= 2;
      }
      // Switch to the second chain once the best match already covers
      // the whole run at this position.
      if (o.head2 && !onChain2 && bl >= same[i]) {
        j = head2[(((same[i] - 3) & 255) ^ h) & hashMask];
        prevPtr = &prev2;
        onChain2 = true;
        continue;
      }
      j = (*prevPtr)[pidx((size_t)j)];
    }
    m.nMil[i] = (uint8_t)(nr + (hasLongest ? 1 : 0));
    // Insert i (after the walk, so the chain only ever holds < i).
    prev[pidx(i)] = head[h];
    head[h] = (int32_t)i;
    if (o.head2) {
      int h2 = (((same[i] - 3) & 255) ^ h) & hashMask;
      prev2[pidx(i)] = head2[h2];
      head2[h2] = (int32_t)i;
    }
  }
  return m;
}

// ---- BT3 binary-tree match finder (V7) ----
// Same milestone output as FindMatches, but positions sharing a 3-byte
// hash live in a binary tree ordered by suffix, so a descent visits
// O(log n) nodes instead of up to maxChain chain links. Descent is
// capped (kBtSteps) for both search and insertion; when the cap is hit
// before an empty slot is found the position is simply not inserted —
// run positions are highly redundant, so skipping an insert never makes
// the output wrong, only (possibly) slightly larger. Deterministic:
// fixed step cap, fixed tie-breaking (equal suffixes go right, except a
// suffix that ends the stream, which is the shorter — hence smaller —
// one and goes left).

// Build sublen milestones from (len, dist) candidates: for each distinct
// length L (ascending), D(L) = min distance among candidates with len >= L.
// The frontier is the set of lengths where D strictly decreases when
// walking from the longest length down; the DP uses milestone r for
// lengths (prevLen, L_r] at D_r, which is exactly the smallest distance
// achieving at least that length. At most kMilPerPos entries, always
// keeping the longest and preferring the smallest distances. Returns the
// milestone count; outLen/outDist are ascending by length.
static int BuildMilestones(const int* cLen, const int* cDist, int nc,
                           uint16_t* outLen, uint16_t* outDist) {
  if (nc == 0) return 0;
  // Sort candidates by length descending, distance ascending (insertion
  // sort; nc is small and fixed).
  int idx[64];
  for (int i = 0; i < nc; i++) idx[i] = i;
  for (int i = 1; i < nc; i++) {
    int t = idx[i], j = i - 1;
    while (j >= 0 && (cLen[idx[j]] < cLen[t] ||
                      (cLen[idx[j]] == cLen[t] && cDist[idx[j]] > cDist[t]))) {
      idx[j + 1] = idx[j];
      j--;
    }
    idx[j + 1] = t;
  }
  // Frontier, in descending length order.
  int fLen[64], fDist[64], nf = 0;
  int bestD = 0x7fffffff;
  int i = 0;
  while (i < nc) {
    int L = cLen[idx[i]];
    int dmin = cDist[idx[i]];
    int j = i;
    while (j < nc && cLen[idx[j]] == L) {
      if (cDist[idx[j]] < dmin) dmin = cDist[idx[j]];
      j++;
    }
    if (dmin < bestD) {
      fLen[nf] = L;
      fDist[nf] = dmin;
      nf++;
      bestD = dmin;
    }
    i = j;
  }
  // Cap at kMilPerPos: keep the longest (f[0]) plus the smallest-distance
  // entries, then emit ascending by length.
  int keep[64];
  int nk = 0;
  if (nf <= kMilPerPos) {
    for (int k = 0; k < nf; k++) keep[nk++] = k;
  } else {
    keep[nk++] = 0;  // longest
    // Smallest distances first (f is descending length, so distances are
    // ascending along f — the tail holds the smallest distances).
    for (int k = nf - 1; nk < kMilPerPos; k--) keep[nk++] = k;
  }
  // Sort the kept indices by length ascending.
  for (int a = 1; a < nk; a++) {
    int t = keep[a], b = a - 1;
    while (b >= 0 && fLen[keep[b]] > fLen[t]) {
      keep[b + 1] = keep[b];
      b--;
    }
    keep[b + 1] = t;
  }
  for (int k = 0; k < nk; k++) {
    outLen[k] = (uint16_t)fLen[keep[k]];
    outDist[k] = (uint16_t)fDist[keep[k]];
  }
  return nk;
}

static Matches FindMatchesBT3(const uint8_t* data, size_t n, const Opts& o) {
  const int hashSize = 1 << o.hashBits;
  const int hashMask = hashSize - 1;
  auto hashAt = [&](size_t i) -> int {
    if (o.hashBytes == 4) {
      uint8_t b3 = i + 3 < n ? data[i + 3] : 0;
      return ((data[i] << 12) ^ (data[i + 1] << 8) ^ (data[i + 2] << 4) ^ b3) & hashMask;
    }
    return ((data[i] << 10) ^ (data[i + 1] << 5) ^ data[i + 2]) & hashMask;
  };
  std::vector<int32_t> head(hashSize, -1);
  // Binary-tree children per position (left = smaller suffix).
  std::vector<int32_t> left(n, -1), right(n, -1);
  std::vector<uint16_t> same(n + 1, 0);
  for (size_t ii = n; ii-- > 0;) {
    size_t i = ii;
    same[i] = (i + 1 < n && data[i] == data[i + 1])
        ? (uint16_t)std::min<int>(same[i + 1] + 1, 258)
        : 1;
  }
  const int kBtSteps = 32;
  Matches m;
  m.milLen.assign(n * kMilPerPos, 0);
  m.milDist.assign(n * kMilPerPos, 0);
  m.nMil.assign(n, 0);
  int cLen[64];
  int cDist[64];
  for (size_t i = 0; i + 2 < n; i++) {
    int h = hashAt(i);
    int maxLen = (int)std::min<size_t>(258, n - i);
    int nc = 0;
    // A run's best match is at distance 1; record it directly (the
    // descent may never visit the neighbouring position). Only valid
    // when the run continues backward (data[i-1] == data[i]): at a run
    // start the distance-1 "match" would reference a different byte.
    if (same[i] >= 3 && i > 0 && data[i - 1] == data[i]) {
      cLen[nc] = std::min<int>(same[i], maxLen);
      cDist[nc] = 1;
      nc++;
    }
    int32_t node = head[h];
    int32_t parent = -1;
    int parentDir = 0;
    int steps = 0;
    bool inserted = false;
    while (node >= 0 && steps < kBtSteps) {
      steps++;
      int len = ExtendMatch(data, (size_t)node, i, 0, maxLen);
      int dist = (int)i - (int)node;
      // DEFLATE's window is 32768: never record a match farther back
      // (the chain finder breaks the walk at the same bound). Without
      // this, distCost[D]/DIST_SYM_OF_DIST[D] are read out of bounds.
      if (len >= 3 && dist <= 32768 && nc < 64) {
        cLen[nc] = len;
        cDist[nc] = dist;
        nc++;
      }
      parent = node;
      if (len >= maxLen) {
        // Suffixes agree for maxLen bytes: the shorter suffix (the one
        // ending the stream) is smaller; otherwise go right.
        if (i + (size_t)len >= n) {
          parentDir = -1;
          node = left[node];
        } else {
          parentDir = 1;
          node = right[node];
        }
      } else if (data[i + (size_t)len] < data[(size_t)node + len]) {
        parentDir = -1;
        node = left[node];
      } else {
        parentDir = 1;
        node = right[node];
      }
      if (node < 0) {
        if (parentDir < 0) left[parent] = (int32_t)i;
        else right[parent] = (int32_t)i;
        inserted = true;
        break;
      }
    }
    if (!inserted && parent < 0) head[h] = (int32_t)i;  // empty bucket
    // (Step cap hit with no empty slot: skip the insert — bounded work.)
    int nm = BuildMilestones(cLen, cDist, nc, &m.milLen[i * kMilPerPos],
                             &m.milDist[i * kMilPerPos]);
    m.nMil[i] = (uint8_t)nm;
  }
  return m;
}

// ---- Root-inserting BT3 (Bt3Zip) match finder (V8) ----
// Fix for V7's leaf-inserting BT3: V7 only inserted a position when its
// descent reached an empty slot, capped at 32 steps, and head[h] was only
// set for an empty bucket — so the root was the OLDEST position and newer
// positions were never inserted once a bucket's tree got deep, hiding the
// entire recent 32 KiB window (measured 2.7-3.1x worse bytes).
// Here every position i becomes the new root (head[h] = i): the descent
// from the old root (up to kBtSteps = 48) both collects match candidates
// and splits the old tree along the comparison path into left[i]
// (smaller suffixes) and right[i] (larger suffixes) via ptr0/ptr1, so
// every position is inserted and the most recent positions sit at the
// top of the tree. If the step cap is hit, the unvisited remainder is
// classified once and attached to the proper side, so no position is
// ever lost. Out-of-window nodes (dist > 32768) are skipped as
// candidates but the descent continues past them by default (a suffix
// BST is ordered by suffix, not recency, so an out-of-window node can
// still have in-window descendants); bt3StopDist = 1 breaks the descent
// at the first such node instead (Thunder's literal spec), measured
// separately. Dual-stride: a direct probe of i - bpp (bpp >= 3) plus a
// secondary bpp-stride hash chain (hash of data[i], data[i+bpp],
// data[i+2*bpp], walk cap 8), so pixel-aligned matches are always in
// the milestone frontier. Deterministic: fixed step caps, fixed
// tie-breaking (same as V7's BT3).
static Matches FindMatchesBt3Root(const uint8_t* data, size_t n, const Opts& o) {
  const int hashSize = 1 << o.hashBits;
  const int hashMask = hashSize - 1;
  auto hashAt = [&](size_t i) -> int {
    if (o.hashBytes == 4) {
      uint8_t b3 = i + 3 < n ? data[i + 3] : 0;
      return ((data[i] << 12) ^ (data[i + 1] << 8) ^ (data[i + 2] << 4) ^ b3) & hashMask;
    }
    return ((data[i] << 10) ^ (data[i + 1] << 5) ^ data[i + 2]) & hashMask;
  };
  const int bpp = o.bpp >= 1 ? o.bpp : 4;
  auto hashBppAt = [&](size_t i) -> int {
    uint8_t b1 = i + (size_t)bpp < n ? data[i + bpp] : 0;
    uint8_t b2 = i + 2 * (size_t)bpp < n ? data[i + 2 * bpp] : 0;
    return ((data[i] << 10) ^ (b1 << 5) ^ b2) & hashMask;
  };
  std::vector<int32_t> head(hashSize, -1);
  std::vector<int32_t> left(n, -1), right(n, -1);
  std::vector<int32_t> headBpp;
  std::vector<int32_t> prevBpp;
  if (bpp >= 3) {
    headBpp.assign(hashSize, -1);
    prevBpp.assign(n, -1);
  }
  std::vector<uint16_t> same(n + 1, 0);
  for (size_t ii = n; ii-- > 0;) {
    size_t i = ii;
    same[i] = (i + 1 < n && data[i] == data[i + 1])
        ? (uint16_t)std::min<int>(same[i + 1] + 1, 258)
        : 1;
  }
  const int kBtSteps = o.bt3Steps > 0 ? o.bt3Steps : 48;
  const int kBppChain = 8;
  Matches m;
  m.milLen.assign(n * kMilPerPos, 0);
  m.milDist.assign(n * kMilPerPos, 0);
  m.nMil.assign(n, 0);
  int cLen[64];
  int cDist[64];
  for (size_t i = 0; i + 2 < n; i++) {
    int h = hashAt(i);
    int maxLen = (int)std::min<size_t>(258, n - i);
    int nc = 0;
    // A run's best match is at distance 1; record it directly (the
    // descent may never visit the neighbouring position). Only valid
    // when the run continues backward (data[i-1] == data[i]): at a run
    // start the distance-1 "match" would reference a different byte.
    if (same[i] >= 3 && i > 0 && data[i - 1] == data[i]) {
      cLen[nc] = std::min<int>(same[i], maxLen);
      cDist[nc] = 1;
      nc++;
    }
    // Dual-stride direct probe: the previous pixel's bytes.
    if (bpp >= 3 && i >= (size_t)bpp) {
      int len = ExtendMatch(data, i - (size_t)bpp, i, 0, maxLen);
      if (len >= 3 && nc < 64) {
        cLen[nc] = len;
        cDist[nc] = bpp;
        nc++;
      }
    }
    // Dual-stride hash chain: positions sharing the bpp-stride 3-gram.
    if (bpp >= 3) {
      int32_t j = headBpp[hashBppAt(i)];
      int steps2 = 0;
      while (j >= 0 && steps2 < kBppChain) {
        int dist = (int)i - (int)j;
        if (dist > 32768) break;
        int len = ExtendMatch(data, (size_t)j, i, 0, maxLen);
        if (len >= 3 && nc < 64) {
          cLen[nc] = len;
          cDist[nc] = dist;
          nc++;
        }
        if (len >= maxLen) break;
        j = prevBpp[(size_t)j];
        steps2++;
      }
    }
    // Root-inserting descent + split. ptr0/ptr1 thread the nodes
    // smaller / larger than suffix i into left[i] / right[i].
    int32_t* ptr0 = &left[i];
    int32_t* ptr1 = &right[i];
    int32_t node = head[h];
    int steps = 0;
    while (node >= 0 && steps < kBtSteps) {
      int dist = (int)i - (int)node;
      if (dist > 32768) {
        if (o.bt3StopDist) break;
        // Out of window: skip as a candidate, but keep descending —
        // its subtree may hold in-window positions.
        // (No comparison is needed to descend: fall through to the
        // comparison below, which also classifies the node.)
      }
      int len = ExtendMatch(data, (size_t)node, i, 0, maxLen);
      if (len >= 3 && dist <= 32768 && nc < 64) {
        cLen[nc] = len;
        cDist[nc] = dist;
        nc++;
      }
      steps++;
      if (len >= maxLen) {
        // Suffixes agree for maxLen bytes: the shorter suffix (the one
        // ending the stream) is smaller; otherwise go right. No longer
        // match exists at this position, so stop collecting after this
        // node is attached and descended from — the split below still
        // attaches the remainder.
        if (i + (size_t)len >= n) {
          *ptr1 = node;
          ptr1 = &left[node];
          node = left[node];
        } else {
          *ptr0 = node;
          ptr0 = &right[node];
          node = right[node];
        }
        break;
      } else if (data[i + (size_t)len] < data[(size_t)node + len]) {
        *ptr1 = node;
        ptr1 = &left[node];
        node = left[node];
      } else {
        *ptr0 = node;
        ptr0 = &right[node];
        node = right[node];
      }
    }
    if (node >= 0) {
      // Descent ended early (step cap, dist stop, or maxLen): classify
      // the unvisited remainder once and attach it, so no position is
      // ever lost from the tree. Its subtree rides along intact.
      int len = ExtendMatch(data, (size_t)node, i, 0, maxLen);
      bool iSmaller;
      if (len >= maxLen) {
        iSmaller = (i + (size_t)len >= n);
      } else {
        iSmaller = data[i + (size_t)len] < data[(size_t)node + len];
      }
      if (iSmaller) {
        *ptr1 = node;
      } else {
        *ptr0 = node;
      }
    }
    *ptr0 = -1;
    *ptr1 = -1;
    head[h] = (int32_t)i;
    if (bpp >= 3) {
      int h2 = hashBppAt(i);
      prevBpp[i] = headBpp[h2];
      headBpp[h2] = (int32_t)i;
    }
    int nm = BuildMilestones(cLen, cDist, nc, &m.milLen[i * kMilPerPos],
                             &m.milDist[i * kMilPerPos]);
    m.nMil[i] = (uint8_t)nm;
  }
  return m;
}

// ---- Hybrid BT4 + HC3 + 258-streak + Prefix-Dominance finder (V9) ----
// Three sources feed one Pareto (prefix-dominance) milestone list per
// position, then BuildMilestones keeps only non-dominated (len, dist)
// pairs (dist strictly increasing with len):
//  (1) HC3: recency-first 3-byte hash chain (hc3Steps links) — guarantees
//      the closest len-3 matches are present even when the tree descent
//      never visits them (the V8 Bt3Zip failure mode: suffix-order
//      descent is recency-blind, so a short+close match hides behind a
//      long+far one). The HC3 walk is recency-ordered, so its candidates
//      are collected improving-only (first visit to a length band is the
//      closest position for it — the same rule as the chain finder).
//  (2) BT4: root-inserting 4-byte BST over the 32 KiB window
//      (bt4Steps descent steps, same split/insert as Bt3Zip). 4-byte
//      buckets are far less degenerate than 3-byte buckets on repetitive
//      screenshots, so the descent reaches long matches in O(log n)
//      steps instead of the chain's 1024-link walk. Every descent node
//      with len >= 3 is collected (first-come, per-source cap).
//  (3) 258-streak fast path + dual-stride bpp probe/chain (kept from V8):
//      a run's best match is at distance 1; when the run continues
//      (same[i] >= 3 and same[i-1] >= 3, or same[i-bpp] >= 3) the
//      run candidate dominates and the HC3/BT4 descent is skipped for
//      this position (insertion still happens, so later positions keep
//      the run in every structure). hybridStreak = 0 disables the skip.
// Deterministic: fixed step caps, fixed tie-breaking (same as Bt3Zip).
static Matches FindMatchesHybrid(const uint8_t* data, size_t n, const Opts& o) {
  const int hashMask3 = (1 << o.hc3Bits) - 1;
  const int hashSize4 = 1 << o.bt4Bits;
  const int hashMask4 = hashSize4 - 1;
  auto hash3At = [&](size_t i) -> int {
    return ((data[i] << 10) ^ (data[i + 1] << 5) ^ data[i + 2]) & hashMask3;
  };
  auto hash4At = [&](size_t i) -> int {
    uint8_t b3 = i + 3 < n ? data[i + 3] : 0;
    return ((data[i] << 12) ^ (data[i + 1] << 8) ^ (data[i + 2] << 4) ^ b3) & hashMask4;
  };
  const int bpp = o.bpp >= 1 ? o.bpp : 4;
  auto hashBppAt = [&](size_t i) -> int {
    uint8_t b1 = i + (size_t)bpp < n ? data[i + bpp] : 0;
    uint8_t b2 = i + 2 * (size_t)bpp < n ? data[i + 2 * bpp] : 0;
    return ((data[i] << 10) ^ (b1 << 5) ^ b2) & hashMask3;
  };
  const int kRingBits = 15;
  const int kRingSize = 1 << kRingBits;
  const int kRingMask = kRingSize - 1;
  auto pidx = [&](size_t p) -> size_t { return o.ringPrev ? (p & (size_t)kRingMask) : p; };
  const size_t prevSize = o.ringPrev ? (size_t)kRingSize : n;
  std::vector<int32_t> head3(1 << o.hc3Bits, -1);
  std::vector<int32_t> prev3(prevSize, -1);
  std::vector<int32_t> head4(hashSize4, -1);
  std::vector<int32_t> left(n, -1), right(n, -1);
  std::vector<int32_t> head2;
  std::vector<int32_t> prev2;
  if (o.head2) {
    head2.assign(1 << o.hashBits, -1);
    prev2.assign(prevSize, -1);
  }
  std::vector<int32_t> headBpp;
  std::vector<int32_t> prevBpp;
  if (bpp >= 3) {
    headBpp.assign(1 << o.hc3Bits, -1);
    prevBpp.assign(prevSize, -1);
  }
  std::vector<uint16_t> same(n + 1, 0);
  for (size_t ii = n; ii-- > 0;) {
    size_t i = ii;
    same[i] = (i + 1 < n && data[i] == data[i + 1])
        ? (uint16_t)std::min<int>(same[i + 1] + 1, 258)
        : 1;
  }
  const int kHc3Steps = o.hc3Steps > 0 ? o.hc3Steps : 16;
  const int kBt4Steps = o.bt4Steps > 0 ? o.bt4Steps : 96;
  const int kBppChain = 8;
  const int kBt4Cap = 48;   // per-source candidate caps (total <= 82)
  const int kHc3Cap = 24;
  Matches m;
  m.milLen.assign(n * kMilPerPos, 0);
  m.milDist.assign(n * kMilPerPos, 0);
  m.nMil.assign(n, 0);
  int cLen[64];
  int cDist[64];
  for (size_t i = 0; i + 2 < n; i++) {
    int maxLen = (int)std::min<size_t>(258, n - i);
    int nc = 0;
    // A run's best match is at distance 1; record it directly (only
    // valid when the run continues backward: at a run start the
    // distance-1 "match" would reference a different byte).
    const bool inRun = same[i] >= 3 && i > 0 && data[i - 1] == data[i];
    if (inRun) {
      cLen[nc] = std::min<int>(same[i], maxLen);
      cDist[nc] = 1;
      nc++;
    }
    // 258-streak fast path: inside a continuing run the dist-1 match
    // dominates, so skip the HC3/BT4 descent for this position.
    const bool streakSkip =
        o.hybridStreak && same[i] >= 3 &&
        ((i > 0 && same[i - 1] >= 3) ||
         (bpp >= 3 && i >= (size_t)bpp && same[i - (size_t)bpp] >= 3));
    if (!streakSkip) {
      // Dual-stride direct probe: the previous pixel's bytes.
      if (bpp >= 3 && i >= (size_t)bpp) {
        int len = ExtendMatch(data, i - (size_t)bpp, i, 0, maxLen);
        if (len >= 3 && nc < 64) {
          cLen[nc] = len;
          cDist[nc] = bpp;
          nc++;
        }
      }
      // Dual-stride hash chain: positions sharing the bpp-stride 3-gram.
      if (bpp >= 3) {
        int32_t j = headBpp[hashBppAt(i)];
        int steps2 = 0;
        while (j >= 0 && steps2 < kBppChain) {
          int dist = (int)i - (int)j;
          if (dist > 32768) break;
          int len = ExtendMatch(data, (size_t)j, i, 0, maxLen);
          if (len >= 3 && nc < 64) {
            cLen[nc] = len;
            cDist[nc] = dist;
            nc++;
          }
          if (len >= maxLen) break;
          j = prevBpp[pidx((size_t)j)];
          steps2++;
        }
      }
      // HC3: recency-first 3-byte chain, improving-only (the walk is
      // recency-ordered, so the first visit to a length band is the
      // closest position for it).
      {
        int32_t j = head3[hash3At(i)];
        int steps3 = 0;
        int bl3 = 0;
        int nHc3 = 0;
        while (j >= 0 && steps3 < kHc3Steps && nHc3 < kHc3Cap) {
          int dist = (int)i - (int)j;
          if (dist > 32768) break;
          int len = ExtendMatch(data, (size_t)j, i, 0, maxLen);
          if (len >= 3 && len > bl3 && nc < 64) {
            cLen[nc] = len;
            cDist[nc] = dist;
            nc++;
            nHc3++;
            bl3 = len;
          }
          if (len >= maxLen) break;
          j = prev3[pidx((size_t)j)];
          steps3++;
        }
      }
    }
    // BT4: root-inserting descent + split (same split as Bt3Zip, but
    // keyed on the 4-byte hash). Every descent node with len >= 3 is
    // collected, first-come, up to the per-source cap. The descent
    // ALWAYS runs: it is the insertion (split), so skipping it would
    // drop the old tree. Inside a streak the step cap is 8 — the run
    // candidate already dominates, and the short descent still sees the
    // most recent nodes while keeping the tree valid.
    {
      const int stepsCap = streakSkip ? 8 : kBt4Steps;
      int32_t* ptr0 = &left[i];
      int32_t* ptr1 = &right[i];
      int32_t node = head4[hash4At(i)];
      int steps = 0;
      int nBt4 = 0;
      while (node >= 0 && steps < stepsCap) {
        int dist = (int)i - (int)node;
        int len = ExtendMatch(data, (size_t)node, i, 0, maxLen);
        if (len >= 3 && dist <= 32768 && nBt4 < kBt4Cap && nc < 64) {
          cLen[nc] = len;
          cDist[nc] = dist;
          nc++;
          nBt4++;
        }
        steps++;
        if (len >= maxLen) {
          if (i + (size_t)len >= n) {
            *ptr1 = node;
            ptr1 = &left[node];
            node = left[node];
          } else {
            *ptr0 = node;
            ptr0 = &right[node];
            node = right[node];
          }
          break;
        } else if (data[i + (size_t)len] < data[(size_t)node + len]) {
          *ptr1 = node;
          ptr1 = &left[node];
          node = left[node];
        } else {
          *ptr0 = node;
          ptr0 = &right[node];
          node = right[node];
        }
      }
      if (node >= 0) {
        int len = ExtendMatch(data, (size_t)node, i, 0, maxLen);
        bool iSmaller;
        if (len >= maxLen) {
          iSmaller = (i + (size_t)len >= n);
        } else {
          iSmaller = data[i + (size_t)len] < data[(size_t)node + len];
        }
        if (iSmaller) {
          *ptr1 = node;
        } else {
          *ptr0 = node;
        }
      }
      *ptr0 = -1;
      *ptr1 = -1;
      head4[hash4At(i)] = (int32_t)i;
    }
    // Second chain (head2): once the best collected match already
    // covers the whole run at this position, positions sharing the
    // run-length bucket may hold longer matches the other sources
    // missed. Same rule as the chain finder. Skipped inside a streak
    // (the run candidate dominates there).
    if (!streakSkip && o.head2) {
      int bl = 0;
      for (int k = 0; k < nc; k++) if (cLen[k] > bl) bl = cLen[k];
      if (bl >= same[i]) {
        int h2 = (((same[i] - 3) & 255) ^ hash3At(i)) & hashMask3;
        int32_t j = head2[h2];
        int steps2 = 0;
        while (j >= 0 && steps2 < 32) {
          int dist = (int)i - (int)j;
          if (dist > 32768) break;
          int len = ExtendMatch(data, (size_t)j, i, 0, maxLen);
          if (len >= 3 && len > bl && nc < 64) {
            cLen[nc] = len;
            cDist[nc] = dist;
            nc++;
            bl = len;
          }
          if (len >= maxLen) break;
          j = prev2[pidx((size_t)j)];
          steps2++;
        }
      }
    }
    // Insert i into every structure (after the search, so each holds
    // positions < i only).
    {
      int h3 = hash3At(i);
      prev3[pidx(i)] = head3[h3];
      head3[h3] = (int32_t)i;
    }
    if (o.head2) {
      int h2 = (((same[i] - 3) & 255) ^ hash3At(i)) & hashMask3;
      prev2[pidx(i)] = head2[h2];
      head2[h2] = (int32_t)i;
    }
    if (bpp >= 3) {
      int h2 = hashBppAt(i);
      prevBpp[pidx(i)] = headBpp[h2];
      headBpp[h2] = (int32_t)i;
    }
    // BT4 insertion happens inside the descent above (head4 set there);
    // the descent always runs, so every position is inserted.
    int nm = BuildMilestones(cLen, cDist, nc, &m.milLen[i * kMilPerPos],
                             &m.milDist[i * kMilPerPos]);
    m.nMil[i] = (uint8_t)nm;
  }
  return m;
}

// ---- Cost model ----
struct CostModel {
  int32_t litCost[256];
  int32_t lenSymBits[29];
  int32_t distCost[32769];
};

static CostModel CostModelFromLengths(const std::vector<uint8_t>& litLens,
                                      const std::vector<uint8_t>& distLens) {
  CostModel cm;
  for (int i = 0; i < 256; i++) cm.litCost[i] = litLens[i] > 0 ? litLens[i] : 12;
  for (int s = 0; s < 29; s++) {
    int lb = litLens[257 + s] > 0 ? litLens[257 + s] : 12;
    cm.lenSymBits[s] = lb + kLenExtra[s];
  }
  for (int d = 1; d <= 32768; d++) {
    int s = kDistSymOfDist[d];
    int db = distLens[s] > 0 ? distLens[s] : 12;
    cm.distCost[d] = db + kDistExtra[s];
  }
  cm.distCost[0] = 0;
  return cm;
}

// Fractional-bit cost model, scaled by 16: DP costs are in 1/16-bit
// units. Smoothing (+1 per symbol) keeps unseen symbols finite.
// The final parse is still scored by exact integer Huffman bits
// (ExactParseBits), so this only changes which parse the DP prefers.
static const int kCostScale = 16;
static CostModel CostModelFromEntropy(const std::vector<uint32_t>& litFreq,
                                      const std::vector<uint32_t>& distFreq) {
  CostModel cm;
  uint64_t litTotal = 0;
  for (int i = 0; i < 286; i++) litTotal += litFreq[i];
  const double log2tot = std::log2((double)litTotal + 286.0);
  auto entCost = [&](uint32_t f) -> int32_t {
    double c = log2tot - std::log2((double)f + 1.0);
    if (c < 0) c = 0;
    return (int32_t)std::llround(c * kCostScale);
  };
  for (int i = 0; i < 256; i++) cm.litCost[i] = entCost(litFreq[i]);
  for (int s = 0; s < 29; s++)
    cm.lenSymBits[s] = entCost(litFreq[257 + s]) + kLenExtra[s] * kCostScale;
  uint64_t distTotal = 0;
  for (int i = 0; i < 30; i++) distTotal += distFreq[i];
  const double log2dtot = std::log2((double)distTotal + 30.0);
  auto entDist = [&](uint32_t f) -> int32_t {
    double c = log2dtot - std::log2((double)f + 1.0);
    if (c < 0) c = 0;
    return (int32_t)std::llround(c * kCostScale);
  };
  for (int d = 1; d <= 32768; d++) {
    int s = kDistSymOfDist[d];
    cm.distCost[d] = entDist(distFreq[s]) + kDistExtra[s] * kCostScale;
  }
  cm.distCost[0] = 0;
  return cm;
}

static CostModel FixedCostModel() {
  std::vector<uint8_t> distLens(30, 5);
  std::vector<uint8_t> litLens(kFixedLitLen, kFixedLitLen + 288);
  return CostModelFromLengths(litLens, distLens);
}

// Second basin seed: literal costs from Laplace-smoothed raw byte
// frequencies, length symbols rare (all count 1), distances flat 5 bits.
// Measured (2026-11-27): this seed's iteration converges to a much better
// local optimum than the fixed seed on rich/alpha streams (i006 -9,652 B,
// i003 -2,878 B with full block-cost accounting; worse on i004 +2,122 B,
// ~neutral elsewhere), so both basins are run and the minimum kept.
static CostModel LaplaceCostModel(const uint8_t* data, size_t n) {
  std::vector<uint32_t> counts(256, 0);
  for (size_t i = 0; i < n; i++) counts[data[i]]++;
  std::vector<uint32_t> lf(286, 0);
  for (int i = 0; i < 256; i++) lf[i] = counts[i] + 1;
  lf[256] = 1;
  for (int s = 0; s < 29; s++) lf[257 + s] = 1;
  std::vector<uint8_t> distLens(30, 5);
  return CostModelFromLengths(HuffmanLengths(lf, 15), distLens);
}

// Third basin seed (V8): literal/length/distance costs from a single
// longest-match greedy pass over the milestones. Unlike the fixed and
// Laplace seeds (which know nothing about the match structure), this one
// carries the actual match-length and distance distribution, so its
// iteration can converge to a different local optimum. Frequencies are
// floored at 1 (as in Laplace) so no symbol is priced as impossible.
// A single linear pass, far cheaper than a DP pass.
static CostModel GreedyCostModel(const uint8_t* data, size_t n, const Matches& m) {
  std::vector<uint32_t> lf(286, 0);
  std::vector<uint32_t> df(30, 0);
  size_t i = 0;
  while (i < n) {
    const int nr = m.nMil[i];
    int L = 0;
    int D = 0;
    if (nr > 0) {
      L = m.milLen[i * kMilPerPos + nr - 1];
      D = m.milDist[i * kMilPerPos + nr - 1];
      if (L > (int)(n - i)) L = (int)(n - i);
    }
    if (L >= 3) {
      lf[257 + kLenSymOfLen[L]]++;
      df[kDistSymOfDist[D]]++;
      i += (size_t)L;
    } else {
      lf[data[i]]++;
      i++;
    }
  }
  lf[256]++;
  for (int s = 0; s < 286; s++) if (lf[s] == 0) lf[s] = 1;
  for (int s = 0; s < 30; s++) if (df[s] == 0) df[s] = 1;
  return CostModelFromLengths(HuffmanLengths(lf, 15), HuffmanLengths(df, 15));
}

// ---- DP shortest-path parser ----
struct Parse {
  std::vector<int16_t> lit; // literal byte (0..255) or -1 for a match
  std::vector<uint16_t> len;
  std::vector<uint16_t> dist;
  int count = 0;
  int bits = 0;
};

static Parse DpParseRange(const uint8_t* data, const Matches& m, const CostModel& model,
                          size_t bs, size_t be) {
  const int n = (int)(be - bs);
  const int32_t kInf = 0x3f3f3f3f;
  std::vector<int32_t> cost(n + 1, kInf);
  std::vector<int32_t> from(n + 1, 0);
  std::vector<uint16_t> chLen(n + 1, 0);
  std::vector<uint16_t> chDist(n + 1, 0);
  cost[0] = 0;
  for (size_t ii = bs; ii < be; ii++) {
    const int k = (int)(ii - bs);
    const int32_t ci = cost[k];
    const int32_t cl = ci + model.litCost[data[ii]];
    if (cl < cost[k + 1]) {
      cost[k + 1] = cl;
      from[k + 1] = k;
      chLen[k + 1] = 1;
      chDist[k + 1] = 0;
    }
    const int nr = m.nMil[ii];
    int prevLen = 0;
    for (int r = 0; r < nr; r++) {
      int L = m.milLen[ii * kMilPerPos + r];
      const int D = m.milDist[ii * kMilPerPos + r];
      if (L > (int)(be - ii)) L = (int)(be - ii);
      if (L <= prevLen) {
        prevLen = m.milLen[ii * kMilPerPos + r];
        continue;
      }
      const int32_t base = ci + model.distCost[D];
      const int first = prevLen + 1;
      // A match shorter than 3 bytes is not encodable (same class as the
      // len-2 symbol bug fixed below): the literal edge already covers
      // the k+1 step, so never relax a length-1/2 "match" here. Without
      // this guard a cheap small-distance milestone (e.g. BT3's distance-1
      // run candidate) can win the k+1 step and the emitter writes it as
      // length 3, corrupting the stream (Adler mismatch on inflate).
      if (first >= 3 && first < L) {
        const int32_t cc = base + model.lenSymBits[kLenSymOfLen[first]];
        const int j = k + first;
        if (cc < cost[j]) {
          cost[j] = cc;
          from[j] = k;
          chLen[j] = (uint16_t)first;
          chDist[j] = (uint16_t)D;
        }
      }
      const int symLo = kLenSymOfLen[prevLen + 1];
      const int symHi = kLenSymOfLen[L];
      for (int s = symLo; s <= symHi; s++) {
        const int lo = kLenBase[s];
        const int hi = kLenBase[s] + ((1 << kLenExtra[s]) - 1);
        const int l = L < hi ? L : hi;
        if (l <= prevLen) continue;
        // A match shorter than 3 bytes is not encodable in DEFLATE: near
        // a block end the clamped L can be 1 or 2, and relaxing it would
        // record a length-2 "match" that the emitter writes as length 3,
        // corrupting the stream (found 2026-11-27 on i006 ms-fwd-4).
        // The literal edge already covers the k+1 step.
        if (l < 3) continue;
        const int32_t cc = base + model.lenSymBits[s];
        const int j = k + l;
        if (cc < cost[j]) {
          cost[j] = cc;
          from[j] = k;
          chLen[j] = (uint16_t)l;
          chDist[j] = (uint16_t)D;
        }
        if (lo > prevLen && lo < l) {
          const int j2 = k + lo;
          if (cc < cost[j2]) {
            cost[j2] = cc;
            from[j2] = k;
            chLen[j2] = (uint16_t)lo;
            chDist[j2] = (uint16_t)D;
          }
        }
      }
      prevLen = m.milLen[ii * kMilPerPos + r];
    }
  }
  Parse p;
  p.lit.resize(n);
  p.len.resize(n);
  p.dist.resize(n);
  int count = 0;
  int j = n;
  while (j > 0) {
    const int i = from[j];
    const int l = chLen[j];
    const int d = chDist[j];
    if (l == 1) {
      p.lit[count] = (int16_t)data[bs + i];
      p.len[count] = 0;
      p.dist[count] = 0;
    } else {
      p.lit[count] = -1;
      p.len[count] = (uint16_t)l;
      p.dist[count] = (uint16_t)d;
    }
    count++;
    j = i;
  }
  for (int a = 0, b = count - 1; a < b; a++, b--) {
    std::swap(p.lit[a], p.lit[b]);
    std::swap(p.len[a], p.len[b]);
    std::swap(p.dist[a], p.dist[b]);
  }
  p.lit.resize(count);
  p.len.resize(count);
  p.dist.resize(count);
  p.count = count;
  p.bits = cost[n];
  return p;
}

struct Freqs {
  std::vector<uint32_t> litFreq;
  std::vector<uint32_t> distFreq;
  int extraBits = 0;
  int byteLen = 0;
};

static Freqs RangeFreqs(const Parse& p, int s, int e) {
  Freqs f;
  f.litFreq.assign(286, 0);
  f.distFreq.assign(30, 0);
  for (int i = s; i < e; i++) {
    if (p.lit[i] >= 0) {
      f.litFreq[p.lit[i]]++;
      f.byteLen++;
    } else {
      f.litFreq[257 + kLenSymOfLen[p.len[i]]]++;
      f.distFreq[kDistSymOfDist[p.dist[i]]]++;
      f.extraBits += kLenExtra[kLenSymOfLen[p.len[i]]] + kDistExtra[kDistSymOfDist[p.dist[i]]];
      f.byteLen += p.len[i];
    }
  }
  f.litFreq[256]++;
  return f;
}

// ---- Dynamic Huffman block header ----
static void RleCodeLengths(const std::vector<uint8_t>& lens,
                           std::vector<int>& syms, std::vector<int>& extras) {
  size_t i = 0;
  while (i < lens.size()) {
    const int v = lens[i];
    if (v == 0) {
      size_t run = 1;
      while (i + run < lens.size() && lens[i + run] == 0) run++;
      size_t r = run;
      while (r >= 11) {
        size_t take = std::min(r, (size_t)138);
        syms.push_back(18);
        extras.push_back((int)take - 11);
        r -= take;
      }
      if (r >= 3) {
        syms.push_back(17);
        extras.push_back((int)r - 3);
        r = 0;
      }
      while (r-- > 0) {
        syms.push_back(0);
        extras.push_back(0);
      }
      i += run;
    } else {
      syms.push_back(v);
      extras.push_back(0);
      size_t run = 1;
      while (i + run < lens.size() && lens[i + run] == v) run++;
      size_t r = run - 1;
      while (r >= 3) {
        size_t take = std::min(r, (size_t)6);
        syms.push_back(16);
        extras.push_back((int)take - 3);
        r -= take;
      }
      while (r-- > 0) {
        syms.push_back(v);
        extras.push_back(0);
      }
      i += run;
    }
  }
}

static const int kClOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
static int ClExtraBits(int s) {
  if (s == 16) return 2;
  if (s == 17) return 3;
  if (s == 18) return 7;
  return 0;
}

struct DynHeader {
  int bits = 0;
  int hlit = 257;
  int hdist = 1;
  int hclen = 4;
  std::vector<uint8_t> clLens;
  std::vector<int> rleSyms;
  std::vector<int> rleExtras;
};

static DynHeader DynamicHeader(const std::vector<uint8_t>& litLens,
                               const std::vector<uint8_t>& distLens) {
  DynHeader h;
  h.hlit = 257;
  for (int i = 285; i >= 257; i--) if (litLens[i] > 0) { h.hlit = i + 1; break; }
  h.hdist = 1;
  for (int i = 29; i >= 1; i--) if (distLens[i] > 0) { h.hdist = i + 1; break; }
  std::vector<uint8_t> seq(h.hlit + h.hdist, 0);
  for (int i = 0; i < h.hlit; i++) seq[i] = litLens[i];
  for (int i = 0; i < h.hdist; i++) seq[h.hlit + i] = distLens[i];
  int seqLen = (int)seq.size();
  while (seqLen > 258 && seq[seqLen - 1] == 0) seqLen--;
  seq.resize(seqLen);
  RleCodeLengths(seq, h.rleSyms, h.rleExtras);
  std::vector<uint32_t> clFreq(19, 0);
  for (int s : h.rleSyms) clFreq[s]++;
  h.clLens = HuffmanLengths(clFreq, 7);
  h.hclen = 4;
  for (int i = 18; i >= 4; i--) {
    if (h.clLens[kClOrder[i]] > 0) { h.hclen = i + 1; break; }
  }
  int bits = 14 + 3 * h.hclen;
  for (size_t k = 0; k < h.rleSyms.size(); k++) {
    bits += h.clLens[h.rleSyms[k]] + ClExtraBits(h.rleSyms[k]);
  }
  h.bits = bits;
  return h;
}

static int StoredBitsFor(int n) {
  int chunks = std::max(1, (n + 65534) / 65535);
  return chunks * (3 + 7 + 32) + 8 * n;
}

struct BlockCost {
  int dynamic = 0;
  int fixed = 0;
  int stored = 0;
  std::vector<uint8_t> litLens;
  std::vector<uint8_t> distLens;
};

static BlockCost BlockCosts(const Parse& p, int s, int e) {
  Freqs f = RangeFreqs(p, s, e);
  BlockCost bc;
  bc.litLens = HuffmanLengths(f.litFreq, 15);
  bc.distLens = HuffmanLengths(f.distFreq, 15);
  bool hasDist = false;
  for (int i = 0; i < 30; i++) if (f.distFreq[i] > 0) hasDist = true;
  if (!hasDist) {
    bc.distLens.assign(30, 0);
    bc.distLens[0] = 1;
  }
  DynHeader header = DynamicHeader(bc.litLens, bc.distLens);
  int dataBits = bc.litLens[256] + f.extraBits;
  for (int i = 0; i < 286; i++) if (f.litFreq[i] > 0) dataBits += (int)f.litFreq[i] * bc.litLens[i];
  for (int i = 0; i < 30; i++) if (f.distFreq[i] > 0) dataBits += (int)f.distFreq[i] * bc.distLens[i];
  bc.dynamic = 3 + header.bits + dataBits;
  int fixedBits = kFixedLitLen[256] + f.extraBits;
  for (int i = 0; i < 286; i++) if (f.litFreq[i] > 0) fixedBits += (int)f.litFreq[i] * kFixedLitLen[i];
  for (int i = 0; i < 30; i++) if (f.distFreq[i] > 0) fixedBits += (int)f.distFreq[i] * 5;
  bc.fixed = 3 + fixedBits;
  bc.stored = StoredBitsFor(f.byteLen);
  return bc;
}

static int ExactParseBits(const Parse& p) {
  BlockCost bc = BlockCosts(p, 0, p.count);
  return std::min(bc.dynamic, std::min(bc.fixed, bc.stored));
}

static int ExactTotalBits(const Parse& p, const std::vector<std::pair<int, int>>& blocks) {
  int bits = 48;
  for (auto& b : blocks) {
    BlockCost bc = BlockCosts(p, b.first, b.second);
    bits += std::min(bc.dynamic, std::min(bc.fixed, bc.stored));
  }
  return bits;
}

// ---- Block splitting ----
// Block costs from precomputed frequencies (exact: Huffman lengths +
// dynamic header + data bits, min over dynamic/fixed/stored).
static int BlockCostsFromFreqs(const Freqs& f, BlockCost* outBc) {
  BlockCost bc;
  bc.litLens = HuffmanLengths(f.litFreq, 15);
  bc.distLens = HuffmanLengths(f.distFreq, 15);
  bool hasDist = false;
  for (int i = 0; i < 30; i++) if (f.distFreq[i] > 0) hasDist = true;
  if (!hasDist) {
    bc.distLens.assign(30, 0);
    bc.distLens[0] = 1;
  }
  DynHeader header = DynamicHeader(bc.litLens, bc.distLens);
  int dataBits = bc.litLens[256] + f.extraBits;
  for (int i = 0; i < 286; i++) if (f.litFreq[i] > 0) dataBits += (int)f.litFreq[i] * bc.litLens[i];
  for (int i = 0; i < 30; i++) if (f.distFreq[i] > 0) dataBits += (int)f.distFreq[i] * bc.distLens[i];
  bc.dynamic = 3 + header.bits + dataBits;
  int fixedBits = kFixedLitLen[256] + f.extraBits;
  for (int i = 0; i < 286; i++) if (f.litFreq[i] > 0) fixedBits += (int)f.litFreq[i] * kFixedLitLen[i];
  for (int i = 0; i < 30; i++) if (f.distFreq[i] > 0) fixedBits += (int)f.distFreq[i] * 5;
  bc.fixed = 3 + fixedBits;
  bc.stored = StoredBitsFor(f.byteLen);
  int best = std::min(bc.dynamic, std::min(bc.fixed, bc.stored));
  if (outBc != nullptr) *outBc = bc;
  return best;
}

static std::vector<std::pair<int, int>> SplitBlocks(const Parse& p, int maxDepth, int minSize, int maxBlocks, bool runAware) {
  std::map<std::pair<int, int>, int> cache;
  auto costOf = [&](int s, int e) -> int {
    auto key = std::make_pair(s, e);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    int v = BlockCostsFromFreqs(RangeFreqs(p, s, e), nullptr);
    cache[key] = v;
    return v;
  };
  // Exact cost of a split of [s,e) at `mid`, from frequencies.
  auto splitCostAt = [&](const Freqs& total, const Freqs& left) -> int {
    Freqs right;
    right.litFreq.assign(286, 0);
    right.distFreq.assign(30, 0);
    for (int i = 0; i < 286; i++) right.litFreq[i] = total.litFreq[i] - left.litFreq[i];
    for (int i = 0; i < 30; i++) right.distFreq[i] = total.distFreq[i] - left.distFreq[i];
    right.extraBits = total.extraBits - left.extraBits;
    right.byteLen = total.byteLen - left.byteLen;
    return BlockCostsFromFreqs(left, nullptr) + BlockCostsFromFreqs(right, nullptr);
  };
  std::vector<std::pair<int, int>> out;
  std::function<void(int, int, int)> rec = [&](int s, int e, int depth) {
    int whole = costOf(s, e);
    if (depth == 0 || e - s < minSize * 2) {
      out.emplace_back(s, e);
      return;
    }
    // Candidate split points on a fine grid (span/64), plus the midpoint.
    // Frequencies are accumulated incrementally in one pass over [s,e), so
    // evaluating every candidate costs O(span + #cands * 316) instead of
    // O(#cands * span) RangeFreqs calls.
    const int span = e - s;
    const int step = std::max(minSize, span / 64);
    std::vector<int> cands;
    cands.push_back((s + e) >> 1);
    for (int mid = s + step; mid < e; mid += step) {
      if (mid - s < minSize || e - mid < minSize) continue;
      if (std::find(cands.begin(), cands.end(), mid) == cands.end()) cands.push_back(mid);
    }
    // Run-aware candidates (V7): symbol indices at the start and end of
    // long matches (len >= 32) — natural distribution-change points the
    // fixed grid can miss. Capped at 128 per node (evenly spaced when
    // there are more), so the candidate count stays bounded.
    if (runAware) {
      std::vector<int> ra;
      for (int i = s; i < e; i++) {
        if (p.lit[i] < 0 && p.len[i] >= 32) {
          ra.push_back(i);
          if (i + 1 < e) ra.push_back(i + 1);
        }
      }
      if (!ra.empty()) {
        size_t stride = ra.size() > 128 ? (ra.size() + 127) / 128 : 1;
        for (size_t k = 0; k < ra.size(); k += stride) {
          int mid = ra[k];
          if (mid - s < minSize || e - mid < minSize) continue;
          if (std::find(cands.begin(), cands.end(), mid) == cands.end()) cands.push_back(mid);
        }
      }
    }
    std::sort(cands.begin(), cands.end());
    const Freqs total = RangeFreqs(p, s, e);
    Freqs left;
    left.litFreq.assign(286, 0);
    left.distFreq.assign(30, 0);
    int bestMid = -1;
    int bestBits = whole;
    size_t ci = 0;
    // Walk symbols once; evaluate each candidate as its mid is reached.
    for (int i = s; i < e; i++) {
      while (ci < cands.size() && cands[ci] <= i) {
        if (cands[ci] - s >= minSize && e - cands[ci] >= minSize) {
          int bits = splitCostAt(total, left);
          if (bits < bestBits) {
            bestBits = bits;
            bestMid = cands[ci];
          }
        }
        ci++;
      }
      if (p.lit[i] >= 0) {
        left.litFreq[p.lit[i]]++;
        left.byteLen++;
      } else {
        left.litFreq[257 + kLenSymOfLen[p.len[i]]]++;
        left.distFreq[kDistSymOfDist[p.dist[i]]]++;
        left.extraBits += kLenExtra[kLenSymOfLen[p.len[i]]] + kDistExtra[kDistSymOfDist[p.dist[i]]];
        left.byteLen += p.len[i];
      }
    }
    while (ci < cands.size()) {
      if (cands[ci] - s >= minSize && e - cands[ci] >= minSize) {
        int bits = splitCostAt(total, left);
        if (bits < bestBits) {
          bestBits = bits;
          bestMid = cands[ci];
        }
      }
      ci++;
    }
    if (bestMid < 0) {
      out.emplace_back(s, e);
      return;
    }
    // Local refine around the grid best: exact costs at +/- step/4, /8, /16.
    for (int d : {step / 4, step / 8, step / 16, 1}) {
      if (d <= 0) continue;
      for (int mid : {bestMid - d, bestMid + d}) {
        if (mid - s < minSize || e - mid < minSize) continue;
        int bits = costOf(s, mid) + costOf(mid, e);
        if (bits < bestBits) {
          bestBits = bits;
          bestMid = mid;
        }
      }
    }
    rec(s, bestMid, depth - 1);
    rec(bestMid, e, depth - 1);
  };
  rec(0, p.count, maxDepth);
  while ((int)out.size() > maxBlocks) {
    int bestI = 0;
    int bestExtra = 0x3f3f3f3f;
    for (size_t i = 0; i + 1 < out.size(); i++) {
      int merged = costOf(out[i].first, out[i + 1].second);
      int extra = merged - costOf(out[i].first, out[i].second) - costOf(out[i + 1].first, out[i + 1].second);
      if (extra < bestExtra) {
        bestExtra = extra;
        bestI = (int)i;
      }
    }
    out[bestI].second = out[bestI + 1].second;
    out.erase(out.begin() + bestI + 1);
  }
  return out;
}

// ---- Block-split polish (V8 §4, local search) ----
// SplitBlocks is a greedy recursive best-split: it can stop at a partition
// that is locally optimal at each node but not globally. This polish starts
// from its output and hill-climbs with exact block costs (same
// BlockCostsFromFreqs objective): shift each interior boundary by a fixed
// set of offsets, split a block at its best grid/run-aware candidate, and
// merge an adjacent pair when that helps. Every accepted move strictly
// lowers the exact total, so the result is never worse than the greedy
// partition; the move set, order and tie-breaking are fixed, so the
// result is deterministic. Bounded to 4 passes.
static std::vector<std::pair<int, int>> PolishBlocks(const Parse& p,
    std::vector<std::pair<int, int>> blocks, int minSize, int maxBlocks) {
  // Prefix frequencies on a 64-symbol grid: grid[k] holds the frequencies
  // of symbols [0, 64k). The frequency of any segment [s,e) is then
  // grid[e/64] - grid[s/64] plus at most 64 symbols walked at each end,
  // so a segment cost is O(316) instead of O(span) — the naive RangeFreqs
  // per segment made the polish cost +18s/+28s. Grid memory is ~2 MB
  // for a 100k-symbol parse. The result is still guarded by the exact
  // ExactTotalBits check in ComputeParse, so a cost error here can only
  // cost time, never bytes.
  const int kStride = 64;
  const int nSym = p.count;
  const int nGrid = nSym / kStride + 1;
  std::vector<Freqs> grid(nGrid);
  {
    Freqs run;
    run.litFreq.assign(286, 0);
    run.distFreq.assign(30, 0);
    grid[0] = run;
    int g = 1;
    for (int i = 0; i < nSym; i++) {
      if (p.lit[i] >= 0) {
        run.litFreq[p.lit[i]]++;
        run.byteLen++;
      } else {
        run.litFreq[257 + kLenSymOfLen[p.len[i]]]++;
        run.distFreq[kDistSymOfDist[p.dist[i]]]++;
        run.extraBits += kLenExtra[kLenSymOfLen[p.len[i]]] + kDistExtra[kDistSymOfDist[p.dist[i]]];
        run.byteLen += p.len[i];
      }
      if ((i + 1) % kStride == 0 && g < nGrid) {
        grid[g] = run;
        g++;
      }
    }
    if (g < nGrid) grid[g] = run;
  }
  auto freqOf = [&](int s, int e) -> Freqs {
    Freqs f;
    f.litFreq.assign(286, 0);
    f.distFreq.assign(30, 0);
    const Freqs& ge = grid[e / kStride];
    const Freqs& gs = grid[s / kStride];
    for (int i = 0; i < 286; i++) f.litFreq[i] = ge.litFreq[i] - gs.litFreq[i];
    for (int i = 0; i < 30; i++) f.distFreq[i] = ge.distFreq[i] - gs.distFreq[i];
    f.extraBits = ge.extraBits - gs.extraBits;
    f.byteLen = ge.byteLen - gs.byteLen;
    // Grid diff covers [64*(s/64), 64*(e/64)): subtract the symbols
    // before s, add the symbols from 64*(e/64) to e.
    auto addSym = [&](int i, int sign) {
      if (p.lit[i] >= 0) {
        f.litFreq[p.lit[i]] += sign;
        f.byteLen += sign;
      } else {
        f.litFreq[257 + kLenSymOfLen[p.len[i]]] += sign;
        f.distFreq[kDistSymOfDist[p.dist[i]]] += sign;
        f.extraBits += sign * (kLenExtra[kLenSymOfLen[p.len[i]]] + kDistExtra[kDistSymOfDist[p.dist[i]]]);
        f.byteLen += sign * p.len[i];
      }
    };
    for (int i = (s / kStride) * kStride; i < s; i++) addSym(i, -1);
    for (int i = (e / kStride) * kStride; i < e; i++) addSym(i, +1);
    // RangeFreqs always counts the end-of-block symbol once per block;
    // the grid accumulation does not, so set it here to match.
    f.litFreq[256] = 1;
    return f;
  };
  std::map<std::pair<int, int>, int> cache;
  auto costOf = [&](int s, int e) -> int {
    auto key = std::make_pair(s, e);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    int v = BlockCostsFromFreqs(freqOf(s, e), nullptr);
    cache[key] = v;
    return v;
  };
  static const int kShifts[] = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024};
  for (int pass = 0; pass < 4; pass++) {
    bool improved = false;
    // (a) Shift each interior boundary.
    for (size_t bi = 0; bi + 1 < blocks.size(); bi++) {
      int s = blocks[bi].first;
      int x = blocks[bi].second;
      int e = blocks[bi + 1].second;
      int cur = costOf(s, x) + costOf(x, e);
      int bestX = x;
      int bestCost = cur;
      for (int d : kShifts) {
        for (int nx : {x - d, x + d}) {
          if (nx - s < minSize || e - nx < minSize) continue;
          int c = costOf(s, nx) + costOf(nx, e);
          if (c < bestCost) {
            bestCost = c;
            bestX = nx;
          }
        }
      }
      if (bestX != x) {
        blocks[bi].second = bestX;
        blocks[bi + 1].first = bestX;
        improved = true;
      }
    }
    // (b) Split a block at its best candidate (midpoint, coarse grid,
    // long-match boundaries), if it strictly helps and the block cap
    // allows it.
    if ((int)blocks.size() < maxBlocks) {
      for (size_t bi = 0; bi < blocks.size(); bi++) {
        int s = blocks[bi].first;
        int e = blocks[bi].second;
        if (e - s < minSize * 2) continue;
        int whole = costOf(s, e);
        int span = e - s;
        int step = std::max(minSize, span / 32);
        std::vector<int> cands;
        cands.push_back((s + e) >> 1);
        for (int mid = s + step; mid < e; mid += step) {
          if (mid - s < minSize || e - mid < minSize) continue;
          cands.push_back(mid);
        }
        for (int i = s; i < e; i++) {
          if (p.lit[i] < 0 && p.len[i] >= 32) {
            if (i - s >= minSize && e - i >= minSize) cands.push_back(i);
            if (i + 1 - s >= minSize && e - (i + 1) >= minSize) cands.push_back(i + 1);
          }
        }
        int bestMid = -1;
        int bestCost = whole;
        for (int mid : cands) {
          int c = costOf(s, mid) + costOf(mid, e);
          if (c < bestCost) {
            bestCost = c;
            bestMid = mid;
          }
        }
        if (bestMid >= 0) {
          blocks.insert(blocks.begin() + (int)bi + 1, {bestMid, e});
          blocks[bi].second = bestMid;
          improved = true;
          if ((int)blocks.size() >= maxBlocks) break;
        }
      }
    }
    // (c) Merge an adjacent pair when that helps.
    for (size_t bi = 0; bi + 1 < blocks.size(); bi++) {
      int s = blocks[bi].first;
      int x = blocks[bi].second;
      int e = blocks[bi + 1].second;
      if (costOf(s, e) < costOf(s, x) + costOf(x, e)) {
        blocks[bi].second = e;
        blocks.erase(blocks.begin() + (int)bi + 1);
        improved = true;
        if (bi > 0) bi--;
      }
    }
    if (!improved) break;
  }
  return blocks;
}

// ---- Per-block re-parse ----
static void ReparseBlocks(const uint8_t* data, const Matches& m, const Parse& parse,
                          const std::vector<std::pair<int, int>>& blocks,
                          Parse& outParse, std::vector<std::pair<int, int>>& outRanges) {
  outParse.lit.clear();
  outParse.len.clear();
  outParse.dist.clear();
  outRanges.clear();
  int totalBits = 0;
  int byteAt = 0;
  for (auto& b : blocks) {
    int bytes = 0;
    for (int i = b.first; i < b.second; i++) bytes += parse.lit[i] >= 0 ? 1 : parse.len[i];
    int bs = byteAt;
    int be = byteAt + bytes;
    byteAt = be;
    Freqs f0 = RangeFreqs(parse, b.first, b.second);
    CostModel model = CostModelFromLengths(HuffmanLengths(f0.litFreq, 15),
                                           HuffmanLengths(f0.distFreq, 15));
    Parse bp = DpParseRange(data, m, model, (size_t)bs, (size_t)be);
    totalBits += bp.bits;
    int start = (int)outParse.lit.size();
    for (int i = 0; i < bp.count; i++) {
      outParse.lit.push_back(bp.lit[i]);
      outParse.len.push_back(bp.len[i]);
      outParse.dist.push_back(bp.dist[i]);
    }
    outRanges.emplace_back(start, (int)outParse.lit.size());
  }
  outParse.count = (int)outParse.lit.size();
  outParse.bits = totalBits;
}

// ---- Adjacent-block optimization merge (V6) ----
// Repeatedly merge the adjacent pair (i, i+1) with the largest saving
// whenever BlockCost(merged) <= BlockCost(i) + BlockCost(i+1), evaluated
// on the input parse's frequencies. Greedy best-first, ties to the
// lowest index: deterministic. Never increases exact total bits.
static std::vector<std::pair<int, int>> MergeAdjacentBlocks(
    const Parse& p, std::vector<std::pair<int, int>> blocks) {
  auto costOf = [&](int s, int e) -> int {
    return BlockCostsFromFreqs(RangeFreqs(p, s, e), nullptr);
  };
  while (blocks.size() > 1) {
    int bestI = -1;
    int bestSave = 0;
    for (size_t i = 0; i + 1 < blocks.size(); i++) {
      int merged = costOf(blocks[i].first, blocks[i + 1].second);
      int sum = costOf(blocks[i].first, blocks[i].second) +
                costOf(blocks[i + 1].first, blocks[i + 1].second);
      int save = sum - merged;
      if (save > bestSave) {
        bestSave = save;
        bestI = (int)i;
      }
    }
    if (bestI < 0) break;
    blocks[bestI].second = blocks[bestI + 1].second;
    blocks.erase(blocks.begin() + bestI + 1);
  }
  return blocks;
}

// Exact bits of one block's standalone parse (min of dynamic/fixed/stored).
static int ExactBlockBits(const Parse& bp) {
  BlockCost bc = BlockCosts(bp, 0, bp.count);
  return std::min(bc.dynamic, std::min(bc.fixed, bc.stored));
}

// ---- Per-block multi-iteration optimal parsing (V6) ----
// Each block gets its own iterated DP parse (model from that block's own
// frequencies), keeping the strict minimum exact block bits across
// iterations (stall-2 break). Iteration 1 is exactly ReparseBlocks, so
// this subsumes the reparse path when perBlockIter > 0.
static void PerBlockIterate(const uint8_t* data, const Matches& m,
                            const Parse& parse,
                            const std::vector<std::pair<int, int>>& blocks,
                            Parse& outParse,
                            std::vector<std::pair<int, int>>& outRanges,
                            int iters, bool mix, bool perturb,
                            bool entropyModel) {
  outParse.lit.clear();
  outParse.len.clear();
  outParse.dist.clear();
  outRanges.clear();
  int byteAt = 0;
  int totalBits = 0;
  for (size_t bi = 0; bi < blocks.size(); bi++) {
    auto& b = blocks[bi];
    int bytes = 0;
    for (int i = b.first; i < b.second; i++) bytes += parse.lit[i] >= 0 ? 1 : parse.len[i];
    int bs = byteAt;
    int be = byteAt + bytes;
    byteAt = be;
    Freqs f0 = RangeFreqs(parse, b.first, b.second);
    // Iteration 1 uses the length model, exactly like ReparseBlocks, so
    // the per-block result is never worse than the reparse baseline.
    // (The entropy model is only used for iterations >= 2, as globally.)
    CostModel model = CostModelFromLengths(HuffmanLengths(f0.litFreq, 15),
                                           HuffmanLengths(f0.distFreq, 15));
    Parse best = DpParseRange(data, m, model, (size_t)bs, (size_t)be);
    int bestBits = ExactBlockBits(best);
    Freqs bestFreqs = RangeFreqs(best, 0, best.count);
    Freqs lastF = f0;
    Parse cur = best;
    int stall = 0;
    bool randomized = false;
    bool pendingPerturbed = false;
    bool usedPerturbed = false;
    Freqs perturbedFreqs;
    uint32_t rs = 0x9E3779B9u ^ (uint32_t)(bi * 0x01000193u);  // fixed seed
    auto nextRand = [&]() -> uint32_t {
      rs ^= rs << 13;
      rs ^= rs >> 17;
      rs ^= rs << 5;
      return rs;
    };
    for (int it = 1; it < iters; it++) {
      Freqs f;
      usedPerturbed = false;
      if (pendingPerturbed) {
        f = perturbedFreqs;
        pendingPerturbed = false;
        usedPerturbed = true;
      } else {
        f = RangeFreqs(cur, 0, cur.count);
        if (randomized || mix) {
          for (int i = 0; i < 286; i++) f.litFreq[i] += lastF.litFreq[i] / 2;
          for (int i = 0; i < 30; i++) f.distFreq[i] += lastF.distFreq[i] / 2;
        }
      }
      lastF = f;
      CostModel model2 = entropyModel
          ? CostModelFromEntropy(f.litFreq, f.distFreq)
          : CostModelFromLengths(HuffmanLengths(f.litFreq, 15),
                                 HuffmanLengths(f.distFreq, 15));
      cur = DpParseRange(data, m, model2, (size_t)bs, (size_t)be);
      int b2 = ExactBlockBits(cur);
      if (b2 < bestBits) {
        bestBits = b2;
        best = cur;
        stall = 0;
        bestFreqs = RangeFreqs(cur, 0, cur.count);
      } else if (++stall >= 2) {
        break;
      }
      if (perturb && stall >= 1 && !usedPerturbed && !pendingPerturbed) {
        perturbedFreqs = bestFreqs;
        for (int i = 0; i < 286; i++)
          if ((nextRand() >> 4) % 3 == 0)
            perturbedFreqs.litFreq[i] = perturbedFreqs.litFreq[nextRand() % 286];
        for (int i = 0; i < 30; i++)
          if ((nextRand() >> 4) % 3 == 0)
            perturbedFreqs.distFreq[i] = perturbedFreqs.distFreq[nextRand() % 30];
        perturbedFreqs.litFreq[256] = 1;
        pendingPerturbed = true;
        randomized = true;
      }
    }
    int start = (int)outParse.lit.size();
    for (int i = 0; i < best.count; i++) {
      outParse.lit.push_back(best.lit[i]);
      outParse.len.push_back(best.len[i]);
      outParse.dist.push_back(best.dist[i]);
    }
    outRanges.emplace_back(start, (int)outParse.lit.size());
    totalBits += bestBits;
  }
  outParse.count = (int)outParse.lit.size();
  outParse.bits = totalBits;
}

// ---- Emission ----
static void EmitDynamicHeader(BitWriter& w, const std::vector<uint8_t>& litLens,
                              const std::vector<uint8_t>& distLens, const DynHeader& h) {
  w.PutBits((uint32_t)(h.hlit - 257), 5);
  w.PutBits((uint32_t)(h.hdist - 1), 5);
  w.PutBits((uint32_t)(h.hclen - 4), 4);
  std::vector<uint32_t> clCodes;
  CanonicalCodes(h.clLens, clCodes);
  for (int i = 0; i < h.hclen; i++) w.PutBits(h.clLens[kClOrder[i]], 3);
  for (size_t k = 0; k < h.rleSyms.size(); k++) {
    int s = h.rleSyms[k];
    w.WriteCode(clCodes[s], h.clLens[s]);
    int eb = ClExtraBits(s);
    if (eb > 0) w.PutBits((uint32_t)h.rleExtras[k], eb);
  }
}

static void EmitSymbols(BitWriter& w, const Parse& p, int s, int e,
                        const std::vector<uint32_t>& litCodes, const std::vector<uint8_t>& litLens,
                        const std::vector<uint32_t>& distCodes, const std::vector<uint8_t>& distLens) {
  for (int i = s; i < e; i++) {
    if (p.lit[i] >= 0) {
      int b = p.lit[i];
      w.WriteCode(litCodes[b], litLens[b]);
    } else {
      int l = p.len[i];
      int ls = kLenSymOfLen[l];
      int sym = 257 + ls;
      w.WriteCode(litCodes[sym], litLens[sym]);
      if (kLenExtra[ls] > 0) w.PutBits((uint32_t)(l - kLenBase[ls]), kLenExtra[ls]);
      int d = p.dist[i];
      int ds = kDistSymOfDist[d];
      w.WriteCode(distCodes[ds], distLens[ds]);
      if (kDistExtra[ds] > 0) w.PutBits((uint32_t)(d - kDistBase[ds]), kDistExtra[ds]);
    }
  }
  w.WriteCode(litCodes[256], litLens[256]);
}

static void EmitStored(BitWriter& w, const uint8_t* data, int bs, int be, bool isFinal) {
  int pos = bs;
  do {
    int len = std::min(65535, be - pos);
    bool last = pos + len >= be;
    w.PutBits(isFinal && last ? 1u : 0u, 1);
    w.PutBits(0, 2);
    w.AlignByte();
    w.PutBits((uint32_t)len, 16);
    w.PutBits((uint32_t)(~len & 0xffff), 16);
    w.PutBytes(data + pos, (size_t)len);
    pos += len;
  } while (pos < be);
}

static void EmitBlock(BitWriter& w, const Parse& p, int s, int e, bool isFinal,
                      const uint8_t* data, int bs, int be) {
  BlockCost bc = BlockCosts(p, s, e);
  if (bc.stored <= bc.dynamic && bc.stored <= bc.fixed) {
    EmitStored(w, data, bs, be, isFinal);
    return;
  }
  if (bc.dynamic <= bc.fixed) {
    w.PutBits(isFinal ? 1u : 0u, 1);
    w.PutBits(2, 2);
    DynHeader header = DynamicHeader(bc.litLens, bc.distLens);
    EmitDynamicHeader(w, bc.litLens, bc.distLens, header);
    std::vector<uint32_t> litCodes, distCodes;
    CanonicalCodes(bc.litLens, litCodes);
    CanonicalCodes(bc.distLens, distCodes);
    EmitSymbols(w, p, s, e, litCodes, bc.litLens, distCodes, bc.distLens);
  } else {
    w.PutBits(isFinal ? 1u : 0u, 1);
    w.PutBits(1, 2);
    std::vector<uint8_t> fixedLens(kFixedLitLen, kFixedLitLen + 288);
    std::vector<uint32_t> litCodes, distCodes;
    CanonicalCodes(fixedLens, litCodes);
    std::vector<uint8_t> distLensF(30, 5);
    CanonicalCodes(distLensF, distCodes);
    EmitSymbols(w, p, s, e, litCodes, fixedLens, distCodes, distLensF);
  }
}


// ---- Top level: optimal-parsing DEFLATE, full zlib stream ----
// One cost-model iteration basin: DP parse from `model0`, then refine the
// model from the parse's frequencies until 2 stalls or `iterations`.
// With `perturb` on, once the parse cost stalls past iteration 5 the model
// is rebuilt from the BEST parse's frequencies with 1/3 of the frequencies
// shuffled (deterministic xorshift seed), and later models mix 1.0*current
// + 0.5*last. The best parse by exact bits is kept across all passes.
static Parse IterateParse(const uint8_t* data, size_t n, const Matches& m,
                          CostModel model0, int iterations, bool perturb,
                          bool entropyModel = false) {
  Parse parse = DpParseRange(data, m, model0, 0, n);
  Parse bestParse = parse;
  int bestBits = ExactParseBits(parse);
  int lastBits = bestBits;
  Freqs bestFreqs = RangeFreqs(parse, 0, parse.count);
  Freqs lastModelFreqs = bestFreqs;
  uint32_t rs = 0x9E3779B9u;  // fixed seed: deterministic across runs
  auto nextRand = [&]() -> uint32_t {
    rs ^= rs << 13;
    rs ^= rs >> 17;
    rs ^= rs << 5;
    return rs;
  };
  bool randomized = false;
  bool pendingPerturbed = false;
  bool usedPerturbed = false;
  Freqs perturbedFreqs;
  int stall = 0;
  for (int iter = 1; iter < iterations; iter++) {
    Freqs f;
    usedPerturbed = false;
    if (pendingPerturbed) {
      f = perturbedFreqs;
      pendingPerturbed = false;
      usedPerturbed = true;
    } else {
      f = RangeFreqs(parse, 0, parse.count);
      if (randomized) {
        for (int i = 0; i < 286; i++) f.litFreq[i] += lastModelFreqs.litFreq[i] / 2;
        for (int i = 0; i < 30; i++) f.distFreq[i] += lastModelFreqs.distFreq[i] / 2;
      }
    }
    CostModel model = entropyModel
        ? CostModelFromEntropy(f.litFreq, f.distFreq)
        : CostModelFromLengths(HuffmanLengths(f.litFreq, 15),
                               HuffmanLengths(f.distFreq, 15));
    lastModelFreqs = f;
    parse = DpParseRange(data, m, model, 0, n);
    int b = ExactParseBits(parse);
    if (b < bestBits) {
      bestBits = b;
      bestParse = parse;
      stall = 0;
      bestFreqs = RangeFreqs(parse, 0, parse.count);
    } else if (++stall >= 2 && !perturb) {
      break;
    }
    if (perturb && iter >= 5 && b == lastBits && !usedPerturbed) {
      perturbedFreqs = bestFreqs;
      for (int i = 0; i < 286; i++)
        if ((nextRand() >> 4) % 3 == 0)
          perturbedFreqs.litFreq[i] = perturbedFreqs.litFreq[nextRand() % 286];
      for (int i = 0; i < 30; i++)
        if ((nextRand() >> 4) % 3 == 0)
          perturbedFreqs.distFreq[i] = perturbedFreqs.distFreq[nextRand() % 30];
      perturbedFreqs.litFreq[256] = 1;
      pendingPerturbed = true;
      randomized = true;
    }
    lastBits = b;
  }
  return bestParse;
}

// Compute the final parse + block ranges (shared by the emitter and the
// debug export). Returns false only if the parse is empty.
static bool ComputeParse(const uint8_t* data, size_t n, const Opts& opts,
                         Parse& finalParse,
                         std::vector<std::pair<int, int>>& finalBlocks) {
  InitTables();
  g_usePackageMerge = opts.packageMerge;
  Matches m = opts.hybrid ? FindMatchesHybrid(data, n, opts)
              : opts.bt3root ? FindMatchesBt3Root(data, n, opts)
              : opts.bt3 ? FindMatchesBT3(data, n, opts)
                         : FindMatches(data, n, opts);
  // Basins: fixed seed and Laplace seed; keep the minimum-bit parse.
  // The Laplace basin only runs on streams > 1 MB: it never wins on small
  // streams in practice (i001 0 B, i004 +2,122 B, i005 +3 B, i008 +22 B
  // with full block-cost accounting) and its extra DP passes cost ~1-2 s
  // per small image. Large streams are where it wins (i003 -2,878 B,
  // i006 -9,652 B). V8 adds a greedy-seed basin (bit 2 of basinMask):
  // its frequencies come from a longest-match greedy pass, so its
  // iteration can converge to a different local optimum.
  Parse parse;
  bool haveParse = false;
  if (opts.basinMask & 1) {
    parse = IterateParse(data, n, m, FixedCostModel(), opts.iterations, opts.perturb, opts.entropyModel);
    haveParse = true;
  }
  if ((opts.basinMask & 2) && n > 1000000) {
    Parse parseB = IterateParse(data, n, m, LaplaceCostModel(data, n), opts.iterations, opts.perturb, opts.entropyModel);
    if (!haveParse || ExactParseBits(parseB) < ExactParseBits(parse)) parse = parseB;
    haveParse = true;
  }
  if (opts.basinMask & 4) {
    Parse parseG = IterateParse(data, n, m, GreedyCostModel(data, n, m), opts.iterations, opts.perturb, opts.entropyModel);
    if (!haveParse || ExactParseBits(parseG) < ExactParseBits(parse)) parse = parseG;
    haveParse = true;
  }
  if (!haveParse) {
    parse = IterateParse(data, n, m, FixedCostModel(), opts.iterations, opts.perturb, opts.entropyModel);
  }
  std::vector<std::pair<int, int>> blocks;
  if (opts.splitDepth > 0) blocks = SplitBlocks(parse, opts.splitDepth, opts.minSplit, opts.maxBlocks, opts.runAwareSplit);
  else blocks.emplace_back(0, parse.count);
  if (opts.mergeBlocks && blocks.size() > 1) {
    std::vector<std::pair<int, int>> merged = MergeAdjacentBlocks(parse, blocks);
    if (ExactTotalBits(parse, merged) <= ExactTotalBits(parse, blocks)) blocks = merged;
  }
  if (opts.polishBlocks && blocks.size() > 1) {
    std::vector<std::pair<int, int>> polished = PolishBlocks(parse, blocks, opts.minSplit, opts.maxBlocks);
    if (ExactTotalBits(parse, polished) <= ExactTotalBits(parse, blocks)) blocks = polished;
  }
  finalParse = parse;
  finalBlocks = blocks;
  if (opts.perBlockIter > 0) {
    // Per-block iteration subsumes the single reparse pass (iteration 1
    // is exactly ReparseBlocks). Keep the strict exact-bits minimum.
    Parse pb;
    std::vector<std::pair<int, int>> ranges;
    PerBlockIterate(data, m, parse, blocks, pb, ranges, opts.perBlockIter,
                    opts.perBlockMix, opts.perBlockPerturb, opts.entropyModel);
    if (ExactTotalBits(pb, ranges) < ExactTotalBits(parse, blocks)) {
      finalParse = pb;
      finalBlocks = ranges;
    }
  } else if (opts.reparse && blocks.size() > 1) {
    Parse rep;
    std::vector<std::pair<int, int>> ranges;
    ReparseBlocks(data, m, parse, blocks, rep, ranges);
    if (ExactTotalBits(rep, ranges) < ExactTotalBits(parse, blocks)) {
      finalParse = rep;
      finalBlocks = ranges;
    }
  }
  return finalParse.count > 0;
}

static std::vector<uint8_t> DeflateOptimalNative(const uint8_t* data, size_t n, const Opts& opts) {
  Parse finalParse;
  std::vector<std::pair<int, int>> finalBlocks;
  if (!ComputeParse(data, n, opts, finalParse, finalBlocks)) return {};
  // Emit (Adler-32 appended here, over the full input).
  BitWriter w;
  uint8_t hdr[2] = {0x78, 0xda};
  w.PutBytes(hdr, 2);
  std::vector<int> byteOffs;
  byteOffs.push_back(0);
  int at = 0;
  for (auto& b : finalBlocks) {
    int bytes = 0;
    for (int i = b.first; i < b.second; i++) bytes += finalParse.lit[i] >= 0 ? 1 : finalParse.len[i];
    at += bytes;
    byteOffs.push_back(at);
  }
  for (size_t bi = 0; bi < finalBlocks.size(); bi++) {
    EmitBlock(w, finalParse, finalBlocks[bi].first, finalBlocks[bi].second,
              bi == finalBlocks.size() - 1, data, byteOffs[bi], byteOffs[bi + 1]);
  }
  w.AlignByte();
  uint32_t adler = Adler32(data, n);
  w.buf.push_back((uint8_t)(adler >> 24));
  w.buf.push_back((uint8_t)(adler >> 16));
  w.buf.push_back((uint8_t)(adler >> 8));
  w.buf.push_back((uint8_t)adler);
  return w.buf;
}

// Band recombination over pre-built candidate streams (filter_engine.cc).
// Args: Array of Buffers (plans, all the same length), bandH int,
// rowBytes int. Returns { stream: Buffer, choices: Array<int> }.
napi_value RecombineStreams(napi_env env, napi_callback_info info) {
  size_t argc = 3;
  napi_value args[3];
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok) return nullptr;
  if (argc < 3) return nullptr;
  bool isArray = false;
  if (napi_is_array(env, args[0], &isArray) != napi_ok || !isArray) return nullptr;
  uint32_t nPlans = 0;
  if (napi_get_array_length(env, args[0], &nPlans) != napi_ok || nPlans == 0) return nullptr;
  int32_t bandH = 0, rowBytes = 0;
  if (napi_get_value_int32(env, args[1], &bandH) != napi_ok) return nullptr;
  if (napi_get_value_int32(env, args[2], &rowBytes) != napi_ok) return nullptr;
  if (bandH <= 0 || rowBytes <= 0) return nullptr;
  std::vector<std::vector<uint8_t>> plans;
  plans.reserve(nPlans);
  size_t stride = (size_t)rowBytes + 1;
  size_t expectLen = 0;
  for (uint32_t k = 0; k < nPlans; k++) {
    napi_value el;
    if (napi_get_element(env, args[0], k, &el) != napi_ok) return nullptr;
    napi_typedarray_type type;
    size_t length = 0;
    void* data = nullptr;
    napi_value ab;
    size_t bo = 0;
    if (napi_get_typedarray_info(env, el, &type, &length, &data, &ab, &bo) != napi_ok) return nullptr;
    if (type != napi_uint8_array || data == nullptr) return nullptr;
    if (k == 0) {
      if (length % stride != 0) return nullptr;
      expectLen = length;
    } else if (length != expectLen) {
      return nullptr;
    }
    plans.emplace_back((const uint8_t*)data, (const uint8_t*)data + length);
  }
  int height = (int)(expectLen / stride);
  RecombineResult res = ::RecombineStreams(plans, height, (int)stride, (int)bandH);
  if (res.stream.empty()) return nullptr;
  napi_value obj, buf, choicesArr;
  void* bufData = nullptr;
  if (napi_create_buffer_copy(env, res.stream.size(), res.stream.data(), &bufData, &buf) != napi_ok) return nullptr;
  if (napi_create_array_with_length(env, res.choices.size(), &choicesArr) != napi_ok) return nullptr;
  for (size_t k = 0; k < res.choices.size(); k++) {
    napi_value v;
    if (napi_create_int32(env, res.choices[k], &v) != napi_ok) return nullptr;
    if (napi_set_element(env, choicesArr, (uint32_t)k, v) != napi_ok) return nullptr;
  }
  if (napi_create_object(env, &obj) != napi_ok) return nullptr;
  if (napi_set_named_property(env, obj, "stream", buf) != napi_ok) return nullptr;
  if (napi_set_named_property(env, obj, "choices", choicesArr) != napi_ok) return nullptr;
  return obj;
}

// Lightweight large-form recombination (filter_engine.cc).
// Args: samples Buffer, width, height, bpp, bandH int.
// Returns { stream: Buffer, choices: Array<int> }.
napi_value RecombineLarge(napi_env env, napi_callback_info info) {
  size_t argc = 5;
  napi_value args[5];
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok) return nullptr;
  if (argc < 5) return nullptr;
  napi_typedarray_type type;
  size_t length = 0;
  void* data = nullptr;
  napi_value arraybuffer;
  size_t byteOffset = 0;
  if (napi_get_typedarray_info(env, args[0], &type, &length, &data, &arraybuffer, &byteOffset) != napi_ok) return nullptr;
  if (type != napi_uint8_array || data == nullptr) return nullptr;
  int32_t width = 0, height = 0, bpp = 0, bandH = 0;
  if (napi_get_value_int32(env, args[1], &width) != napi_ok) return nullptr;
  if (napi_get_value_int32(env, args[2], &height) != napi_ok) return nullptr;
  if (napi_get_value_int32(env, args[3], &bpp) != napi_ok) return nullptr;
  if (napi_get_value_int32(env, args[4], &bandH) != napi_ok) return nullptr;
  if (width <= 0 || height <= 0 || bpp <= 0 || bandH <= 0) return nullptr;
  if (length < (size_t)width * (size_t)height * (size_t)bpp) return nullptr;
  RecombineResult res = ::RecombineLargePlans((const uint8_t*)data, width, height, bpp, (int)bandH);
  if (res.stream.empty()) return nullptr;
  napi_value obj, buf, choicesArr;
  void* bufData = nullptr;
  if (napi_create_buffer_copy(env, res.stream.size(), res.stream.data(), &bufData, &buf) != napi_ok) return nullptr;
  if (napi_create_array_with_length(env, res.choices.size(), &choicesArr) != napi_ok) return nullptr;
  for (size_t k = 0; k < res.choices.size(); k++) {
    napi_value v;
    if (napi_create_int32(env, res.choices[k], &v) != napi_ok) return nullptr;
    if (napi_set_element(env, choicesArr, (uint32_t)k, v) != napi_ok) return nullptr;
  }
  if (napi_create_object(env, &obj) != napi_ok) return nullptr;
  if (napi_set_named_property(env, obj, "stream", buf) != napi_ok) return nullptr;
  if (napi_set_named_property(env, obj, "choices", choicesArr) != napi_ok) return nullptr;
  return obj;
}

} // namespace

// ---- N-API glue ----
namespace {

int GetOptInt(napi_env env, napi_value opts, const char* name, int def) {
  napi_value v;
  if (napi_get_named_property(env, opts, name, &v) != napi_ok) return def;
  napi_valuetype t;
  if (napi_typeof(env, v, &t) != napi_ok || t != napi_number) return def;
  int32_t out = def;
  if (napi_get_value_int32(env, v, &out) != napi_ok) return def;
  return (int)out;
}

bool GetOptBool(napi_env env, napi_value opts, const char* name, bool def) {
  napi_value v;
  if (napi_get_named_property(env, opts, name, &v) != napi_ok) return def;
  napi_valuetype t;
  if (napi_typeof(env, v, &t) != napi_ok || t != napi_boolean) return def;
  bool out = def;
  if (napi_get_value_bool(env, v, &out) != napi_ok) return def;
  return out;
}

napi_value DeflateOptimal(napi_env env, napi_callback_info info) {  size_t argc = 2;
  napi_value args[2];
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok) return nullptr;
  if (argc < 1) return nullptr;
  napi_typedarray_type type;
  size_t length = 0;
  void* data = nullptr;
  napi_value arraybuffer;
  size_t byteOffset = 0;
  if (napi_get_typedarray_info(env, args[0], &type, &length, &data, &arraybuffer, &byteOffset) != napi_ok) return nullptr;
  if (type != napi_uint8_array || data == nullptr) return nullptr;
  Opts o;
  if (argc >= 2) {
    napi_valuetype t;
    if (napi_typeof(env, args[1], &t) == napi_ok && t == napi_object) {
      o.maxChain = GetOptInt(env, args[1], "maxChain", o.maxChain);
      o.goodLen = GetOptInt(env, args[1], "goodLen", o.goodLen);
      o.iterations = GetOptInt(env, args[1], "iterations", o.iterations);
      o.splitDepth = GetOptInt(env, args[1], "splitDepth", o.splitDepth);
      o.minSplit = GetOptInt(env, args[1], "minSplit", o.minSplit);
      o.hashBytes = GetOptInt(env, args[1], "hashBytes", o.hashBytes);
      o.breakLen = GetOptInt(env, args[1], "breakLen", o.breakLen);
      o.hashBits = GetOptInt(env, args[1], "hashBits", o.hashBits);
      o.reparse = GetOptBool(env, args[1], "reparse", o.reparse);
      o.maxBlocks = GetOptInt(env, args[1], "maxBlocks", o.maxBlocks);
      o.packageMerge = GetOptBool(env, args[1], "packageMerge", o.packageMerge);
      o.perturb = GetOptBool(env, args[1], "perturb", o.perturb);
      o.entropyModel = GetOptBool(env, args[1], "entropyModel", o.entropyModel);
      o.head2 = GetOptBool(env, args[1], "head2", o.head2);
      o.ringPrev = GetOptBool(env, args[1], "ringPrev", o.ringPrev);
      o.perBlockIter = GetOptInt(env, args[1], "perBlockIter", o.perBlockIter);
      o.mergeBlocks = GetOptBool(env, args[1], "mergeBlocks", o.mergeBlocks);
      o.perBlockMix = GetOptBool(env, args[1], "perBlockMix", o.perBlockMix);
      o.perBlockPerturb = GetOptBool(env, args[1], "perBlockPerturb", o.perBlockPerturb);
      o.bt3 = GetOptBool(env, args[1], "bt3", o.bt3);
      o.runAwareSplit = GetOptBool(env, args[1], "runAwareSplit", o.runAwareSplit);
      o.bt3root = GetOptBool(env, args[1], "bt3root", o.bt3root);
      o.bt3StopDist = GetOptBool(env, args[1], "bt3StopDist", o.bt3StopDist);
      o.bpp = GetOptInt(env, args[1], "bpp", o.bpp);
      o.bt3Steps = GetOptInt(env, args[1], "bt3Steps", o.bt3Steps);
      o.hybrid = GetOptBool(env, args[1], "hybrid", o.hybrid);
      o.hc3Steps = GetOptInt(env, args[1], "hc3Steps", o.hc3Steps);
      o.hc3Bits = GetOptInt(env, args[1], "hc3Bits", o.hc3Bits);
      o.bt4Steps = GetOptInt(env, args[1], "bt4Steps", o.bt4Steps);
      o.bt4Bits = GetOptInt(env, args[1], "bt4Bits", o.bt4Bits);
      o.hybridStreak = GetOptBool(env, args[1], "hybridStreak", o.hybridStreak);
      o.basinMask = GetOptInt(env, args[1], "basinMask", o.basinMask);
      o.polishBlocks = GetOptBool(env, args[1], "polishBlocks", o.polishBlocks);
    }
  }
  std::vector<uint8_t> out = DeflateOptimalNative((const uint8_t*)data, length, o);
  if (out.empty()) {
    napi_value nullv;
    napi_get_null(env, &nullv);
    return nullv;
  }
  napi_value buf;
  void* bufData = nullptr;
  if (napi_create_buffer_copy(env, out.size(), out.data(), &bufData, &buf) != napi_ok) return nullptr;
  return buf;
}

// Debug export: same parse the emitter uses, as { lit, len, dist, blocks }.
// lit is Int16Array (-1 = match), len/dist Uint16Array, blocks is an array
// of [start, end) symbol-index pairs. Used to validate a parse in JS.
napi_value DebugParse(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value args[2];
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok) return nullptr;
  if (argc < 1) return nullptr;
  napi_typedarray_type type;
  size_t length = 0;
  void* data = nullptr;
  napi_value arraybuffer;
  size_t byteOffset = 0;
  if (napi_get_typedarray_info(env, args[0], &type, &length, &data, &arraybuffer, &byteOffset) != napi_ok) return nullptr;
  if (type != napi_uint8_array || data == nullptr) return nullptr;
  Opts o;
  if (argc >= 2) {
    napi_valuetype t;
    if (napi_typeof(env, args[1], &t) == napi_ok && t == napi_object) {
      o.maxChain = GetOptInt(env, args[1], "maxChain", o.maxChain);
      o.goodLen = GetOptInt(env, args[1], "goodLen", o.goodLen);
      o.iterations = GetOptInt(env, args[1], "iterations", o.iterations);
      o.splitDepth = GetOptInt(env, args[1], "splitDepth", o.splitDepth);
      o.minSplit = GetOptInt(env, args[1], "minSplit", o.minSplit);
      o.hashBytes = GetOptInt(env, args[1], "hashBytes", o.hashBytes);
      o.breakLen = GetOptInt(env, args[1], "breakLen", o.breakLen);
      o.hashBits = GetOptInt(env, args[1], "hashBits", o.hashBits);
      o.reparse = GetOptBool(env, args[1], "reparse", o.reparse);
      o.maxBlocks = GetOptInt(env, args[1], "maxBlocks", o.maxBlocks);
      o.packageMerge = GetOptBool(env, args[1], "packageMerge", o.packageMerge);
      o.perturb = GetOptBool(env, args[1], "perturb", o.perturb);
      o.entropyModel = GetOptBool(env, args[1], "entropyModel", o.entropyModel);
      o.head2 = GetOptBool(env, args[1], "head2", o.head2);
      o.ringPrev = GetOptBool(env, args[1], "ringPrev", o.ringPrev);
      o.perBlockIter = GetOptInt(env, args[1], "perBlockIter", o.perBlockIter);
      o.mergeBlocks = GetOptBool(env, args[1], "mergeBlocks", o.mergeBlocks);
      o.perBlockMix = GetOptBool(env, args[1], "perBlockMix", o.perBlockMix);
      o.perBlockPerturb = GetOptBool(env, args[1], "perBlockPerturb", o.perBlockPerturb);
      o.bt3 = GetOptBool(env, args[1], "bt3", o.bt3);
      o.runAwareSplit = GetOptBool(env, args[1], "runAwareSplit", o.runAwareSplit);
      o.bt3root = GetOptBool(env, args[1], "bt3root", o.bt3root);
      o.bt3StopDist = GetOptBool(env, args[1], "bt3StopDist", o.bt3StopDist);
      o.bpp = GetOptInt(env, args[1], "bpp", o.bpp);
      o.bt3Steps = GetOptInt(env, args[1], "bt3Steps", o.bt3Steps);
      o.hybrid = GetOptBool(env, args[1], "hybrid", o.hybrid);
      o.hc3Steps = GetOptInt(env, args[1], "hc3Steps", o.hc3Steps);
      o.hc3Bits = GetOptInt(env, args[1], "hc3Bits", o.hc3Bits);
      o.bt4Steps = GetOptInt(env, args[1], "bt4Steps", o.bt4Steps);
      o.bt4Bits = GetOptInt(env, args[1], "bt4Bits", o.bt4Bits);
      o.hybridStreak = GetOptBool(env, args[1], "hybridStreak", o.hybridStreak);
      o.basinMask = GetOptInt(env, args[1], "basinMask", o.basinMask);
      o.polishBlocks = GetOptBool(env, args[1], "polishBlocks", o.polishBlocks);
    }
  }
  Parse p;
  std::vector<std::pair<int, int>> blocks;
  if (!ComputeParse((const uint8_t*)data, length, o, p, blocks)) return nullptr;
  napi_value obj, litArr, lenArr, distArr, blocksArr;
  napi_value litBuf, lenBuf, distBuf;
  void* litData = nullptr;
  void* lenData = nullptr;
  void* distData = nullptr;
  if (napi_create_arraybuffer(env, p.lit.size() * sizeof(int16_t), &litData, &litBuf) != napi_ok) return nullptr;
  std::memcpy(litData, p.lit.data(), p.lit.size() * sizeof(int16_t));
  if (napi_create_typedarray(env, napi_int16_array, p.lit.size(), litBuf, 0, &litArr) != napi_ok) return nullptr;
  if (napi_create_arraybuffer(env, p.len.size() * sizeof(uint16_t), &lenData, &lenBuf) != napi_ok) return nullptr;
  std::memcpy(lenData, p.len.data(), p.len.size() * sizeof(uint16_t));
  if (napi_create_typedarray(env, napi_uint16_array, p.len.size(), lenBuf, 0, &lenArr) != napi_ok) return nullptr;
  if (napi_create_arraybuffer(env, p.dist.size() * sizeof(uint16_t), &distData, &distBuf) != napi_ok) return nullptr;
  std::memcpy(distData, p.dist.data(), p.dist.size() * sizeof(uint16_t));
  if (napi_create_typedarray(env, napi_uint16_array, p.dist.size(), distBuf, 0, &distArr) != napi_ok) return nullptr;
  if (napi_create_array_with_length(env, blocks.size(), &blocksArr) != napi_ok) return nullptr;
  for (size_t i = 0; i < blocks.size(); i++) {
    napi_value pair, s, e;
    if (napi_create_array_with_length(env, 2, &pair) != napi_ok) return nullptr;
    if (napi_create_int32(env, blocks[i].first, &s) != napi_ok) return nullptr;
    if (napi_create_int32(env, blocks[i].second, &e) != napi_ok) return nullptr;
    if (napi_set_element(env, pair, 0, s) != napi_ok) return nullptr;
    if (napi_set_element(env, pair, 1, e) != napi_ok) return nullptr;
    if (napi_set_element(env, blocksArr, (uint32_t)i, pair) != napi_ok) return nullptr;
  }
  if (napi_create_object(env, &obj) != napi_ok) return nullptr;
  if (napi_set_named_property(env, obj, "lit", litArr) != napi_ok) return nullptr;
  if (napi_set_named_property(env, obj, "len", lenArr) != napi_ok) return nullptr;
  if (napi_set_named_property(env, obj, "dist", distArr) != napi_ok) return nullptr;
  if (napi_set_named_property(env, obj, "blocks", blocksArr) != napi_ok) return nullptr;
  return obj;
}

// Fast greedy LZ77 + fixed-Huffman bit-cost estimate of a filtered stream
// (filter_engine.cc). Used to rank filter candidates without a full
// optimal parse. Returns a number (estimated bits).
napi_value EstimateCost(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value args[1];
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok) return nullptr;
  if (argc < 1) return nullptr;
  napi_typedarray_type type;
  size_t length = 0;
  void* data = nullptr;
  napi_value arraybuffer;
  size_t byteOffset = 0;
  if (napi_get_typedarray_info(env, args[0], &type, &length, &data, &arraybuffer, &byteOffset) != napi_ok) return nullptr;
  if (type != napi_uint8_array || data == nullptr) return nullptr;
  double bits = ::EstimateCost((const uint8_t*)data, length);
  napi_value out;
  if (napi_create_double(env, bits, &out) != napi_ok) return nullptr;
  return out;
}

// Multi-scale + Viterbi filter candidates for an image's raw samples
// (filter_engine.cc). Args: samples Buffer, width, height, bpp,
// optional switchPenaltyBits (default 16).
// Returns an array of { name, stream: Buffer, estimate: number }.
napi_value FilterCandidates(napi_env env, napi_callback_info info) {
  size_t argc = 5;
  napi_value args[5];
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok) return nullptr;
  if (argc < 4) return nullptr;
  napi_typedarray_type type;
  size_t length = 0;
  void* data = nullptr;
  napi_value arraybuffer;
  size_t byteOffset = 0;
  if (napi_get_typedarray_info(env, args[0], &type, &length, &data, &arraybuffer, &byteOffset) != napi_ok) return nullptr;
  if (type != napi_uint8_array || data == nullptr) return nullptr;
  int32_t width = 0, height = 0, bpp = 0;
  if (napi_get_value_int32(env, args[1], &width) != napi_ok) return nullptr;
  if (napi_get_value_int32(env, args[2], &height) != napi_ok) return nullptr;
  if (napi_get_value_int32(env, args[3], &bpp) != napi_ok) return nullptr;
  if (width <= 0 || height <= 0 || bpp <= 0) return nullptr;
  if (length < (size_t)width * (size_t)height * (size_t)bpp) return nullptr;
  int32_t switchPenaltyBits = 16;
  if (argc >= 5) napi_get_value_int32(env, args[4], &switchPenaltyBits);
  std::vector<FilterCandidate> cands = ::FilterCandidates((const uint8_t*)data, width, height, bpp, (int)switchPenaltyBits);
  napi_value arr;
  if (napi_create_array_with_length(env, cands.size(), &arr) != napi_ok) return nullptr;
  for (size_t i = 0; i < cands.size(); i++) {
    napi_value obj, buf, name, est;
    void* bufData = nullptr;
    if (napi_create_buffer_copy(env, cands[i].stream.size(), cands[i].stream.data(), &bufData, &buf) != napi_ok) return nullptr;
    if (napi_create_string_utf8(env, cands[i].name.c_str(), NAPI_AUTO_LENGTH, &name) != napi_ok) return nullptr;
    if (napi_create_double(env, cands[i].estimateBits, &est) != napi_ok) return nullptr;
    if (napi_create_object(env, &obj) != napi_ok) return nullptr;
    if (napi_set_named_property(env, obj, "name", name) != napi_ok) return nullptr;
    if (napi_set_named_property(env, obj, "stream", buf) != napi_ok) return nullptr;
    if (napi_set_named_property(env, obj, "estimate", est) != napi_ok) return nullptr;
    if (napi_set_element(env, arr, (uint32_t)i, obj) != napi_ok) return nullptr;
  }
  return arr;
}

// V7 screen: one FilterTable + one ZlibSizer, ~29 candidates ranked by
// full-stream zlib-6 size. Args: samples Buffer, width, height, bpp,
// optional switchPenaltyBits (default 16), optional trimmed (default false).
// Returns an array of { name, stream: Buffer, zlib6Bytes }.
napi_value ScreenCandidates(napi_env env, napi_callback_info info) {
  size_t argc = 6;
  napi_value args[6];
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok) return nullptr;
  if (argc < 4) return nullptr;
  napi_typedarray_type type;
  size_t length = 0;
  void* data = nullptr;
  napi_value arraybuffer;
  size_t byteOffset = 0;
  if (napi_get_typedarray_info(env, args[0], &type, &length, &data, &arraybuffer, &byteOffset) != napi_ok) return nullptr;
  if (type != napi_uint8_array || data == nullptr) return nullptr;
  int32_t width = 0, height = 0, bpp = 0;
  if (napi_get_value_int32(env, args[1], &width) != napi_ok) return nullptr;
  if (napi_get_value_int32(env, args[2], &height) != napi_ok) return nullptr;
  if (napi_get_value_int32(env, args[3], &bpp) != napi_ok) return nullptr;
  if (width <= 0 || height <= 0 || bpp <= 0) return nullptr;
  if (length < (size_t)width * (size_t)height * (size_t)bpp) return nullptr;
  int32_t switchPenaltyBits = 16;
  if (argc >= 5) napi_get_value_int32(env, args[4], &switchPenaltyBits);
  bool trimmed = false;
  if (argc >= 6) {
    bool b = false;
    if (napi_get_value_bool(env, args[5], &b) == napi_ok) trimmed = b;
  }
  std::vector<ScreenCandidate> cands = ::ScreenCandidates((const uint8_t*)data, width, height, bpp, (int)switchPenaltyBits, trimmed);
  napi_value arr;
  if (napi_create_array_with_length(env, cands.size(), &arr) != napi_ok) return nullptr;
  for (size_t i = 0; i < cands.size(); i++) {
    napi_value obj, buf, name, zb;
    void* bufData = nullptr;
    if (napi_create_buffer_copy(env, cands[i].stream.size(), cands[i].stream.data(), &bufData, &buf) != napi_ok) return nullptr;
    if (napi_create_string_utf8(env, cands[i].name.c_str(), NAPI_AUTO_LENGTH, &name) != napi_ok) return nullptr;
    if (napi_create_double(env, (double)cands[i].zlib6Bytes, &zb) != napi_ok) return nullptr;
    if (napi_create_object(env, &obj) != napi_ok) return nullptr;
    if (napi_set_named_property(env, obj, "name", name) != napi_ok) return nullptr;
    if (napi_set_named_property(env, obj, "stream", buf) != napi_ok) return nullptr;
    if (napi_set_named_property(env, obj, "zlib6Bytes", zb) != napi_ok) return nullptr;
    if (napi_set_element(env, arr, (uint32_t)i, obj) != napi_ok) return nullptr;
  }
  return arr;
}

} // namespace

// Band refiner (F3) for an image's raw samples. Args: samples Buffer,
// width, height, bpp, initFilters Buffer (one filter byte per row),
// optional level (zlib level for the size measurements, default 1).
// Returns the refined filtered stream as a Buffer.
napi_value BandRefine(napi_env env, napi_callback_info info) {
  size_t argc = 6;
  napi_value args[6];
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok) return nullptr;
  if (argc < 5) return nullptr;
  napi_typedarray_type type;
  size_t length = 0, flen = 0;
  void* data = nullptr;
  void* fdata = nullptr;
  napi_value arraybuffer;
  size_t byteOffset = 0;
  if (napi_get_typedarray_info(env, args[0], &type, &length, &data, &arraybuffer, &byteOffset) != napi_ok) return nullptr;
  if (type != napi_uint8_array || data == nullptr) return nullptr;
  int32_t width = 0, height = 0, bpp = 0;
  if (napi_get_value_int32(env, args[1], &width) != napi_ok) return nullptr;
  if (napi_get_value_int32(env, args[2], &height) != napi_ok) return nullptr;
  if (napi_get_value_int32(env, args[3], &bpp) != napi_ok) return nullptr;
  if (width <= 0 || height <= 0 || bpp <= 0) return nullptr;
  if (length < (size_t)width * (size_t)height * (size_t)bpp) return nullptr;
  if (napi_get_typedarray_info(env, args[4], &type, &flen, &fdata, &arraybuffer, &byteOffset) != napi_ok) return nullptr;
  if (type != napi_uint8_array || fdata == nullptr) return nullptr;
  if (flen < (size_t)height) return nullptr;
  int32_t level = 1;
  if (argc >= 6) napi_get_value_int32(env, args[5], &level);
  if (level < 1 || level > 9) level = 1;
  std::vector<uint8_t> stream = ::BandRefine((const uint8_t*)data, width, height, bpp,
                                             (const uint8_t*)fdata, flen, (int)level);
  napi_value buf;
  void* bufData = nullptr;
  if (napi_create_buffer_copy(env, stream.size(), stream.data(), &bufData, &buf) != napi_ok) return nullptr;
  return buf;
}

NAPI_MODULE_INIT() {
  napi_value fn;
  if (napi_create_function(env, "deflateOptimal", NAPI_AUTO_LENGTH, DeflateOptimal, nullptr, &fn) != napi_ok) return nullptr;
  if (napi_set_named_property(env, exports, "deflateOptimal", fn) != napi_ok) return nullptr;
  napi_value fn2;
  if (napi_create_function(env, "estimateCost", NAPI_AUTO_LENGTH, EstimateCost, nullptr, &fn2) != napi_ok) return nullptr;
  if (napi_set_named_property(env, exports, "estimateCost", fn2) != napi_ok) return nullptr;
  napi_value fn3;
  if (napi_create_function(env, "filterCandidates", NAPI_AUTO_LENGTH, FilterCandidates, nullptr, &fn3) != napi_ok) return nullptr;
  if (napi_set_named_property(env, exports, "filterCandidates", fn3) != napi_ok) return nullptr;
  napi_value fn4;
  if (napi_create_function(env, "bandRefine", NAPI_AUTO_LENGTH, BandRefine, nullptr, &fn4) != napi_ok) return nullptr;
  if (napi_set_named_property(env, exports, "bandRefine", fn4) != napi_ok) return nullptr;
  napi_value fn5;
  if (napi_create_function(env, "debugParse", NAPI_AUTO_LENGTH, DebugParse, nullptr, &fn5) != napi_ok) return nullptr;
  if (napi_set_named_property(env, exports, "debugParse", fn5) != napi_ok) return nullptr;
  napi_value fn6;
  if (napi_create_function(env, "screenCandidates", NAPI_AUTO_LENGTH, ScreenCandidates, nullptr, &fn6) != napi_ok) return nullptr;
  if (napi_set_named_property(env, exports, "screenCandidates", fn6) != napi_ok) return nullptr;
  napi_value fn7;
  if (napi_create_function(env, "recombineStreams", NAPI_AUTO_LENGTH, RecombineStreams, nullptr, &fn7) != napi_ok) return nullptr;
  if (napi_set_named_property(env, exports, "recombineStreams", fn7) != napi_ok) return nullptr;
  napi_value fn8;
  if (napi_create_function(env, "recombineLarge", NAPI_AUTO_LENGTH, RecombineLarge, nullptr, &fn8) != napi_ok) return nullptr;
  if (napi_set_named_property(env, exports, "recombineLarge", fn8) != napi_ok) return nullptr;
  return exports;
}
