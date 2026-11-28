// color_reduce.ts — exact lossless colour-type and palette optimizer.
// Inspects every pixel and enumerates the valid lossless representations:
// type 0 (grey), 4 (grey+alpha), 2 (RGB), 3 (palette, <= 256 RGBA tuples),
// 6 (RGBA fallback). Transparent pixels' RGB is always preserved exactly:
// palette entries carry their RGB in PLTE and their alpha in tRNS, and a
// tRNS key is only used when every non-opaque pixel is exactly that value.

export interface Colour {
  word: number;
  r: number;
  g: number;
  b: number;
  a: number;
  count: number;
}

export interface Analysis {
  opaque: boolean;
  grey: boolean;
  colours: Colour[] | null; // null when more than 256 unique RGBA tuples
}

export interface Form {
  colourType: number;
  bpp: number;
  samples: Uint8Array;
  plte: Uint8Array | null;
  trns: Uint8Array | null;
  /** Bytes the PLTE/tRNS chunks add to the file (12 bytes overhead each). */
  chunkBytes: number;
  order: string; // palette ordering used ('-' for channel forms)
}

function wordsOf(rgba: Uint8Array): Uint32Array {
  const at = rgba.byteOffset % 4 === 0 ? rgba : rgba.slice();
  return new Uint32Array(at.buffer, at.byteOffset, at.length >>> 2);
}

/** Single pass over all pixels: opacity, greyness, colour counts (up to 256). */
export function analyse(rgba: Uint8Array): Analysis {
  const n = rgba.length >>> 2;
  const u32 = wordsOf(rgba);
  let opaque = true;
  let grey = true;
  const counts = new Map<number, number>();
  let many = false;
  for (let i = 0, d = 0; i < n; i++, d += 4) {
    if (rgba[d + 3] !== 255) opaque = false;
    if (rgba[d] !== rgba[d + 1] || rgba[d] !== rgba[d + 2]) grey = false;
    if (!many) {
      const c = u32[i];
      const k = counts.get(c);
      if (k === undefined) {
        if (counts.size === 256) many = true;
        else counts.set(c, 1);
      } else {
        counts.set(c, k + 1);
      }
    }
  }
  let colours: Colour[] | null = null;
  if (!many) {
    colours = [];
    for (const [word, count] of counts) {
      const b = new Uint8Array(Uint32Array.of(word).buffer);
      colours.push({ word, r: b[0], g: b[1], b: b[2], a: b[3], count });
    }
  }
  return { opaque, grey, colours };
}

/**
 * The one fully transparent value the image may key by tRNS instead of an
 * alpha channel: every pixel opaque or exactly that value at alpha 0, and no
 * opaque pixel of the same RGB/grey value. Null when there is none.
 */
export function transparentKey(rgba: Uint8Array, grey: boolean): number | null {
  let key = -1;
  for (let d = 0; d < rgba.length; d += 4) {
    const a = rgba[d + 3];
    if (a === 255) continue;
    if (a !== 0) return null;
    const v = grey ? rgba[d] : (rgba[d] << 16) | (rgba[d + 1] << 8) | rgba[d + 2];
    if (key === -1) key = v;
    else if (key !== v) return null;
  }
  if (key === -1) return null;
  for (let d = 0; d < rgba.length; d += 4) {
    if (rgba[d + 3] !== 255) continue;
    const v = grey ? rgba[d] : (rgba[d] << 16) | (rgba[d + 1] << 8) | rgba[d + 2];
    if (v === key) return null;
  }
  return key;
}

/** The image's samples in colour type ct (0, 2, 4 or 6) from its RGBA. */
export function samplesOf(rgba: Uint8Array, ct: number): Uint8Array {
  const n = rgba.length >>> 2;
  if (ct === 6) return rgba;
  const ch = ct === 0 ? 1 : ct === 4 ? 2 : 3;
  const out = new Uint8Array(n * ch);
  for (let i = 0, d = 0, s = 0; i < n; i++, d += 4, s += ch) {
    if (ct === 0) {
      out[s] = rgba[d];
    } else if (ct === 4) {
      out[s] = rgba[d];
      out[s + 1] = rgba[d + 3];
    } else {
      out[s] = rgba[d];
      out[s + 1] = rgba[d + 1];
      out[s + 2] = rgba[d + 2];
    }
  }
  return out;
}

