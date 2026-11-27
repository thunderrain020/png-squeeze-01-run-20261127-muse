// filters.ts — all five PNG filters plus deterministic per-row selectors.
// Every selector writes into pre-allocated scratch buffers (zero per-row
// allocation on the hot path) and returns the filtered byte stream: one
// filter byte per row followed by the row's filtered samples.
import { deflateSync } from 'node:zlib';
import { paeth } from './png_io.ts';

export type FilterChoice = number | 'minsum' | 'pairs' | 'lz' | 'brute' | 'banded16' | 'banded32';

/** Filter one row (cur, stride samples, bpp a pixel) against prev into out. */
export function filterRow(type: number, cur: Uint8Array, prev: Uint8Array | null, bpp: number, out: Uint8Array): void {
  const n = cur.length;
  if (type === 0) {
    out.set(cur);
  } else if (type === 1) {
    for (let i = 0; i < n; i++) out[i] = cur[i] - (i >= bpp ? cur[i - bpp] : 0);
  } else if (type === 2) {
    for (let i = 0; i < n; i++) out[i] = cur[i] - (prev === null ? 0 : prev[i]);
  } else if (type === 3) {
    for (let i = 0; i < n; i++) out[i] = cur[i] - (((i >= bpp ? cur[i - bpp] : 0) + (prev === null ? 0 : prev[i])) >> 1);
  } else {
    for (let i = 0; i < n; i++) {
      const a = i >= bpp ? cur[i - bpp] : 0;
      const b = prev === null ? 0 : prev[i];
      const c = prev !== null && i >= bpp ? prev[i - bpp] : 0;
      out[i] = cur[i] - paeth(a, b, c);
    }
  }
}

/** Sum of a filtered row's bytes read as signed (-128..127), absolute. */
export function signedSum(row: Uint8Array): number {
  let s = 0;
  for (let i = 0; i < row.length; i++) {
    const v = row[i];
    s += v < 128 ? v : 256 - v;
  }
  return s;
}

/** Distinct adjacent byte pairs in a row (bigram count): low means repetitive. */
function pairsOf(row: Uint8Array, seen: Uint32Array, stamp: number): number {
  let n = 0;
  for (let i = 1; i < row.length; i++) {
    const pair = (row[i - 1] << 8) | row[i];
    if (seen[pair] !== stamp) {
      seen[pair] = stamp;
      n++;
    }
  }
  return n;
}

/**
 * Incremental-LZ score of a candidate filtered row against the stream
 * written so far: a rolling 3-byte hash table over the last 32 KiB of
 * output. Greedy walk: a hash hit counts one match token (~14 bits), a
 * miss one literal (~8 bits). Lower is better.
 */
function lzScore(row: Uint8Array, hashPos: Int32Array, outPos: number): number {
  let literals = 0;
  let matches = 0;
  const n = row.length;
  let i = 0;
  while (i < n) {
    if (i + 2 < n) {
      const h = ((row[i] << 10) ^ (row[i + 1] << 5) ^ row[i + 2]) & 32767;
      const p = hashPos[h];
      if (p >= 0 && outPos + i - p <= 32768) {
        matches++;
        i += 3;
        continue;
      }
    }
    literals++;
    i++;
  }
  return literals * 8 + matches * 14;
}

/** Feed a chosen row's bytes into the incremental-LZ hash table. */
function lzFeed(row: Uint8Array, hashPos: Int32Array, outPos: number): void {
  const n = row.length;
  for (let i = 0; i + 2 < n; i++) {
    const h = ((row[i] << 10) ^ (row[i + 1] << 5) ^ row[i + 2]) & 32767;
    hashPos[h] = outPos + i;
  }
}

const BRUTE_CONTEXT = 32768;
const BRUTE_LEVEL = 4;

/**
 * Banded filter (oxipng-style): one filter per band of B rows, chosen by
 * the actual zlib level-4 byte count of the whole band (with the 32 KiB
 * written before it as dictionary), so cross-row LZ77 effects count.
 * Deterministic: ties keep the lowest filter type.
 */
