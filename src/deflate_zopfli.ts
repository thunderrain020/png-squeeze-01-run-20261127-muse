// deflate_zopfli.ts — dual-engine DEFLATE, V2.
// Engine A (node:zlib level 9) and Engine B (pure-JS optimal parsing).
// Deterministic: all budgets are fixed functions of the input size.
import { deflateSync, inflateSync } from 'node:zlib';
import { adler32 } from './png_io.ts';

// ---- DEFLATE length / distance tables (RFC 1951) ----
export const LEN_BASE = [3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258];
export const LEN_EXTRA = [0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0];
export const DIST_BASE = [1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577];
export const DIST_EXTRA = [0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13];

/** Length symbol index (0..28) for a match length 3..258. */
export const LEN_SYM_OF_LEN = (() => {
  const t = new Uint8Array(259);
  for (let s = 0; s < 29; s++) {
    const lo = LEN_BASE[s];
    const hi = s === 28 ? 258 : LEN_BASE[s] + ((1 << LEN_EXTRA[s]) - 1);
    for (let l = lo; l <= hi; l++) t[l] = s;
  }
  return t;
})();

/** Distance symbol index (0..29) for a distance 1..32768. */
export const DIST_SYM_OF_DIST = (() => {
  const t = new Uint8Array(32769);
  for (let s = 0; s < 30; s++) {
    const lo = DIST_BASE[s];
    const hi = s === 29 ? 32768 : DIST_BASE[s] + ((1 << DIST_EXTRA[s]) - 1);
    for (let d = lo; d <= hi; d++) t[d] = s;
  }
  return t;
})();

/** Fixed-Huffman literal/length code lengths (RFC 1951 section 3.2.6). */
export const FIXED_LIT_LEN = (() => {
  const t = new Uint8Array(288);
  for (let i = 0; i < 144; i++) t[i] = 8;
  for (let i = 144; i < 256; i++) t[i] = 9;
  for (let i = 256; i < 280; i++) t[i] = 7;
  for (let i = 280; i < 288; i++) t[i] = 8;
  return t;
})();

// ---- Huffman code lengths ----
/**
 * Optimal (length-limited) Huffman code lengths for `freq` (Uint32Array),
 * max `maxBits` bits. Two-queue Huffman tree, then zlib's overflow
 * redistribution and reassignment by frequency. Returns lengths (0 = unused).
 * Validated by property test (700 skewed random distributions, n = 19/30/286,
 * maxBits 7/15): Kraft sum exactly 1, no length over maxBits, cost inside
 * the Huffman redundancy bound (entropy <= cost <= entropy + total).
 */
export function huffmanLengths(freq: Uint32Array, maxBits: number): Uint8Array {
  const n = freq.length;
  const lens = new Uint8Array(n);
  let used = 0;
  for (let i = 0; i < n; i++) if (freq[i] > 0) used++;
  if (used === 0) return lens;
  if (used === 1) {
    for (let i = 0; i < n; i++) if (freq[i] > 0) lens[i] = 1;
    return lens;
  }
  // Leaves sorted by frequency (two-queue method).
  const leaves: number[] = [];
  for (let i = 0; i < n; i++) if (freq[i] > 0) leaves.push(i);
  leaves.sort((a, b) => freq[a] - freq[b] || a - b);
  // Nodes: index < n are leaves; internal nodes stored in arrays.
  const nodeFreq: number[] = [];
  const nodeLeft: number[] = [];
  const nodeRight: number[] = [];
  const nodeDepth: number[] = [];
  for (let i = 0; i < n; i++) {
    nodeFreq[i] = freq[i];
    nodeLeft[i] = -1;
    nodeRight[i] = -1;
    nodeDepth[i] = 0;
  }
  let next = n;
  const q: number[] = [...leaves];
  let qh = 0;
  // Merge queue (internal nodes, in nondecreasing frequency order).
  const mq: number[] = [];
  let mh = 0;
  const takeSmallest = (): number => {
    if (mh < mq.length && (qh >= q.length || nodeFreq[mq[mh]] <= nodeFreq[q[qh]])) return mq[mh++];
    return q[qh++];
  };
  while (q.length - qh + (mq.length - mh) > 1) {
    const a = takeSmallest();
    const b = takeSmallest();
    nodeFreq[next] = nodeFreq[a] + nodeFreq[b];
    nodeLeft[next] = a;
    nodeRight[next] = b;
    nodeDepth[next] = 0;
    mq.push(next);
    next++;
  }
  const root = mq.length > 0 ? mq[mq.length - 1] : q[q.length - 1];
  // Depths by DFS.
  const stack: Array<[number, number]> = [[root, 0]];
  const depthOf = new Int16Array(next);
  while (stack.length > 0) {
    const [node, d] = stack.pop() as [number, number];
    depthOf[node] = d;
    if (nodeLeft[node] !== -1) {
      stack.push([nodeLeft[node], d + 1]);
      stack.push([nodeRight[node], d + 1]);
    }
  }
  for (const s of leaves) lens[s] = depthOf[s];
  // Length limiting (zlib's gen_bitlen overflow fix). The overflow count
  // covers EVERY tree node deeper than maxBits (leaves and internal nodes
  // alike): only with that count does the redistribution remove exactly
  // the Kraft excess of capping, leaving a complete (Kraft == 1) code.
  let overflow = 0;
  for (let node = 0; node < next; node++) if (depthOf[node] > maxBits) overflow++;
  const blCount = new Int32Array(maxBits + 1);
  for (const s of leaves) {
    if (lens[s] > maxBits) lens[s] = maxBits;
    blCount[lens[s]]++;
  }
  if (overflow > 0) {
    // Move overflow down: repeatedly take from the longest non-empty level.
    do {
      let m = maxBits - 1;
      while (blCount[m] === 0) m--;
      blCount[m]--;
      blCount[m + 1] += 2;
      blCount[maxBits]--;
      overflow -= 2;
    } while (overflow > 0);
    // Reassign lengths: most frequent symbols get the shortest lengths.
    const byFreq = [...leaves].sort((a, b) => freq[b] - freq[a] || a - b);
    let k = 0;
    for (let bits = 1; bits <= maxBits; bits++) {
      for (let j = 0; j < blCount[bits]; j++) lens[byFreq[k++]] = bits;
    }
  }
  return lens;
}

/** Canonical Huffman codes for `lens`: codes[symbol] and the lengths. */
export function canonicalCodes(lens: Uint8Array): { codes: Uint32Array; lens: Uint8Array } {
  const maxBits = Math.max(1, ...lens);
  const blCount = new Int32Array(maxBits + 1);
  for (let i = 0; i < lens.length; i++) if (lens[i] > 0) blCount[lens[i]]++;
  const nextCode = new Int32Array(maxBits + 1);
  let code = 0;
  for (let bits = 1; bits <= maxBits; bits++) {
    code = (code + blCount[bits - 1]) << 1;
    nextCode[bits] = code;
  }
  const codes = new Uint32Array(lens.length);
  for (let i = 0; i < lens.length; i++) {
    const len = lens[i];
    if (len > 0) codes[i] = nextCode[len]++;
  }
  return { codes, lens };
}

