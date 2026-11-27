// pipeline.ts — orchestration: colour-type forms x filter candidates,
// screened by fast zlib, winner compressed by the dual DEFLATE engine.
// Deterministic: fixed candidate sets and fixed budgets throughout.
import { deflateSync } from 'node:zlib';
import { formsOf } from './color_reduce.ts';
import type { Form } from './color_reduce.ts';
import { filterImage } from './filters.ts';
import type { FilterChoice } from './filters.ts';
import { compressDeflate, deflateZlibBest, screenCandidatesNative } from './deflate_zopfli.ts';
import type { CompressResult } from './deflate_zopfli.ts';
import { encodePng } from './png_io.ts';

export interface PipelineOpts {
  paletteChoices: FilterChoice[];
  channelChoices: FilterChoice[];
  /** zlib level used to screen candidate streams (fast). */
  screenLevel: number;
  useOptimal: boolean;
}

export const DEFAULT_OPTS: PipelineOpts = {
  // Candidate filter sets per colour-type family, screened by fast zlib.
  // Palette forms stay on filter 0 only: per-row 'brute' screens better
  // on palette streams but loses under the optimal parser (i005: screen
  // 18,464 vs 18,612, optimal 15,838 vs 14,630), so it is a trap there.
  // V6 measured the same trap for constants/banded16 on palette
  // (i005: banded16 screens 18,510 < 18,612 but optimal 14,435 > 14,313).
  paletteChoices: [0],
  channelChoices: [0, 'brute', 'banded32'],
  screenLevel: 6,
  useOptimal: true,
};

export interface ImageResult {
  png: Uint8Array;
  bytes: number;
  colourType: number;
  order: string;
  filter: string;
  engine: string;
  /** zlib-9 size of the winning stream (PNG bytes, for reporting). */
  zlib9PngBytes: number;
  /** Runner-up (second distinct candidate) when the tournament ran it. */
  runnerUp: { bytes: number; filter: string; engine: string } | null;
  /** Per-form/per-choice fast-zlib screen sizes (tuning diagnostics). */
  report: Array<{ colourType: number; order: string; choice: string; screenBytes: number }>;
  /** Native screen's Top-8 candidates per RGB/RGBA form (name + zlib-6 PNG bytes). */
  screenReport: Array<{ name: string; zlib6Bytes: number }>;
}

interface Candidate {
  form: Form;
  stream: Uint8Array;
  name: string;
  screenBytes: number;
}

/**
 * Compress one RGBA image losslessly: enumerate colour-type forms and
 * filter candidates, screen each with fast zlib, then run the dual
 * DEFLATE engine on the screen winner. On RGB/RGBA forms (bpp >= 3) a
 * trimmed native screen (banded64/32/16/8 fwd+bwd, multi-scale fwd/bwd
 * H {4,8,16}, brute6, const-0 — 16 candidates) runs as well, SKIPPED
 * for a form whose cheap-screen best already exceeds 150,000 B: on
 * such large-output forms the screen is expensive (zlib-6 time scales
 * with output size — fresh i002's screen is 11.6 s) and its Top-1
 * value is ~zero (fresh i002: -90 B; practice i006: +122 B
 * regression), while below the threshold it carries the big wins
 * (practice i002 -987 B, i003 -1,693 B). Grey (bpp 1) and palette
 * forms keep the cheap screen only (measured gains there are
 * <= ~100 B for 2-13 s of screen time). Top-1 only: a second DEFLATE
 * pass (Top-2) was measured and REJECTED for the shipped pipeline —
 * it costs ~20 s/set and pushes runtime over the 60 s cap, and it
 * does not reliably capture the winner anyway (fresh i003's true
 * winner is pool #3). NEITHER zlib-6 nor zlib-9 ranks reliably (fresh
 * i006: both rank const-0 first, but it is the WORST of the Top-3
 * under DEFLATE, -2,051 B behind banded8-bwd — that win is knowingly
 * left on the table for runtime). A handicapped (cheap-opts)
 * runner-up was also measured and REJECTED: its +851/+2,040 B
 * handicap on i006/i007 exceeds the typical runner-up advantage, so
 * it never wins. The EhybEnt Viterbi + minsum/entropy/pairs +
 * constants 1..4 are NOT in the trimmed screen: none ever wins a
 * screen on either set (EhybEnt best is +145/+367 behind the
 * banded/ms winner on i007/i003, and it even loses to the V6 winner
 * on i007), and the two Viterbi passes are ~half the screen time.
 */
export function compressImage(rgba: Uint8Array, width: number, height: number, opts: PipelineOpts = DEFAULT_OPTS): ImageResult {
  const forms = formsOf(rgba, width, height);
  // Cheap screen (V6) over all forms: baseline + fallback when the
  // native screen is unavailable.
  const pool: Candidate[] = [];
  const report: ImageResult['report'] = [];
  const cheapBest = new Map<Form, number>();
  for (const form of forms) {
    const choices = form.colourType === 3 ? opts.paletteChoices : opts.channelChoices;
    let best = Infinity;
    for (const choice of choices) {
      const stream = filterImage(form.samples, width, height, form.bpp, choice);
      const screenBytes = deflateSync(stream, { level: opts.screenLevel, memLevel: 8 }).length + form.chunkBytes;
      report.push({ colourType: form.colourType, order: form.order, choice: String(choice), screenBytes });
      pool.push({ form, stream, name: String(choice), screenBytes });
      if (screenBytes < best) best = screenBytes;
    }
    cheapBest.set(form, best);
  }
  // Trimmed native screen on RGB/RGBA forms only, skipped when the
  // form's cheap-screen best exceeds 150,000 B (see the header comment).
  const NATIVE_SCREEN_SKIP_BYTES = 150000;
  let screenReport: ImageResult['screenReport'] = [];
  for (const form of forms) {
    if (form.colourType === 3 || form.bpp < 3) continue;
    if ((cheapBest.get(form) ?? Infinity) > NATIVE_SCREEN_SKIP_BYTES) continue;
    const cands = screenCandidatesNative(form.samples, width, height, form.bpp, 16, true);
    if (cands === null) continue;
    const sorted = [...cands].sort((a, b) => a.zlib6Bytes - b.zlib6Bytes);
    for (const c of sorted.slice(0, 8)) {
      screenReport.push({ name: `ct${form.colourType}/${form.order}:${c.name}`, zlib6Bytes: c.zlib6Bytes + form.chunkBytes });
    }
    for (const c of cands) {
      pool.push({ form, stream: c.stream, name: c.name, screenBytes: c.zlib6Bytes + form.chunkBytes });
    }
  }
  // Rank by screen bytes; the winner is the single best distinct stream.
  pool.sort((a, b) => a.screenBytes - b.screenBytes);
  const best = pool[0];
  if (best === undefined) throw new Error('no candidate form');
  const zlibBytes = deflateZlibBest(best.stream);
  const comp: CompressResult = opts.useOptimal
    ? compressDeflate(best.stream, zlibBytes)
    : { bytes: zlibBytes, engine: 'zlib', zlibBytes };
  const filter = best.name;
  const runnerUp: ImageResult['runnerUp'] = null;
  const pngBest = encodePng(width, height, best.form, comp.bytes);
  const winForm = best.form;
  const png = pngBest;
  const zlib9Png = encodePng(width, height, winForm, comp.zlibBytes);
  return {
    png,
    bytes: png.length,
    colourType: winForm.colourType,
    order: winForm.order,
    filter,
    engine: comp.engine,
    zlib9PngBytes: zlib9Png.length,
    runnerUp,
    report,
    screenReport,
  };
}
