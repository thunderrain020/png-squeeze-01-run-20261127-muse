// deflate_zopfli.ts — dual-engine DEFLATE: Engine A (node:zlib level 9, three
// strategies) and Engine B (pure-JS Zopfli-style optimal parsing). Engine B:
// hash-chain LZ77 match finder (3-byte hash, 32 KiB window, bounded chain),
// DP shortest-path bit-cost parser over literal vs (length, distance),
// iterative cost-model refinement with exact canonical Dynamic Huffman
// trees, dynamic block splitting, valid RFC 1950 zlib stream output.
// Deterministic: all budgets are fixed functions of the input size — no
// wall-clock checks anywhere.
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

// ---- LZ77 hash-chain match finder ----
export interface Matches {
  /** Records per position, 4 per position at [i*4 + r]: (length, distance). */
  recLen: Uint16Array;
  recDist: Uint16Array;
  /** Number of records at position i (0..4). */
  nRec: Uint8Array;
}

/**
 * Matches at every position as Zopfli's `sublen` records: walking the
 * 3-byte hash chain most-recent-first, each candidate that beats every
 * length seen so far is a record (length, distance). Record 0 is the
 * closest match (length >= 3); the last record is the longest. Between
 * records, the sublen for a length is the record's distance — the
 * smallest distance achieving at least that length. Up to 4 records
 * are kept (the first three and the longest). A `same[]` run-length
 * table skips the common prefix of long runs, so deep chains stay
 * affordable. Deterministic: fixed budgets only.
 */
export function findMatches(data: Uint8Array, maxChain: number, goodLen: number): Matches {
  const n = data.length;
  const head = new Int32Array(32768).fill(-1);
  const prev = new Int32Array(n);
  for (let i = 0; i < n; i++) {
    const h = i + 2 < n ? ((data[i] << 10) ^ (data[i + 1] << 5) ^ data[i + 2]) & 32767 : 0;
    prev[i] = head[h];
    head[h] = i;
  }
  // same[i]: length of the run of data[i] starting at i, capped at 258.
  const same = new Uint16Array(n + 1);
  for (let i = n - 1; i >= 0; i--) {
    same[i] = data[i] === data[i + 1] ? Math.min(same[i + 1] + 1, 258) : 1;
  }
  const recLen = new Uint16Array(n * 4);
  const recDist = new Uint16Array(n * 4);
  const nRec = new Uint8Array(n);
  const recL = [0, 0, 0, 0];
  const recD = [0, 0, 0, 0];
  for (let i = 0; i < n - 2; i++) {
    const maxLen = Math.min(258, n - i);
    let bl = 0;
    let nr = 0;
    let j = prev[i];
    let chain = maxChain;
    while (j >= 0 && chain-- > 0) {
      const dist = i - j;
      if (dist > 32768) break;
      // Quick reject: this candidate cannot beat the longest so far.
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
        if (nr < 4) {
          recL[nr] = len;
          recD[nr] = dist;
          nr++;
        } else {
          recL[3] = len;
          recD[3] = dist;
        }
        if (len >= goodLen) break;
      }
      j = prev[j];
    }
    nRec[i] = nr;
    for (let r = 0; r < nr; r++) {
      recLen[i * 4 + r] = recL[r];
      recDist[i * 4 + r] = recD[r];
    }
  }
  return { recLen, recDist, nRec };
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
 * DP parse of `data` under `model`, reusing the cached matches.
 * Relaxations per position: the literal, plus one per length-symbol
 * boundary up to the match length. Returns the optimal symbol sequence
 * by backtracking.
 */