// ---- Bit writer (LSB-first, as DEFLATE packs) ----
export class BitWriter {
  buf: Uint8Array;
  pos: number; // bit position
  constructor(capacity: number) {
    this.buf = new Uint8Array(capacity);
    this.pos = 0;
  }
  /** Write a Huffman `code` of `len` bits, most-significant bit first (RFC 1951 packs Huffman codes MSB-first). */
  write(code: number, len: number): void {
    let p = this.pos;
    for (let i = len - 1; i >= 0; i--) {
      if ((code >>> i) & 1) this.buf[p >>> 3] |= 1 << (p & 7);
      p++;
    }
    this.pos = p;
  }
  /** Write `len` bits of value, least-significant bit first (header fields and extra bits). */
  writeBits(value: number, len: number): void {
    let p = this.pos;
    for (let i = 0; i < len; i++) {
      if ((value >>> i) & 1) this.buf[p >>> 3] |= 1 << (p & 7);
      p++;
    }
    this.pos = p;
  }
  alignByte(): void {
    this.pos = (this.pos + 7) & ~7;
  }
  bytes(): Uint8Array {
    return this.buf.subarray(0, (this.pos + 7) >>> 3);
  }
}

// ---- LZ77 hash-chain match finder (sublen milestones) ----
/** Milestones per position (at most MIL_PER_POS): increasing lengths, each at the smallest distance achieving at least that length. */
export const MIL_PER_POS = 6;

export interface Matches {
  /** Milestone lengths, MIL_PER_POS per position at [i*MIL_PER_POS + r]. */
  milLen: Uint16Array;
  /** Milestone distances, MIL_PER_POS per position at [i*MIL_PER_POS + r]. */
  milDist: Uint16Array;
  /** Number of milestones at position i (0..MIL_PER_POS). */
  nMil: Uint8Array;
}

/**
 * Matches at every position as Zopfli's `sublen` milestones: walking the
 * 3-byte hash chain most-recent-first, each candidate that beats every
 * length seen so far is a milestone (length, distance). Milestone r covers
 * lengths (prevLen, milLen] at distance milDist — the smallest distance
 * achieving at least that length. The first MIL_PER_POS-1 slots hold the
 * earliest milestones; the last slot always holds the LONGEST match found,
 * so the longest is never lost when a position has many milestones.
 * A `same[]` run-length table skips the common prefix of long runs, so
 * deep chains stay affordable. Chain budget: when a match >= goodLen is
 * found the REMAINING budget quarters (chain >>= 2) instead of stopping
 * outright — the search keeps looking for longer matches at larger
 * distances without the 13x slowdown of removing the break entirely.
 * Deterministic: fixed budgets only.
 */
export function findMatches(data: Uint8Array, maxChain: number, goodLen: number, hashBytes = 3, breakLen = 0, hashBits = 17): Matches {
  const n = data.length;
  // 17-bit hash (131,072 buckets): on i003's stream it cuts the chain
  // walk ~11% vs a 15-bit hash — the chains are mostly genuine repeats
  // of the same 3-byte pattern, not collisions, so a wider hash only
  // trims the false-collision tail.
  const hashSize = 1 << hashBits;
  const hashMask = hashSize - 1;
  const hashAt = (i: number): number => {
    if (hashBytes === 4) {
      const b3 = i + 3 < n ? data[i + 3] : 0;
      return ((data[i] << 12) ^ (data[i + 1] << 8) ^ (data[i + 2] << 4) ^ b3) & hashMask;
    }
    return ((data[i] << 10) ^ (data[i + 1] << 5) ^ data[i + 2]) & hashMask;
  };
  const head = new Int32Array(hashSize).fill(-1);
  const prev = new Int32Array(n);
  for (let i = 0; i < n; i++) {
    const h = i + 2 < n ? hashAt(i) : 0;
    prev[i] = head[h];
    head[h] = i;
  }
  // same[i]: length of the run of data[i] starting at i, capped at 258.
  const same = new Uint16Array(n + 1);
  for (let i = n - 1; i >= 0; i--) {
    same[i] = data[i] === data[i + 1] ? Math.min(same[i + 1] + 1, 258) : 1;
  }
  const milLen = new Uint16Array(n * MIL_PER_POS);
  const milDist = new Uint16Array(n * MIL_PER_POS);
  const nMil = new Uint8Array(n);
  for (let i = 0; i < n - 2; i++) {
    const maxLen = Math.min(258, n - i);
    let bl = 0;
    let nr = 0;
    let hasLongest = false;
    let j = prev[i];
    let chain = maxChain;
    while (j >= 0 && chain-- > 0) {
      const dist = i - j;
      if (dist > 32768) break;
      // Quick reject: this candidate cannot beat the longest so far, and
      // every shorter length it could offer is already covered at a
      // smaller distance (chain order is most-recent-first).
      if (bl > 0 && bl < maxLen && data[j + bl] !== data[i + bl]) {
        j = prev[j];
        continue;
      }
      let len = 0;
      // Skip a shared run prefix (same[]), then compare the rest.
      if (same[i] > 2 && data[j] === data[i]) {
        const s = Math.min(same[i], same[j]);
        if (s >= maxLen) {
          len = maxLen;
        } else {
          len = s;
          while (len < maxLen && data[j + len] === data[i + len]) len++;
        }
      } else {
        while (len < maxLen && data[j + len] === data[i + len]) len++;
      }
      if (len >= 3 && len > bl) {
        bl = len;
        if (nr < MIL_PER_POS - 1) {
          milLen[i * MIL_PER_POS + nr] = len;
          milDist[i * MIL_PER_POS + nr] = dist;
          nr++;
        } else {
          // Longest slot: always the longest match found so far.
          milLen[i * MIL_PER_POS + MIL_PER_POS - 1] = len;
          milDist[i * MIL_PER_POS + MIL_PER_POS - 1] = dist;
          hasLongest = true;
        }
        // Nothing can beat the longest possible match: stop the walk.
        if (len >= maxLen) break;
        if (breakLen > 0 && len >= breakLen) break;
        if (len >= goodLen) chain >>= 2;
      }
      j = prev[j];
    }
    nMil[i] = nr + (hasLongest ? 1 : 0);
  }
  return { milLen, milDist, nMil };
}

// ---- Cost model ----
export interface CostModel {
  litCost: Int32Array; // 256 entries, bits per literal byte
  lenSymBits: Int32Array; // 29 entries, bits per length symbol (incl. extra bits)
  distCost: Int32Array; // 32769 entries, bits per distance
}

/** Cost model from literal/length and distance Huffman lengths. */
export function costModelFromLengths(litLens: Uint8Array, distLens: Uint8Array): CostModel {
  const litCost = new Int32Array(256);
  for (let i = 0; i < 256; i++) litCost[i] = litLens[i] > 0 ? litLens[i] : 12;
  const lenSymBits = new Int32Array(29);
  for (let s = 0; s < 29; s++) {
    const lb = litLens[257 + s] > 0 ? litLens[257 + s] : 12;
    lenSymBits[s] = lb + LEN_EXTRA[s];
  }
  const distCost = new Int32Array(32769);
  for (let d = 1; d <= 32768; d++) {
    const s = DIST_SYM_OF_DIST[d];
    const db = distLens[s] > 0 ? distLens[s] : 12;
    distCost[d] = db + DIST_EXTRA[s];
  }
  return { litCost, lenSymBits, distCost };
}

/** Fixed-Huffman cost model (first iteration's seed). */
export function fixedCostModel(): CostModel {
  const distLens = new Uint8Array(30).fill(5);
  return costModelFromLengths(FIXED_LIT_LEN, distLens);
}

/**
 * Second basin seed: literal costs from Laplace-smoothed raw byte
 * frequencies, length symbols rare (all count 1), distances flat 5 bits.
 * Measured (2026-11-27): converges to a much better local optimum than
 * the fixed seed on rich/alpha streams (i006 -9,652 B, i003 -2,878 B with
 * full block-cost accounting; worse on i004 +2,122 B, ~neutral elsewhere),
 * so both basins run and the minimum is kept.
 */