/**
 * 2-opt refinement of the greedy co-occurrence ordering (V9 §3):
 * reverse short segments (length <= 8) while the adjacency-weighted
 * index-distance objective sum(adj[i][j] * |pos[i] - pos[j]|) strictly
 * decreases. A reversal only changes cross pairs (one endpoint inside
 * the segment, one outside — pairs inside keep their distance under
 * reversal), so the delta is evaluated exactly over those pairs.
 * Deterministic: fixed pass cap (10), ties keep the current order.
 * Segment length is capped so the cost stays O(C^2) per pass even for
 * C = 256 palettes.
 */
function tsp2optOrder(opaque: Colour[], width: number, height: number, rgba: Uint8Array): Colour[] {
  const c = opaque.length;
  if (c < 3) return cooccurOrder(opaque, width, height, rgba);
  const greedy = cooccurOrder(opaque, width, height, rgba);
  const adj = adjacencyMatrix(opaque, width, height, rgba);
  const posInOpaque = new Map<number, number>();
  opaque.forEach((col, i) => posInOpaque.set(col.word, i));
  const order = greedy.map((col) => posInOpaque.get(col.word) as number);
  const pos = new Int32Array(c);
  const rebuildPos = (): void => {
    for (let k = 0; k < c; k++) pos[order[k]] = k;
  };
  rebuildPos();
  const inSeg = new Uint8Array(c);
  for (let pass = 0; pass < 10; pass++) {
    let improved = false;
    for (let a = 0; a < c - 1; a++) {
      for (let b = a + 1; b < Math.min(c, a + 8); b++) {
        // Delta of reversing order[a..b]: only cross pairs change.
        inSeg.fill(0);
        for (let k = a; k <= b; k++) inSeg[order[k]] = 1;
        let delta = 0;
        for (let k = a; k <= b; k++) {
          const u = order[k];
          const newPos = a + b - k;
          for (let v = 0; v < c; v++) {
            if (inSeg[v]) continue;
            const w = adj[u * c + v];
            if (w === 0) continue;
            delta += w * (Math.abs(newPos - pos[v]) - Math.abs(k - pos[v]));
          }
        }
        if (delta < 0) {
          for (let l = a, r = b; l < r; l++, r--) {
            const tmp = order[l];
            order[l] = order[r];
            order[r] = tmp;
          }
          rebuildPos();
          improved = true;
        }
      }
    }
    if (!improved) break;
  }
  return order.map((i) => opaque[i]);
}

/**
 * Run-length ordering (V9 §3): sort opaque colours by the total pixels
 * lying in horizontal/vertical runs of length >= 2 (descending), tie by
 * frequency (descending), tie by word. Groups colours that form long
 * runs, so filter-0 streams have long literal runs for LZ77.
 */
function runlenOrder(opaque: Colour[], width: number, height: number, rgba: Uint8Array): Colour[] {
  const c = opaque.length;
  const pos = new Map<number, number>();
  opaque.forEach((col, i) => pos.set(col.word, i));
  const run = new Uint32Array(c);
  const u32 = wordsOf(rgba);
  for (let y = 0; y < height; y++) {
    const row = y * width;
    let x = 0;
    while (x < width) {
      const i = pos.get(u32[row + x]);
      let len = 1;
      while (x + len < width && u32[row + x + len] === u32[row + x]) len++;
      if (len >= 2 && i !== undefined) run[i] += len;
      x += len;
    }
  }
  for (let x = 0; x < width; x++) {
    let y = 0;
    while (y < height) {
      const i = pos.get(u32[y * width + x]);
      let len = 1;
      while (y + len < height && u32[(y + len) * width + x] === u32[y * width + x]) len++;
      if (len >= 2 && i !== undefined) run[i] += len;
      y += len;
    }
  }
  return [...opaque].sort((a, b) => run[pos.get(b.word) as number] - run[pos.get(a.word) as number] || b.count - a.count || a.word - b.word);
}