export function dpParse(data: Uint8Array, m: Matches, model: CostModel): Parse {
  const n = data.length;
  const INF = 0x3f3f3f3f;
  const cost = new Int32Array(n + 1).fill(INF);
  const from = new Int32Array(n + 1);
  const chLen = new Uint16Array(n + 1);
  const chDist = new Uint16Array(n + 1);
  cost[0] = 0;
  const { litCost, lenSymBits, distCost } = model;
  const { recLen, recDist, nRec } = m;
  for (let i = 0; i < n; i++) {
    const ci = cost[i];
    // Literal.
    const cl = ci + litCost[data[i]];
    if (cl < cost[i + 1]) {
      cost[i + 1] = cl;
      from[i + 1] = i;
      chLen[i + 1] = 1;
      chDist[i + 1] = 0;
    }
    // Matches: relax every sublen record. Record r covers lengths
    // (prevLen, recLen] at distance recDist — the smallest distance
    // achieving at least that length — at every length-symbol boundary
    // in its range, so the parse can land mid-match and align with a
    // better match starting later.
    const nr = nRec[i];
    let prevLen = 0;
    for (let r = 0; r < nr; r++) {
      const L = recLen[i * 4 + r];
      const D = recDist[i * 4 + r];
      const base = ci + distCost[D];
      for (let s = 0; s < 29; s++) {
        const lo = LEN_BASE[s];
        if (lo > L) break;
        const hi = LEN_BASE[s] + ((1 << LEN_EXTRA[s]) - 1);
        const l = L < hi ? L : hi;
        if (l <= prevLen) continue;
        const cc = base + lenSymBits[s];
        const j = i + l;
        if (cc < cost[j]) {
          cost[j] = cc;
          from[j] = i;
          chLen[j] = l;
          chDist[j] = D;
        }
      }
      prevLen = L;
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
      lit[count] = data[i];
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

/** Symbol frequencies of a parse range [s, e). */
export function rangeFreqs(p: Parse, s: number, e: number): { litFreq: Uint32Array; distFreq: Uint32Array } {
  const litFreq = new Uint32Array(286);
  const distFreq = new Uint32Array(30);
  for (let i = s; i < e; i++) {
    if (p.lit[i] >= 0) litFreq[p.lit[i]]++;
    else {
      litFreq[257 + LEN_SYM_OF_LEN[p.len[i]]]++;
      distFreq[DIST_SYM_OF_DIST[p.dist[i]]]++;
    }
  }
  litFreq[256]++; // end-of-block symbol
  return { litFreq, distFreq };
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

/** Bit cost of a symbol range as one dynamic block and as one fixed block. */
export function blockCosts(p: Parse, s: number, e: number): {
  dynamic: number;
  fixed: number;
  litLens: Uint8Array;
  distLens: Uint8Array;
} {
  const { litFreq, distFreq } = rangeFreqs(p, s, e);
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
  let dataBits = litLens[256]; // end-of-block symbol
  for (let i = 0; i < 286; i++) if (litFreq[i] > 0) dataBits += litFreq[i] * litLens[i];
  for (let i = 0; i < 30; i++) if (distFreq[i] > 0) dataBits += distFreq[i] * distLens[i];
  const dynamic = 3 + header.bits + dataBits;
  let fixedBits = FIXED_LIT_LEN[256];
  for (let i = 0; i < 286; i++) if (litFreq[i] > 0) fixedBits += litFreq[i] * FIXED_LIT_LEN[i];
  for (let i = 0; i < 30; i++) if (distFreq[i] > 0) fixedBits += distFreq[i] * 5;
  return { dynamic, fixed: 3 + fixedBits, litLens, distLens };
}

/**
 * Split a parse's symbol sequence into dynamic-Huffman blocks: recursive
 * bisection, accepting a split only when the two halves' dynamic costs
 * beat the whole range's. Deterministic, bounded depth / minimum size.
 */
export function splitBlocks(p: Parse, maxDepth: number, minSize: number): Array<[number, number]> {
  const out: Array<[number, number]> = [];
  const rec = (s: number, e: number, depth: number): void => {
    if (depth >= maxDepth || e - s < minSize * 2) {
      out.push([s, e]);
      return;
    }
    const whole = blockCosts(p, s, e).dynamic;
    const mid = (s + e) >> 1;
    const left = blockCosts(p, s, mid).dynamic;
    const right = blockCosts(p, mid, e).dynamic;
    if (left + right < whole) {
      rec(s, mid, depth + 1);
      rec(mid, e, depth + 1);
    } else {
      out.push([s, e]);
    }
  };
  rec(0, p.count, 0);
  return out;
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

/** Emit one block's symbols as dynamic or fixed Huffman, whichever is smaller. */
function emitBlock(w: BitWriter, p: Parse, s: number, e: number, isFinal: boolean): void {
  const { dynamic, fixed, litLens, distLens } = blockCosts(p, s, e);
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
    const distLens = new Uint8Array(30).fill(5);
    const { codes: distCodes } = canonicalCodes(distLens);
    emitSymbols(w, p, s, e, litCodes, FIXED_LIT_LEN, distCodes, distLens);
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

// ---- Top level ----

export interface OptimalOpts {
  maxChain: number;
  goodLen: number;
  iterations: number;
  splitDepth: number;
  minSplit: number;
}

export const OPTIMAL_OPTS_SMALL: OptimalOpts = { maxChain: 1024, goodLen: 128, iterations: 3, splitDepth: 4, minSplit: 2048 };
export const OPTIMAL_OPTS_MEDIUM: OptimalOpts = { maxChain: 256, goodLen: 64, iterations: 3, splitDepth: 4, minSplit: 2048 };
export const OPTIMAL_OPTS_LARGE: OptimalOpts = { maxChain: 256, goodLen: 64, iterations: 3, splitDepth: 4, minSplit: 2048 };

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
  for (let b = 0; b < blocks.length; b++) {
    emitBlock(w, parse, blocks[b][0], blocks[b][1], b === blocks.length - 1);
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
    const m = findMatches(data, opts.maxChain, opts.goodLen);
    let model = fixedCostModel();
    let parse = dpParse(data, m, model);
    for (let iter = 1; iter < opts.iterations; iter++) {
      const { litFreq, distFreq } = rangeFreqs(parse, 0, parse.count);
      const litLens = huffmanLengths(litFreq, 15);
      const distLens = huffmanLengths(distFreq, 15);
      model = costModelFromLengths(litLens, distLens);
      parse = dpParse(data, m, model);
    }
    const blocks = opts.splitDepth > 0 ? splitBlocks(parse, opts.splitDepth, opts.minSplit) : [[0, parse.count] as [number, number]];
    const out = emitZlibStream(data, parse, blocks);
    // Self-check: the stream must inflate back to exactly `data`.
    const back = inflateSync(out);
    if (back.length !== data.length) return null;
    for (let i = 0; i < data.length; i++) if (back[i] !== data[i]) return null;
    return out;
  } catch {
    return null;
  }
}

/** Engine A: zlib level 9, memLevel 9, across three strategies; smallest wins. */
export function deflateZlibBest(data: Uint8Array): Uint8Array {
  let best: Uint8Array | null = null;
  for (const strategy of [0, 1, 3]) {
    const z = deflateSync(data, { level: 9, memLevel: 9, windowBits: 15, strategy });
    if (best === null || z.length < best.length) best = z;
  }
  return best as Uint8Array;
}

export interface CompressResult {
  bytes: Uint8Array;
  engine: 'zlib' | 'optimal' | 'stored';
  /** Engine A's best stream (for reporting without recompressing). */
  zlibBytes: Uint8Array;
}

/**
 * Compress `data` with both engines and emit the strictly smallest valid
 * zlib stream (Engine B only when strictly fewer bytes than Engine A).
 * `zlibBest` may be precomputed (Engine A's best stream) to avoid doing
 * it twice.
 */
export function compressDeflate(data: Uint8Array, zlibBest: Uint8Array | null = null): CompressResult {
  const zb = zlibBest ?? deflateZlibBest(data);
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