export function laplaceCostModel(data: Uint8Array): CostModel {
  const counts = new Uint32Array(256);
  for (let i = 0; i < data.length; i++) counts[data[i]]++;
  const lf = new Uint32Array(286);
  for (let i = 0; i < 256; i++) lf[i] = counts[i] + 1;
  lf[256] = 1;
  for (let s = 0; s < 29; s++) lf[257 + s] = 1;
  return costModelFromLengths(huffmanLengths(lf, 15), new Uint8Array(30).fill(5));
}

// ---- DP shortest-path parser ----
export interface Parse {
  /** Per symbol: literal byte (0..255) or -1 for a match. */
  lit: Int16Array;
  /** Match length per symbol (0 for literals). */
  len: Uint16Array;
  /** Match distance per symbol (0 for literals). */
  dist: Uint16Array;
  count: number;
  /** Total bit cost of the parse (excl. block headers / end symbols). */
  bits: number;
}

/**
 * DP parse of `data[bs..be)` under `model`, reusing the globally cached
 * matches (milestones whose lengths are capped at be - i, so no symbol
 * crosses the range end). Relaxations per position: the literal, plus,
 * for each milestone range, the range's shortest length and every
 * length-symbol boundary inside it — so a parse can land mid-match at a
 * boundary that sets up a better following match. Returns the optimal
 * symbol sequence by backtracking.
 */
export function dpParseRange(data: Uint8Array, m: Matches, model: CostModel, bs: number, be: number): Parse {
  const n = be - bs;
  const INF = 0x3f3f3f3f;
  const cost = new Int32Array(n + 1).fill(INF);
  const from = new Int32Array(n + 1);
  const chLen = new Uint16Array(n + 1);
  const chDist = new Uint16Array(n + 1);
  cost[0] = 0;
  const { litCost, lenSymBits, distCost } = model;
  const { milLen, milDist, nMil } = m;
  for (let i = bs; i < be; i++) {
    const k = i - bs;
    const ci = cost[k];
    // Literal.
    const cl = ci + litCost[data[i]];
    if (cl < cost[k + 1]) {
      cost[k + 1] = cl;
      from[k + 1] = k;
      chLen[k + 1] = 1;
      chDist[k + 1] = 0;
    }
    // Matches: relax every milestone range. Milestone r covers lengths
    // (prevLen, milLen] at distance milDist — the smallest distance
    // achieving at least that length.
    const nr = nMil[i];
    let prevLen = 0;
    for (let r = 0; r < nr; r++) {
      let L = milLen[i * MIL_PER_POS + r];
      const D = milDist[i * MIL_PER_POS + r];
      if (L > be - i) L = be - i;
      if (L <= prevLen) {
        prevLen = milLen[i * MIL_PER_POS + r];
        continue;
      }
      const base = ci + distCost[D];
      // Shortest length in this range (same distance, may land better).
      // A match shorter than 3 bytes is not encodable (same class as the
      // len-2 symbol bug fixed below): the literal edge already covers
      // the k+1 step, so never relax a length-1/2 "match" here.
      const first = prevLen + 1;
      if (first >= 3 && first < L) {
        const cc = base + lenSymBits[LEN_SYM_OF_LEN[first]];
        const j = k + first;
        if (cc < cost[j]) {
          cost[j] = cc;
          from[j] = k;
          chLen[j] = first;
          chDist[j] = D;
        }
      }
      // Every length-symbol boundary in this range, at BOTH ends of the
      // symbol's span: the longest length (furthest landing) and the
      // shortest (a different landing that can set up a better following
      // match). Only symbols whose span intersects (prevLen, L] can
      // relax anything; the loop below used to scan all 29 and skip.
      const symLo = LEN_SYM_OF_LEN[prevLen + 1];
      const symHi = LEN_SYM_OF_LEN[L];
      for (let s = symLo; s <= symHi; s++) {
        const lo = LEN_BASE[s];
        const hi = LEN_BASE[s] + ((1 << LEN_EXTRA[s]) - 1);
        const l = L < hi ? L : hi;
        if (l <= prevLen) continue;
        // A match shorter than 3 bytes is not encodable in DEFLATE: near
        // a block end the clamped L can be 1 or 2, and relaxing it would
        // record a length-2 "match" that the emitter writes as length 3,
        // corrupting the stream (found 2026-11-27 in the C++ port on i006
        // ms-fwd-4). The literal edge already covers the k+1 step.
        if (l < 3) continue;
        const cc = base + lenSymBits[s];
        const j = k + l;
        if (cc < cost[j]) {
          cost[j] = cc;
          from[j] = k;
          chLen[j] = l;
          chDist[j] = D;
        }
        if (lo > prevLen && lo < l) {
          const cc2 = base + lenSymBits[s];
          const j2 = k + lo;
          if (cc2 < cost[j2]) {
            cost[j2] = cc2;
            from[j2] = k;
            chLen[j2] = lo;
            chDist[j2] = D;
          }
        }
      }
      prevLen = milLen[i * MIL_PER_POS + r];
    }
  }
  // Backtrack.
  const lit = new Int16Array(n);
  const len = new Uint16Array(n);
  const dist = new Uint16Array(n);
  let count = 0;
  let j = n;
  while (j > 0) {
    const i = from[j];
    const l = chLen[j];
    const d = chDist[j];
    if (l === 1) {
      lit[count] = data[bs + i];
      len[count] = 0;
      dist[count] = 0;
    } else {
      lit[count] = -1;
      len[count] = l;
      dist[count] = d;
    }
    count++;
    j = i;
  }
  // Reverse in place.
  for (let a = 0, b = count - 1; a < b; a++, b--) {
    const tl = lit[a];
    lit[a] = lit[b];
    lit[b] = tl;
    const tn = len[a];
    len[a] = len[b];
    len[b] = tn;
    const td = dist[a];
    dist[a] = dist[b];
    dist[b] = td;
  }
  return { lit: lit.subarray(0, count), len: len.subarray(0, count), dist: dist.subarray(0, count), count, bits: cost[n] };
}

/** DP parse of the whole `data` under `model`. */
export function dpParse(data: Uint8Array, m: Matches, model: CostModel): Parse {
  return dpParseRange(data, m, model, 0, data.length);
}

/** Symbol frequencies of a parse range [s, e), plus extra bits and byte length. */
export function rangeFreqs(p: Parse, s: number, e: number): { litFreq: Uint32Array; distFreq: Uint32Array; extraBits: number; byteLen: number } {
  const litFreq = new Uint32Array(286);
  const distFreq = new Uint32Array(30);
  let extraBits = 0;
  let byteLen = 0;
  for (let i = s; i < e; i++) {
    if (p.lit[i] >= 0) {
      litFreq[p.lit[i]]++;
      byteLen++;
    } else {
      litFreq[257 + LEN_SYM_OF_LEN[p.len[i]]]++;
      distFreq[DIST_SYM_OF_DIST[p.dist[i]]]++;
      extraBits += LEN_EXTRA[LEN_SYM_OF_LEN[p.len[i]]] + DIST_EXTRA[DIST_SYM_OF_DIST[p.dist[i]]];
      byteLen += p.len[i];
    }
  }
  litFreq[256]++; // end-of-block symbol
  return { litFreq, distFreq, extraBits, byteLen };
}

// ---- Dynamic Huffman block header ----