function filterBanded(samples: Uint8Array, width: number, height: number, bpp: number, bandRows: number, raw: Uint8Array): void {
  const stride = width * bpp;
  const rowLen = stride + 1;
  const band = new Uint8Array(bandRows * rowLen);
  for (let y0 = 0; y0 < height; y0 += bandRows) {
    const rows = Math.min(bandRows, height - y0);
    let bestType = 0;
    let bestCost = Infinity;
    for (let t = 0; t < 5; t++) {
      for (let r = 0; r < rows; r++) {
        const y = y0 + r;
        const cur = samples.subarray(y * stride, (y + 1) * stride);
        const prev = y === 0 ? null : samples.subarray((y - 1) * stride, y * stride);
        const at = r * rowLen;
        band[at] = t;
        filterRow(t, cur, prev, bpp, band.subarray(at + 1, at + rowLen));
      }
      const outPos = y0 * rowLen;
      const before = raw.subarray(Math.max(0, outPos - BRUTE_CONTEXT), outPos);
      const cost = deflateSync(band.subarray(0, rows * rowLen), before.length === 0 ? { level: BRUTE_LEVEL, memLevel: 9 } : { level: BRUTE_LEVEL, memLevel: 9, dictionary: before }).length;
      if (cost < bestCost) {
        bestCost = cost;
        bestType = t;
      }
    }
    for (let r = 0; r < rows; r++) {
      const y = y0 + r;
      const cur = samples.subarray(y * stride, (y + 1) * stride);
      const prev = y === 0 ? null : samples.subarray((y - 1) * stride, y * stride);
      const at = y * rowLen;
      raw[at] = bestType;
      filterRow(bestType, cur, prev, bpp, raw.subarray(at + 1, at + rowLen));
    }
  }
}

/**
 * Filter an image's samples into a raw stream (filter byte + filtered row,
 * per row) by `choice`: a fixed filter 0..4, or a per-row selector:
 * 'minsum' (least signed sum), 'pairs' (fewest distinct byte pairs),
 * 'lz' (incremental-LZ hash-hit estimate), 'brute' (each row's five
 * filters weighed by zlib level 4 over the 32 KiB written before it),
 * 'banded16'/'banded32' (one filter per 16/32-row band, weighed by zlib
 * level 4 over the whole band).
 * Deterministic: ties keep the lowest filter type.
 */
export function filterImage(samples: Uint8Array, width: number, height: number, bpp: number, choice: FilterChoice): Uint8Array {
  const stride = width * bpp;
  const raw = new Uint8Array(height * (stride + 1));
  if (choice === 'banded16' || choice === 'banded32') {
    filterBanded(samples, width, height, bpp, choice === 'banded16' ? 16 : 32, raw);
    return raw;
  }
  const trial: Uint8Array[] = [];
  for (let t = 0; t < 5; t++) {
    const row = new Uint8Array(stride + 1);
    row[0] = t;
    trial.push(row);
  }
  const seen = new Uint32Array(65536);
  let stamp = 0;
  const hashPos = new Int32Array(32768).fill(-1);
  for (let y = 0; y < height; y++) {
    const cur = samples.subarray(y * stride, (y + 1) * stride);
    const prev = y === 0 ? null : samples.subarray((y - 1) * stride, y * stride);
    const at = y * (stride + 1);
    if (typeof choice === 'number') {
      raw[at] = choice;
      filterRow(choice, cur, prev, bpp, raw.subarray(at + 1, at + 1 + stride));
      continue;
    }
    let type = 0;
    let best = Infinity;
    for (let t = 0; t < 5; t++) {
      filterRow(t, cur, prev, bpp, trial[t].subarray(1));
      let cost: number;
      if (choice === 'minsum') cost = signedSum(trial[t].subarray(1));
      else if (choice === 'pairs') cost = pairsOf(trial[t], seen, ++stamp);
      else if (choice === 'lz') cost = lzScore(trial[t].subarray(1), hashPos, at + 1);
      else {
        const before = raw.subarray(Math.max(0, at - BRUTE_CONTEXT), at);
        cost = deflateSync(trial[t], before.length === 0 ? { level: BRUTE_LEVEL, memLevel: 9 } : { level: BRUTE_LEVEL, memLevel: 9, dictionary: before }).length;
      }
      if (cost < best) {
        best = cost;
        type = t;
      }
    }
    raw.set(trial[type], at);
    if (choice === 'lz') lzFeed(raw.subarray(at, at + stride + 1), hashPos, at);
  }
  return raw;
}