const lumOf = (c: Colour): number => 299 * c.r + 587 * c.g + 114 * c.b;

/** 3D Morton (Z-order) code of an RGB triple, bits interleaved. */
export function mortonOf(r: number, g: number, b: number): number {
  let m = 0;
  for (let k = 7; k >= 0; k--) {
    m = (m << 3) | (((r >>> k) & 1) << 2) | (((g >>> k) & 1) << 1) | ((b >>> k) & 1);
  }
  return m >>> 0;
}

/**
 * Palette entries in the order a trial writes them: transparent entries
 * first (by alpha, so tRNS stays short), then opaque entries by `order`:
 * 'freq' (most frequent first), 'luma' (by luminance), 'morton' (3D
 * Z-order of RGB), 'cooccur' (greedy spatial adjacency: each next entry
 * maximises shared horizontal+vertical neighbours with entries already
 * placed — minimises |index(p) - index(neighbour)| across transitions),
 * 'tsp2opt' (V9: cooccur greedy + 2-opt segment-reversal refinement of
 * the adjacency-weighted index-distance objective), 'runlen' (V9:
 * colours by total pixels in runs of length >= 2, descending).
 */
export function paletteOrder(colours: Colour[], order: string, width: number, height: number, rgba: Uint8Array): Colour[] {
  const transparent = colours.filter((c) => c.a !== 255).sort((x, y) => x.a - y.a || x.word - y.word);
  const opaque = colours.filter((c) => c.a === 255);
  let rest: Colour[];
  if (order === 'freq') {
    rest = [...opaque].sort((x, y) => y.count - x.count || x.word - y.word);
  } else if (order === 'luma') {
    rest = [...opaque].sort((x, y) => lumOf(x) - lumOf(y) || x.word - y.word);
  } else if (order === 'morton') {
    rest = [...opaque].sort((x, y) => mortonOf(x.r, x.g, x.b) - mortonOf(y.r, y.g, y.b) || x.word - y.word);
  } else if (order === 'cooccur') {
    rest = cooccurOrder(opaque, width, height, rgba);
  } else if (order === 'tsp2opt') {
    rest = tsp2optOrder(opaque, width, height, rgba);
  } else if (order === 'runlen') {
    rest = runlenOrder(opaque, width, height, rgba);
  } else {
    throw new Error(`unknown palette order ${order}`);
  }
  return [...transparent, ...rest];
}

/**
 * Greedy spatial co-occurrence ordering of opaque colours: start from the
 * most frequent colour, then repeatedly place the unplaced colour sharing
 * the most horizontal+vertical adjacencies with already-placed colours.
 * C <= 256, so the O(C^2) greedy pass is trivial.
 */
/** Adjacency matrix between opaque colours: adj[i*c+j] counts horizontal
 * + vertical neighbour pairs (i,j) in the image. Shared by cooccurOrder
 * and the 2-opt refinement. */
function adjacencyMatrix(opaque: Colour[], width: number, height: number, rgba: Uint8Array): Uint32Array {
  const c = opaque.length;
  const pos = new Map<number, number>();
  opaque.forEach((col, i) => pos.set(col.word, i));
  const u32 = wordsOf(rgba);
  const adj = new Uint32Array(c * c);
  for (let y = 0; y < height; y++) {
    const row = y * width;
    for (let x = 0; x < width; x++) {
      const i = pos.get(u32[row + x]);
      if (i === undefined) continue;
      if (x + 1 < width) {
        const j = pos.get(u32[row + x + 1]);
        if (j !== undefined && j !== i) {
          adj[i * c + j]++;
          adj[j * c + i]++;
        }
      }
      if (y + 1 < height) {
        const j = pos.get(u32[row + x + width]);
        if (j !== undefined && j !== i) {
          adj[i * c + j]++;
          adj[j * c + i]++;
        }
      }
    }
  }
  return adj;
}