/** RLE-encode a code-length sequence into CL symbols 0..18 + extra values. */
export function rleCodeLengths(lens: Uint8Array): { syms: number[]; extras: number[] } {
  const syms: number[] = [];
  const extras: number[] = [];
  let i = 0;
  while (i < lens.length) {
    const v = lens[i];
    if (v === 0) {
      let run = 1;
      while (i + run < lens.length && lens[i + run] === 0) run++;
      let r = run;
      while (r >= 11) {
        const take = Math.min(r, 138);
        syms.push(18);
        extras.push(take - 11);
        r -= take;
      }
      if (r >= 3) {
        syms.push(17);
        extras.push(r - 3);
        r = 0;
      }
      while (r-- > 0) {
        syms.push(0);
        extras.push(0);
      }
      i += run;
    } else {
      syms.push(v);
      extras.push(0);
      let run = 1;
      while (i + run < lens.length && lens[i + run] === v) run++;
      let r = run - 1;
      while (r >= 3) {
        const take = Math.min(r, 6);
        syms.push(16);
        extras.push(take - 3);
        r -= take;
      }
      while (r-- > 0) {
        syms.push(v);
        extras.push(0);
      }
      i += run;
    }
  }
  return { syms, extras };
}

/** The order the 19 code-length code lengths are written in. */
export const CL_ORDER = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15];
const CL_EXTRA_BITS: Record<number, number> = { 16: 2, 17: 3, 18: 7 };

export interface DynHeader {
  bits: number;
  hlit: number;
  hdist: number;
  hclen: number;
  clLens: Uint8Array;
  rle: { syms: number[]; extras: number[] };
}

/**
 * Exact bit cost of a dynamic block's header for `litLens`/`distLens`,
 * plus the pieces the emitter reuses (HLIT/HDIST/HCLEN, CL lengths, RLE).
 */
export function dynamicHeader(litLens: Uint8Array, distLens: Uint8Array): DynHeader {
  let hlit = 257;
  for (let i = 285; i >= 257; i--) if (litLens[i] > 0) { hlit = i + 1; break; }
  let hdist = 1;
  for (let i = 29; i >= 1; i--) if (distLens[i] > 0) { hdist = i + 1; break; }
  const seq = new Uint8Array(hlit + hdist);
  seq.set(litLens.subarray(0, hlit), 0);
  seq.set(distLens.subarray(0, hdist), hlit);
  // Trim trailing zeros (keep at least 257 + 1 lengths).
  let seqLen = seq.length;
  while (seqLen > 258 && seq[seqLen - 1] === 0) seqLen--;
  const rle = rleCodeLengths(seq.subarray(0, seqLen));
  const clFreq = new Uint32Array(19);
  for (const s of rle.syms) clFreq[s]++;
  const clLens = huffmanLengths(clFreq, 7);
  let hclen = 4;
  for (let i = 18; i >= 4; i--) {
    if (clLens[CL_ORDER[i]] > 0) {
      hclen = i + 1;
      break;
    }
  }
  let bits = 14 + 3 * hclen;
  for (let k = 0; k < rle.syms.length; k++) {
    bits += clLens[rle.syms[k]] + (CL_EXTRA_BITS[rle.syms[k]] ?? 0);
  }
  return { bits, hlit, hdist, hclen, clLens, rle };
}

/** Conservative bit cost of storing `n` raw bytes (worst-case 7 pad bits per 64 KiB chunk). */
function storedBitsFor(n: number): number {
  const chunks = Math.max(1, Math.ceil(n / 65535));
  return chunks * (3 + 7 + 32) + 8 * n;
}

/**
 * Exact bit cost of a symbol range as one dynamic block, one fixed block,
 * and one stored block. Unlike V1, this INCLUDES the length/distance
 * extra bits (they were omitted before: harmless for split and
 * dynamic-vs-fixed choices, since extra bits are constant for a fixed
 * parse, but wrong for comparing parses and for stored-vs-Huffman).
 */
export function blockCosts(p: Parse, s: number, e: number): {
  dynamic: number;
  fixed: number;
  stored: number;
  litLens: Uint8Array;
  distLens: Uint8Array;
} {
  const { litFreq, distFreq, extraBits, byteLen } = rangeFreqs(p, s, e);
  let litLens = huffmanLengths(litFreq, 15);
  let distLens = huffmanLengths(distFreq, 15);
  // A dynamic block needs at least one distance code.
  let hasDist = false;
  for (let i = 0; i < 30; i++) if (distFreq[i] > 0) hasDist = true;
  if (!hasDist) {
    distLens = new Uint8Array(30);
    distLens[0] = 1;
  }
  const header = dynamicHeader(litLens, distLens);
  let dataBits = litLens[256] + extraBits; // end-of-block symbol + extra bits
  for (let i = 0; i < 286; i++) if (litFreq[i] > 0) dataBits += litFreq[i] * litLens[i];
  for (let i = 0; i < 30; i++) if (distFreq[i] > 0) dataBits += distFreq[i] * distLens[i];
  const dynamic = 3 + header.bits + dataBits;
  let fixedBits = FIXED_LIT_LEN[256] + extraBits;
  for (let i = 0; i < 286; i++) if (litFreq[i] > 0) fixedBits += litFreq[i] * FIXED_LIT_LEN[i];
  for (let i = 0; i < 30; i++) if (distFreq[i] > 0) fixedBits += distFreq[i] * 5;
  return { dynamic, fixed: 3 + fixedBits, stored: storedBitsFor(byteLen), litLens, distLens };
}

/** Exact total bits of one parse emitted as a single block (excl. the 48-bit zlib wrapper). */
function exactParseBits(p: Parse): number {
  const bc = blockCosts(p, 0, p.count);
  return Math.min(bc.dynamic, bc.fixed, bc.stored);
}

/** Exact total bits of a parse emitted in `blocks` (incl. the 48-bit zlib wrapper). */
function exactTotalBits(p: Parse, blocks: Array<[number, number]>): number {
  let bits = 48;
  for (const [s, e] of blocks) {
    const bc = blockCosts(p, s, e);
    bits += Math.min(bc.dynamic, bc.fixed, bc.stored);
  }
  return bits;
}

/**
 * Split a parse's symbol sequence into blocks by exact cost: at each node,
 * try the midpoint plus a grid of candidate split points (every
 * max(minSize, span/16) symbols) and split at the point whose two halves'
 * exact single-block costs beat the whole range's, then recurse into both
 * halves. Deterministic, bounded depth / minimum size / at most 15 blocks.
 */
export function splitBlocks(p: Parse, maxDepth: number, minSize: number, maxBlocks = 15): Array<[number, number]> {
  const cache = new Map<string, number>();
  const costOf = (s: number, e: number): number => {
    const key = s + ',' + e;
    let v = cache.get(key);
    if (v === undefined) {
      const bc = blockCosts(p, s, e);
      v = Math.min(bc.dynamic, bc.fixed, bc.stored);
      cache.set(key, v);
    }
    return v;
  };
  const out: Array<[number, number]> = [];
  const rec = (s: number, e: number, depth: number): void => {
    const whole = costOf(s, e);
    if (depth === 0 || e - s < minSize * 2) {
      out.push([s, e]);
      return;
    }
    const span = e - s;
    const step = Math.max(minSize, Math.floor(span / 16));
    const cands = new Set<number>();
    cands.add((s + e) >> 1);
    for (let mid = s + step; mid < e; mid += step) cands.add(mid);
    let bestMid = -1;
    let bestBits = whole;
    for (const mid of cands) {
      if (mid - s < minSize || e - mid < minSize) continue;
      const bits = costOf(s, mid) + costOf(mid, e);
      if (bits < bestBits) {
        bestBits = bits;
        bestMid = mid;
      }
    }
    if (bestMid < 0) {
      out.push([s, e]);
      return;
    }
    rec(s, bestMid, depth - 1);
    rec(bestMid, e, depth - 1);
  };
  rec(0, p.count, maxDepth);
  // At most maxBlocks blocks: merge the adjacent pair whose merge costs least.
  while (out.length > maxBlocks) {
    let bestI = 0;
    let bestExtra = Infinity;
    for (let i = 0; i + 1 < out.length; i++) {
      const merged = costOf(out[i][0], out[i + 1][1]);
      const extra = merged - costOf(out[i][0], out[i][1]) - costOf(out[i + 1][0], out[i + 1][1]);
      if (extra < bestExtra) {
        bestExtra = extra;
        bestI = i;
      }
    }
    out.splice(bestI, 2, [out[bestI][0], out[bestI + 1][1]]);
  }
  return out;
}

