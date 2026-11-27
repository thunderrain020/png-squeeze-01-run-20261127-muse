// pipeline.ts — orchestration: colour-type forms x filter candidates,
// screened by fast zlib, winner compressed by the dual DEFLATE engine.
// Deterministic: fixed candidate sets and fixed budgets throughout.
import { deflateSync } from 'node:zlib';
import { formsOf } from './color_reduce.ts';
import type { Form } from './color_reduce.ts';
import { filterImage } from './filters.ts';
import type { FilterChoice } from './filters.ts';
import { compressDeflate, deflateZlibBest, bandRefineNative } from './deflate_zopfli.ts';
import type { CompressResult } from './deflate_zopfli.ts';
import { encodePng } from './png_io.ts';

/** Streams at or above this size get the band-refined challenger run. */
export const TOURNAMENT_MIN_STREAM = 500_000;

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
}

interface Candidate {
  form: Form;
  stream: Uint8Array;
  choice: FilterChoice;
  screenBytes: number;
}

/**
 * Compress one RGBA image losslessly: enumerate colour-type forms and
 * filter candidates, screen each with fast zlib, then run the dual
 * DEFLATE engine on the screen winner only. On large streams, a
 * band-refined challenger stream is also run through the full engine
 * and the smaller output wins (deterministic size budget only).
 */
export function compressImage(rgba: Uint8Array, width: number, height: number, opts: PipelineOpts = DEFAULT_OPTS): ImageResult {
  const forms = formsOf(rgba, width, height);
  let best: Candidate | null = null;
  const report: ImageResult['report'] = [];
  for (const form of forms) {
    const choices = form.colourType === 3 ? opts.paletteChoices : opts.channelChoices;
    for (const choice of choices) {
      const stream = filterImage(form.samples, width, height, form.bpp, choice);
      const screenBytes = deflateSync(stream, { level: opts.screenLevel, memLevel: 8 }).length + form.chunkBytes;
      report.push({ colourType: form.colourType, order: form.order, choice: String(choice), screenBytes });
      if (best === null || screenBytes < best.screenBytes) {
        best = { form, stream, choice, screenBytes };
      }
    }
  }
  if (best === null) throw new Error('no candidate form');
  const zlibBytes = deflateZlibBest(best.stream);
  let comp: CompressResult = opts.useOptimal
    ? compressDeflate(best.stream, zlibBytes)
    : { bytes: zlibBytes, engine: 'zlib', zlibBytes };
  let filter = String(best.choice);
  let runnerUp: ImageResult['runnerUp'] = null;
  // Challenger: band-refined filters from the screen winner, run through
  // the full engine on large streams only; the smaller output wins.
  // (Multi-scale candidates were measured and dropped: the refined
  // stream beats or matches them on every image where either wins.)
  // OFF by default: measured +1,230 B on practice (i003/i004/i006) but
  // +27 s, pushing the set to ~56 s — over the 42 s budget and too
  // close to the site's 60 s cap for the gain. Opt in with PNG_V5_F3=1
  // (used for the ablation row in scripts/benchmark.ts).
  if (opts.useOptimal && process.env.PNG_V5_F3 === '1' && best.stream.length >= TOURNAMENT_MIN_STREAM) {
    const rowBytes = width * best.form.bpp;
    const stride = rowBytes + 1;
    const initFilters = new Uint8Array(height);
    for (let r = 0; r < height; r++) initFilters[r] = best.stream[r * stride];
    const refined = bandRefineNative(best.form.samples, width, height, best.form.bpp, initFilters);
    if (refined !== null && refined.length === best.stream.length) {
      let same = true;
      for (let i = 0; i < refined.length; i++) if (refined[i] !== best.stream[i]) { same = false; break; }
      if (!same) {
        const compF3 = compressDeflate(refined, deflateZlibBest(refined));
        const pngF3 = encodePng(width, height, best.form, compF3.bytes);
        const pngBest = encodePng(width, height, best.form, comp.bytes);
        if (pngF3.length < pngBest.length) {
          runnerUp = { bytes: pngBest.length, filter, engine: comp.engine };
          comp = compF3;
          filter = `${filter}+F3`;
        } else {
          runnerUp = { bytes: pngF3.length, filter: `${filter}+F3`, engine: compF3.engine };
        }
      }
    }
  }
  const png = encodePng(width, height, best.form, comp.bytes);
  const zlib9Png = encodePng(width, height, best.form, comp.zlibBytes);
  return {
    png,
    bytes: png.length,
    colourType: best.form.colourType,
    order: best.form.order,
    filter,
    engine: comp.engine,
    zlib9PngBytes: zlib9Png.length,
    runnerUp,
    report,
  };
}