function cooccurOrder(opaque: Colour[], width: number, height: number, rgba: Uint8Array): Colour[] {
  const c = opaque.length;
  if (c === 0) return [];
  const adj = adjacencyMatrix(opaque, width, height, rgba);
  const placed = new Uint8Array(c);
  const score = new Uint32Array(c); // adjacency to placed colours
  const out: Colour[] = [];
  // Seed: most frequent colour.
  let seed = 0;
  for (let i = 1; i < c; i++) if (opaque[i].count > opaque[seed].count) seed = i;
  placed[seed] = 1;
  out.push(opaque[seed]);
  for (let i = 0; i < c; i++) score[i] = adj[seed * c + i];
  while (out.length < c) {
    let best = -1;
    let bestScore = -1;
    let bestCount = -1;
    for (let i = 0; i < c; i++) {
      if (placed[i]) continue;
      if (score[i] > bestScore || (score[i] === bestScore && opaque[i].count > bestCount)) {
        best = i;
        bestScore = score[i];
        bestCount = opaque[i].count;
      }
    }
    placed[best] = 1;
    out.push(opaque[best]);
    for (let i = 0; i < c; i++) score[i] += adj[best * c + i];
  }
  return out;
}

/** A palette form: PLTE, tRNS (when any entry is transparent) and index samples. */
export function paletteForm(rgba: Uint8Array, colours: Colour[], order: string, width: number, height: number): Form {
  const entries = paletteOrder(colours, order, width, height, rgba);
  const index = new Map<number, number>();
  entries.forEach((col, i) => index.set(col.word, i));
  const plte = new Uint8Array(entries.length * 3);
  let transparent = 0;
  entries.forEach((col, i) => {
    plte[i * 3] = col.r;
    plte[i * 3 + 1] = col.g;
    plte[i * 3 + 2] = col.b;
    if (col.a !== 255) transparent = i + 1;
  });
  const trns = transparent === 0 ? null : Uint8Array.from(entries.slice(0, transparent), (col) => col.a);
  const n = width * height;
  const u32 = wordsOf(rgba);
  const indices = new Uint8Array(n);
  for (let i = 0; i < n; i++) indices[i] = index.get(u32[i]) as number;
  const chunkBytes = 12 + plte.length + (trns === null ? 0 : 12 + trns.length);
  return { colourType: 3, bpp: 1, samples: indices, plte, trns, chunkBytes, order };
}

/** The channel (non-palette) form: grey 0/4 or RGB 2/6, with a tRNS key when one exists. */
export function channelForm(rgba: Uint8Array, a: Analysis): Form {
  const key = a.opaque ? null : transparentKey(rgba, a.grey);
  let ct: number;
  let trns: Uint8Array | null = null;
  if (a.grey) {
    ct = a.opaque || key !== null ? 0 : 4;
    if (key !== null) trns = Uint8Array.of(0, key);
  } else {
    ct = a.opaque || key !== null ? 2 : 6;
    if (key !== null) trns = Uint8Array.of(0, key >>> 16, 0, (key >>> 8) & 0xff, 0, key & 0xff);
  }
  const bpp = { 0: 1, 2: 3, 4: 2, 6: 4 }[ct] as number;
  return {
    colourType: ct,
    bpp,
    samples: samplesOf(rgba, ct),
    plte: null,
    trns,
    chunkBytes: trns === null ? 0 : 12 + trns.length,
    order: '-',
  };
}

/**
 * All candidate forms for an image: palette forms (all four orderings) when
 * the image holds at most 256 colours, plus the channel form (always when
 * grey, otherwise only when a palette is impossible — a palette of a
 * non-grey image holds it in a third of the bytes of RGB or less).
 * Grey images with many levels skip the palette forms: the PLTE overhead
 * (~3 bytes/level + 12) exceeds the IDAT gain measured on i004/i008
 * (at most 42 B), so they never win; few-level grey images keep them.
 */
export function formsOf(rgba: Uint8Array, width: number, height: number): Form[] {
  const a = analyse(rgba);
  const forms: Form[] = [];
  if (a.colours !== null) {
    if (!a.grey || a.colours.length <= 64) {
      for (const order of ['freq', 'luma', 'morton', 'cooccur', 'tsp2opt', 'runlen']) {
        forms.push(paletteForm(rgba, a.colours, order, width, height));
      }
    }
    if (!a.grey) return forms;
  }
  forms.push(channelForm(rgba, a));
  return forms;
}