/**
 * Re-parse each block of a split parse with that block's own Huffman cost
 * model (one local pass over the block's byte range, using the GLOBAL
 * match table so matches may still reference bytes before the block).
 * One pass is enough: the model comes from the global parse's block
 * frequencies, which are already near-converged, and refinement passes
 * cost a full DP each for a few bits.
 * Returns the concatenated parse and its new symbol ranges per block.
 */
function reparseBlocks(data: Uint8Array, m: Matches, parse: Parse, blocks: Array<[number, number]>): { parse: Parse; ranges: Array<[number, number]> } {
  const outLit: number[] = [];
  const outLen: number[] = [];
  const outDist: number[] = [];
  const ranges: Array<[number, number]> = [];
  let totalBits = 0;
  let byteAt = 0;
  for (const [s, e] of blocks) {
    let bytes = 0;
    for (let i = s; i < e; i++) bytes += parse.lit[i] >= 0 ? 1 : parse.len[i];
    const bs = byteAt;
    const be = byteAt + bytes;
    byteAt = be;
    const f0 = rangeFreqs(parse, s, e);
    let model = costModelFromLengths(huffmanLengths(f0.litFreq, 15), huffmanLengths(f0.distFreq, 15));
    const bp = dpParseRange(data, m, model, bs, be);
    totalBits += bp.bits;
    const start = outLit.length;
    for (let i = 0; i < bp.count; i++) {
      outLit.push(bp.lit[i]);
      outLen.push(bp.len[i]);
      outDist.push(bp.dist[i]);
    }
    ranges.push([start, outLit.length]);
  }
  const count = outLit.length;
  return {
    parse: {
      lit: Int16Array.from(outLit),
      len: Uint16Array.from(outLen),
      dist: Uint16Array.from(outDist),
      count,
      bits: totalBits,
    },
    ranges,
  };
}

// ---- Emission ----

function emitDynamicHeader(w: BitWriter, litLens: Uint8Array, distLens: Uint8Array, header: DynHeader): void {
  w.writeBits(header.hlit - 257, 5);
  w.writeBits(header.hdist - 1, 5);
  w.writeBits(header.hclen - 4, 4);
  const { codes: clCodes } = canonicalCodes(header.clLens);
  for (let i = 0; i < header.hclen; i++) {
    w.writeBits(header.clLens[CL_ORDER[i]], 3);
  }
  for (let k = 0; k < header.rle.syms.length; k++) {
    const s = header.rle.syms[k];
    w.write(clCodes[s], header.clLens[s]);
    const eb = CL_EXTRA_BITS[s] ?? 0;
    if (eb > 0) w.writeBits(header.rle.extras[k], eb);
  }
}

function emitSymbols(w: BitWriter, p: Parse, s: number, e: number, litCodes: Uint32Array, litLens: Uint8Array, distCodes: Uint32Array, distLens: Uint8Array): void {
  for (let i = s; i < e; i++) {
    if (p.lit[i] >= 0) {
      const b = p.lit[i];
      w.write(litCodes[b], litLens[b]);
    } else {
      const l = p.len[i];
      const ls = LEN_SYM_OF_LEN[l];
      const sym = 257 + ls;
      w.write(litCodes[sym], litLens[sym]);
      if (LEN_EXTRA[ls] > 0) w.writeBits(l - LEN_BASE[ls], LEN_EXTRA[ls]);
      const d = p.dist[i];
      const ds = DIST_SYM_OF_DIST[d];
      w.write(distCodes[ds], distLens[ds]);
      if (DIST_EXTRA[ds] > 0) w.writeBits(d - DIST_BASE[ds], DIST_EXTRA[ds]);
    }
  }
  w.write(litCodes[256], litLens[256]); // end of block
}

/** Emit one block's byte range as stored (uncompressed) DEFLATE blocks. */
function emitStored(w: BitWriter, data: Uint8Array, bs: number, be: number, isFinal: boolean): void {
  let pos = bs;
  do {
    const len = Math.min(65535, be - pos);
    const last = pos + len >= be;
    w.writeBits(isFinal && last ? 1 : 0, 1);
    w.writeBits(0, 2); // BTYPE stored
    w.alignByte();
    w.writeBits(len, 16);
    w.writeBits(~len & 0xffff, 16);
    const at = w.pos >>> 3;
    w.buf.set(data.subarray(pos, pos + len), at);
    w.pos += len * 8;
    pos += len;
  } while (pos < be);
}

/** Emit one block's symbols as dynamic, fixed, or stored — whichever is strictly smallest. */
function emitBlock(w: BitWriter, p: Parse, s: number, e: number, isFinal: boolean, data: Uint8Array, bs: number, be: number): void {
  const { dynamic, fixed, stored, litLens, distLens } = blockCosts(p, s, e);
  if (stored <= dynamic && stored <= fixed) {
    emitStored(w, data, bs, be, isFinal);
    return;
  }
  if (dynamic <= fixed) {
    w.writeBits(isFinal ? 1 : 0, 1);
    w.writeBits(2, 2); // dynamic
    const header = dynamicHeader(litLens, distLens);
    emitDynamicHeader(w, litLens, distLens, header);
    const { codes: litCodes } = canonicalCodes(litLens);
    const { codes: distCodes } = canonicalCodes(distLens);
    emitSymbols(w, p, s, e, litCodes, litLens, distCodes, distLens);
  } else {
    w.writeBits(isFinal ? 1 : 0, 1);
    w.writeBits(1, 2); // fixed
    const { codes: litCodes } = canonicalCodes(FIXED_LIT_LEN);
    const distLensF = new Uint8Array(30).fill(5);
    const { codes: distCodes } = canonicalCodes(distLensF);
    emitSymbols(w, p, s, e, litCodes, FIXED_LIT_LEN, distCodes, distLensF);
  }
}

/** A stored (uncompressed) zlib stream of `data` — the fallback when nothing compresses. */
export function storedZlib(data: Uint8Array): Uint8Array {
  const blocks = Math.max(1, Math.ceil(data.length / 65535));
  const out = new Uint8Array(2 + data.length + 5 * blocks + 4);
  out[0] = 0x78;
  out[1] = 0x01;
  let at = 2;
  for (let k = 0; k < blocks; k++) {
    const from = k * 65535;
    const len = Math.min(65535, data.length - from);
    out[at] = k === blocks - 1 ? 1 : 0;
    out[at + 1] = len & 0xff;
    out[at + 2] = len >>> 8;
    out[at + 3] = ~len & 0xff;
    out[at + 4] = (~len >>> 8) & 0xff;
    out.set(data.subarray(from, from + len), at + 5);
    at += 5 + len;
  }
  new DataView(out.buffer).setUint32(at, adler32(data));
  return out;
}

// ---- Native engine (N-API addon, with pure-TS fallback) ----
// The addon is a port of deflateOptimal below (same algorithm, same
// budgets when given the same opts — byte-identical output in testing).
// It loads lazily; any load failure, null result, or inflate mismatch
// falls back to the pure-TS engine. The addon is a prebuilt .node in
// the repository (N-API stable ABI, so it loads on Node 22 and Node 24).
import { createRequire } from 'node:module';

interface NativeAddon {
  deflateOptimal: (data: Uint8Array, opts: OptimalOpts) => Uint8Array | null;
  bandRefine?: (samples: Uint8Array, width: number, height: number, bpp: number, initFilters: Uint8Array, level?: number) => Uint8Array | null;
  screenCandidates?: (samples: Uint8Array, width: number, height: number, bpp: number, switchPenaltyBits?: number, trimmed?: boolean) => Array<{ name: string; stream: Uint8Array; zlib6Bytes: number }> | null;
  recombineStreams?: (plans: Uint8Array[], bandH: number, rowBytes: number) => { stream: Uint8Array; choices: number[] } | null;
  recombineLarge?: (samples: Uint8Array, width: number, height: number, bpp: number, bandH: number) => { stream: Uint8Array; choices: number[] } | null;
}

let nativeAddon: NativeAddon | null = null;
let nativeTried = false;

function loadNative(): NativeAddon | null {
  if (nativeTried) return nativeAddon;
  nativeTried = true;
  try {
    const req = createRequire(import.meta.url);
    const mod = req('./native/zopfli_addon.node') as NativeAddon;
    if (mod && typeof mod.deflateOptimal === 'function') nativeAddon = mod;
  } catch {
    nativeAddon = null;
  }
  return nativeAddon;
}

/**
 * Quality budgets for the native engine: it runs the same algorithm
 * ~2x faster than the TS engine, so it can afford deeper chains and
 * more refinement passes. The TS fallback keeps the faster budgets
 * (optsForSize) so a failed native load still fits the wall.
 * V5: chain 1024 on all sizes, 2 iterations (measured equal-or-better
 * than 4 and ~30% faster).
 * V6: ring prev buffers (hashBits 15, byte-identical, ~45 MB -> 0.5 MB),
 * adjacent-block merge + per-block IterateParse 2 (pb4 measured -1,343 B
 * on practice for +5 s but pushes fresh to 44.4 s; pb2 keeps -737 B
 * practice / -3,070 B fresh and fits the 42 s gate on both sets:
 * practice 30.0 s, fresh 41.4 s. pb6 adds only -258 B more for +2.5 s).
 * V7: hashBits 19 (measured byte-identical-or-better than 15 on the big
 * 4 of both sets: -4 B practice / -26 B fresh, -0.3/-0.2 s; hashBits 21
 * identical to 19), run-aware split candidates (long-match starts/ends
 * as extra SplitBlocks candidates: -260 B practice / -21 B fresh,
 * +0.1 s both sets). BT3 was implemented and measured-REJECTED again
 * (3x worse on bytes both sets: +1,003,482 B practice / +1,320,951 B
 * fresh for -1.2/-16.4 s) — the chain finder stays. maxChain 512/256
 * also rejected (lose 2.1-4.2 kB for 3-6 s).
 * V8: perBlockIter 4 (measured -605 B practice / -3,077 B fresh for
 * +3.4 s/+3.0 s under V7 opts) + polishBlocks (block-split hill-climb,
 * -828 B / -537 B for +4.5 s/+4.2 s with the prefix-frequency cost).
 */
export const NATIVE_OPTS_SMALL: OptimalOpts = { maxChain: 1024, goodLen: 258, iterations: 2, splitDepth: 5, minSplit: 512, hashBytes: 3, breakLen: 0, hashBits: 19, reparse: true, maxBlocks: 30, head2: true, entropyModel: true, packageMerge: false, perturb: false, ringPrev: true, mergeBlocks: true, perBlockIter: 4, runAwareSplit: true, polishBlocks: true };
export const NATIVE_OPTS_MEDIUM: OptimalOpts = { maxChain: 1024, goodLen: 258, iterations: 2, splitDepth: 5, minSplit: 512, hashBytes: 3, breakLen: 0, hashBits: 19, reparse: true, maxBlocks: 30, head2: true, entropyModel: true, packageMerge: false, perturb: false, ringPrev: true, mergeBlocks: true, perBlockIter: 4, runAwareSplit: true, polishBlocks: true };
export const NATIVE_OPTS_LARGE: OptimalOpts = { maxChain: 1024, goodLen: 258, iterations: 2, splitDepth: 5, minSplit: 512, hashBytes: 3, breakLen: 0, hashBits: 19, reparse: true, maxBlocks: 30, head2: true, entropyModel: true, packageMerge: false, perturb: false, ringPrev: true, mergeBlocks: true, perBlockIter: 4, runAwareSplit: true, polishBlocks: true };

/**
 * Tournament ranking opts (V8): the root-inserting Bt3Zip finder with a
 * single global iteration and one per-block iteration. It is ~40% faster
 * than the full chain pass and ranks the screen Top-4 the same as the
 * chain on 3 of 4 mis-rank images (practice i006 off by 90 B); it is
 * used ONLY to rank candidates — the winner is re-run with the full
 * opts. bpp is set per stream by the caller.
 */
export const NATIVE_OPTS_TOURNAMENT: OptimalOpts = { maxChain: 1024, goodLen: 258, iterations: 1, splitDepth: 5, minSplit: 512, hashBytes: 3, breakLen: 0, hashBits: 19, reparse: true, maxBlocks: 30, head2: true, entropyModel: true, packageMerge: false, perturb: false, ringPrev: true, mergeBlocks: true, perBlockIter: 1, runAwareSplit: true, bt3root: true };

/**
 * Cheap budgets for a tournament runner-up stream (V7): maxChain 512 +
 * a single global iteration (no refinement pass). Measured ~40% faster
 * than the full opts for ~+500 B per big image — a fair handicap for a
 * challenger, since a runner-up that wins despite it is re-run with the
 * full opts to confirm (see pipeline.ts). pb2 is kept (per-block
 * iteration is where the split gains live).
 */
export const NATIVE_OPTS_CHEAP: OptimalOpts = { maxChain: 512, goodLen: 258, iterations: 1, splitDepth: 5, minSplit: 512, hashBytes: 3, breakLen: 0, hashBits: 19, reparse: true, maxBlocks: 30, head2: true, entropyModel: true, packageMerge: false, perturb: false, ringPrev: true, mergeBlocks: true, perBlockIter: 2, runAwareSplit: true };

/** Pick native-engine budgets from the input size. */
export function optsForNativeSize(n: number): OptimalOpts {
  if (n <= 1_000_000) return NATIVE_OPTS_SMALL;
  if (n <= 3_000_000) return NATIVE_OPTS_MEDIUM;
  return NATIVE_OPTS_LARGE;
}

/**
 * Run the native engine on `data` and verify the result inflates back
 * byte-identically (via zlib). Returns null on any load failure, null
 * result, or verification mismatch, so the caller falls back to TS.
 */
export function deflateNative(data: Uint8Array, opts: OptimalOpts): Uint8Array | null {
  const addon = loadNative();
  if (addon === null) return null;
  try {
    const out = addon.deflateOptimal(data, opts);
    if (out === null || !(out instanceof Uint8Array) || out.length === 0) return null;
    const back = inflateSync(out);
    if (back.length !== data.length) return null;
    for (let i = 0; i < data.length; i++) if (back[i] !== data[i]) return null;
    return out;
  } catch {
    return null;
  }
}

/**
 * Filter refinement (native): starting from `initFilters`, sweeps fixed
 * bands and flips a band to a constant filter only when the measured
 * size strictly drops. Returns the refined filtered stream, or null if
 * the addon lacks it. Deterministic: fixed bands, fixed pass counts,
 * no time budget. `level` is the zlib level for the size measurements
 * (V6: 1; V7: 6).
 */
export function bandRefineNative(samples: Uint8Array, width: number, height: number, bpp: number, initFilters: Uint8Array, level = 1): Uint8Array | null {
  const addon = loadNative();
  if (addon === null || typeof addon.bandRefine !== 'function') return null;
  try {
    const out = addon.bandRefine(samples, width, height, bpp, initFilters, level);
    if (out === null || !(out instanceof Uint8Array) || out.length === 0) return null;
    return out;
  } catch {
    return null;
  }
}

/**
 * V7 filter screen (native): ~29 filter candidates for one image's raw
 * samples (constants, minsum/entropy/pairs, brute6, banded64/32/16/8
 * fwd+bwd, multi-scale, EhybEnt Viterbi fwd/bwd), each with its
 * full-stream zlib-6 size. Returns null if the addon lacks it.
 * Deterministic: fixed candidate set, fixed budgets, no clock.
 */
export function screenCandidatesNative(samples: Uint8Array, width: number, height: number, bpp: number, switchPenaltyBits = 16, trimmed = false): Array<{ name: string; stream: Uint8Array; zlib6Bytes: number }> | null {
  const addon = loadNative();
  if (addon === null || typeof addon.screenCandidates !== 'function') return null;
  try {
    const out = addon.screenCandidates(samples, width, height, bpp, switchPenaltyBits, trimmed);
    if (out === null || !Array.isArray(out)) return null;
    return out;
  } catch {
    return null;
  }
}

/**
 * V9 band recombination (native): splice the per-band token-cost winner
 * out of `plans` (all the same length, rowBytes+1 stride) into one
 * stream. Returns { stream, choices } (choices = winning plan index
 * per band) or null if the addon lacks it. Deterministic: fixed band
 * grid, ties keep the lowest plan index.
 */
export function recombineStreamsNative(plans: Uint8Array[], bandH: number, rowBytes: number): { stream: Uint8Array; choices: number[] } | null {
  const addon = loadNative();
  if (addon === null || typeof addon.recombineStreams !== 'function') return null;
  try {
    const out = addon.recombineStreams(plans, bandH, rowBytes);
    if (out === null || !(out.stream instanceof Uint8Array) || !Array.isArray(out.choices)) return null;
    return out;
  } catch {
    return null;
  }
}

/**
 * V9 large-form recombination (native): trimmed 4-plan pool
 * (const-0, const-4, banded16-fwd, banded8-fwd) recombined per bandH
 * rows, for forms the 150k screen skip excludes. Returns
 * { stream, choices } or null if the addon lacks it.
 */
export function recombineLargeNative(samples: Uint8Array, width: number, height: number, bpp: number, bandH: number): { stream: Uint8Array; choices: number[] } | null {
  const addon = loadNative();
  if (addon === null || typeof addon.recombineLarge !== 'function') return null;
  try {
    const out = addon.recombineLarge(samples, width, height, bpp, bandH);
    if (out === null || !(out.stream instanceof Uint8Array) || !Array.isArray(out.choices)) return null;
    return out;
  } catch {
    return null;
  }
}

export interface OptimalOpts {
  maxChain: number;
  goodLen: number;
  iterations: number;
  splitDepth: number;
  minSplit: number;
  /** Bytes hashed per position (3 = V2; 4 shortens chains, drops len-3 matches whose 4th byte differs). */
  hashBytes: number;
  /** Stop the chain walk once a match of this length is found (0 = never). */
  breakLen: number;
  /** Hash table bits (17 = V2; 19 is byte-identical on the measured streams and ~16% faster). */
  hashBits: number;
  /** Re-parse split blocks with each block's own cost model (default true). */
  reparse: boolean;
  /** Maximum blocks after splitting (default 15). */
  maxBlocks: number;
  /** Second hash chain. Default false. */
  head2?: boolean;
  /** V6 (native only): 32 KiB ring prev/prev2 instead of n-sized arrays. */
  ringPrev?: boolean;
  /** V6 (native only): per-block IterateParse iterations after splitting (0 = off). */
  perBlockIter?: number;
  /** V6 (native only): adjacent-block optimization merge after SplitBlocks. */
  mergeBlocks?: boolean;
  /** V6 (native only): mix 0.5*last model freqs into per-block iteration. */
  perBlockMix?: boolean;
  /** V6 (native only): one perturbed retry inside per-block iteration. */
  perBlockPerturb?: boolean;
  /** V7 (native only): binary-tree (BT3) match finder instead of the hash-chain walk. */
  bt3?: boolean;
  /** V8 (native only): root-inserting BT3 (Bt3Zip) match finder — every
      position inserted as the new root (fixes V7 leaf BT3's invisible
      recent window). */
  bt3root?: boolean;
  /** V8 (native only): in the root-inserting BT3 descent, break at the
      first node with dist > 32768 instead of continuing past it. */
  bt3StopDist?: boolean;
  /** V8 (native only): bytes per pixel of the filtered stream, for the
      dual-stride bpp probe in the root-inserting BT3 finder. */
  bpp?: number;
  /** V9 (native only): Hybrid BT4+HC3+streak finder — root-inserting
      4-byte BST for long matches, recency-first 3-byte chain for short
      matches, 258-streak fast path, Pareto milestone filter. */
  hybrid?: boolean;
  /** V9 (native only): HC3 chain walk cap (16). */
  hc3Steps?: number;
  /** V9 (native only): HC3 hash bits (17). */
  hc3Bits?: number;
  /** V9 (native only): BT4 descent step cap (96). */
  bt4Steps?: number;
  /** V9 (native only): BT4 hash bits (17). */
  bt4Bits?: number;
  /** V9 (native only): 258-streak fast path skips HC3/BT4 descent in runs. */
  hybridStreak?: boolean;
  /** V8 (native only): cost-model seed basins run by ComputeParse
      (bit 0 = fixed, bit 1 = Laplace, bit 2 = greedy-seed). Default 3. */
  basinMask?: number;
  /** V8 (native only): hill-climb polish of the block-split partition. */
  polishBlocks?: boolean;
  /** V7 (native only): run-aware split candidates in SplitBlocks. */
  runAwareSplit?: boolean;
  /** Fractional-bit cost model in the DP. Default false. */
  entropyModel?: boolean;
  /** Length-limited Huffman lengths. Measured worse; keep off. */
  packageMerge?: boolean;
  /** Cost-model perturbation after a stall. Measured no gain; keep off. */
  perturb?: boolean;
}

/**
 * Deterministic parser budgets by stream size. The per-pass improvement
 * curve converges by pass 5-7 on every measured stream, so larger
 * streams get fewer passes — the 2-stall early stop inside
 * deflateOptimal usually fires first anyway.
 * goodLen 258 disables the chain quartering entirely (a match of length
 * 258 hits the max-length break first).
 * Chain depth is 1024 up to 1 MB, 512 up to 3 MB, and 256 above.
 */
export const OPTIMAL_OPTS_SMALL: OptimalOpts = { maxChain: 1024, goodLen: 258, iterations: 4, splitDepth: 5, minSplit: 512, hashBytes: 3, breakLen: 0, hashBits: 21, reparse: true, maxBlocks: 30 };
export const OPTIMAL_OPTS_MEDIUM: OptimalOpts = { maxChain: 256, goodLen: 258, iterations: 4, splitDepth: 5, minSplit: 512, hashBytes: 3, breakLen: 0, hashBits: 21, reparse: true, maxBlocks: 30 };
export const OPTIMAL_OPTS_LARGE: OptimalOpts = { maxChain: 128, goodLen: 258, iterations: 3, splitDepth: 5, minSplit: 512, hashBytes: 3, breakLen: 0, hashBits: 21, reparse: true, maxBlocks: 30 };

/** Pick deterministic optimal-parser budgets from the input size. */
export function optsForSize(n: number): OptimalOpts {
  if (n <= 1_000_000) return OPTIMAL_OPTS_SMALL;
  if (n <= 3_000_000) return OPTIMAL_OPTS_MEDIUM;
  return OPTIMAL_OPTS_LARGE;
}

/**
 * Emit a parse's blocks as a full zlib stream (0x78 0xDA header, Adler-32
 * trailer). Exported for testing; deflateOptimal uses it too.
 */
export function emitZlibStream(data: Uint8Array, parse: Parse, blocks: Array<[number, number]>): Uint8Array {
  // Upper bound: stored size + a margin for headers.
  const cap = data.length + 131072;
  const w = new BitWriter(cap);
  // zlib header as whole bytes (not bit-packed): 0x78 0xDA.
  w.buf[0] = 0x78;
  w.buf[1] = 0xda;
  w.pos = 16;
  // Byte offset of each block start in the filtered stream.
  const byteOffs: number[] = [0];
  let at = 0;
  for (const [s, e] of blocks) {
    let bytes = 0;
    for (let i = s; i < e; i++) bytes += parse.lit[i] >= 0 ? 1 : parse.len[i];
    at += bytes;
    byteOffs.push(at);
  }
  for (let b = 0; b < blocks.length; b++) {
    emitBlock(w, parse, blocks[b][0], blocks[b][1], b === blocks.length - 1, data, byteOffs[b], byteOffs[b + 1]);
  }
  w.alignByte();
  const body = w.bytes();
  const out = new Uint8Array(body.length + 4);
  out.set(body, 0);
  new DataView(out.buffer).setUint32(body.length, adler32(data));
  return out;
}

/**
 * Engine B: optimal-parsing DEFLATE of `data` as a full zlib stream
 * (0x78 0xDA header, Adler-32 trailer). Returns null on any internal
 * failure so the caller falls back to Engine A.
 */
export function deflateOptimal(data: Uint8Array, opts: OptimalOpts): Uint8Array | null {
  try {
    const m = findMatches(data, opts.maxChain, opts.goodLen, opts.hashBytes, opts.breakLen, opts.hashBits);
    // Dual basin: fixed seed and Laplace seed; keep the minimum-bit parse.
    const iterate = (model0: CostModel): Parse => {
      let model = model0;
      let parse = dpParse(data, m, model);
      let bestParse = parse;
      let bestBits = exactParseBits(parse);
      let stall = 0;
      for (let iter = 1; iter < opts.iterations; iter++) {
        const { litFreq, distFreq } = rangeFreqs(parse, 0, parse.count);
        model = costModelFromLengths(huffmanLengths(litFreq, 15), huffmanLengths(distFreq, 15));
        parse = dpParse(data, m, model);
        const b = exactParseBits(parse);
        if (b < bestBits) {
          bestBits = b;
          bestParse = parse;
          stall = 0;
        } else if (++stall >= 2) {
          break;
        }
      }
      return bestParse;
    };
    const parseA = iterate(fixedCostModel());
    // The Laplace basin only runs on streams > 1 MB (it never wins on small
    // streams in practice; see the C++ engine's comment).
    let parse = parseA;
    if (data.length > 1000000) {
      const parseB = iterate(laplaceCostModel(data));
      if (exactParseBits(parseB) < exactParseBits(parseA)) parse = parseB;
    }
    const blocks = opts.splitDepth > 0 ? splitBlocks(parse, opts.splitDepth, opts.minSplit, opts.maxBlocks) : [[0, parse.count] as [number, number]];
    let finalParse = parse;
    let finalBlocks = blocks;
    if (opts.reparse && blocks.length > 1) {
      const rep = reparseBlocks(data, m, parse, blocks);
      if (exactTotalBits(rep.parse, rep.ranges) < exactTotalBits(parse, blocks)) {
        finalParse = rep.parse;
        finalBlocks = rep.ranges;
      }
    }
    const out = emitZlibStream(data, finalParse, finalBlocks);
    // Self-check: the stream must inflate back to exactly `data`.
    const back = inflateSync(out);
    if (back.length !== data.length) return null;
    for (let i = 0; i < data.length; i++) if (back[i] !== data[i]) return null;
    return out;
  } catch {
    return null;
  }
}

/** Engine A: zlib level 9, memLevel 9, default strategy. The RLE strategy
 * is dropped: on the measured streams it produces 1.3-2.5x the bytes of
 * the default (up to 1.29 MB on i002) and never wins, while costing a
 * full extra level-9 pass. */
export function deflateZlibBest(data: Uint8Array): Uint8Array {
  return deflateSync(data, { level: 9, memLevel: 9, windowBits: 15, strategy: 0 });
}

export interface CompressResult {
  bytes: Uint8Array;
  engine: 'zlib' | 'optimal' | 'stored' | 'native';
  /** Engine A's best stream (for reporting without recompressing). */
  zlibBytes: Uint8Array;
}

/**
 * True when the native addon loaded (V7: the pure-TS engine is then never
 * run — it never wins on any measured image and costs 45–55 s per set
 * when run unconditionally; the TS engine stays as the fallback for a
 * failed native load only, where it is still run below).
 */
export function nativeAvailable(): boolean {
  return loadNative() !== null;
}

/**
 * Compress `data` with the native engine first (quality budgets, verified
 * by inflate), then the pure-TS optimal engine ONLY when the native addon
 * failed to load (fast fallback budgets), and emit the strictly smallest
 * valid zlib stream (only when strictly fewer bytes than Engine A).
 * `zlibBest` may be precomputed (Engine A's best stream) to avoid doing
 * it twice. V7: when the native addon loads, the pure-TS engine is never
 * run — measured on all 16 practice+fresh winner streams, native beats
 * TS on every image (e.g. i007 native 54,396 vs TS 57,530; fresh i002
 * 351,002 vs 353,472), so the TS pass is pure overhead in the pipeline
 * (compressDeflate already early-returns when native beats zlib-9, which
 * it does on every image; the gate additionally caps the worst case for
 * Top-2/3 tournament streams where native could lose to zlib-9).
 */
export function compressDeflate(data: Uint8Array, zlibBest: Uint8Array | null = null): CompressResult {
  const zb = zlibBest ?? deflateZlibBest(data);
  const native = deflateNative(data, optsForNativeSize(data.length));
  if (native !== null && native.length < zb.length) {
    return { bytes: native, engine: 'native', zlibBytes: zb };
  }
  if (nativeAvailable()) {
    if (zb.length >= data.length + 11) {
      const stored = storedZlib(data);
      if (stored.length < zb.length) return { bytes: stored, engine: 'stored', zlibBytes: zb };
    }
    return { bytes: zb, engine: 'zlib', zlibBytes: zb };
  }
  const optimal = deflateOptimal(data, optsForSize(data.length));
  if (optimal !== null && optimal.length < zb.length) {
    return { bytes: optimal, engine: 'optimal', zlibBytes: zb };
  }
  if (zb.length >= data.length + 11) {
    const stored = storedZlib(data);
    if (stored.length < zb.length) return { bytes: stored, engine: 'stored', zlibBytes: zb };
  }
  return { bytes: zb, engine: 'zlib', zlibBytes: zb };
}
