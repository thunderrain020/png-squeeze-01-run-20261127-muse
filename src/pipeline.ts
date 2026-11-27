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
export const TOURNAMENT_MIN_STREAM = 2_000_000;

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
  // V6: OFF by default — measured +766 pts on practice but +12.2 s and
  // +2,720 pts on fresh but +8.6 s, pushing both sets over the 42 s
  // gate (practice 45.1 s, fresh 53.0 s). The DEFLATE-only config is
  // the ship default (practice 32.9 s, fresh 44.4 s). Opt in with
  // PNG_V6_TOURNAMENT=1. A zlib-9 decider runs the full engine on the
  // challenger only when its zlib-9 size beats the winner's (measured
  // 8/8 correct for winner-vs-refined; the estimator is 1/8 and must
  // NOT be used here). The multi-scale / Viterbi candidates were
  // measured and dropped: the refined stream beats or matches them on
  // every image where either wins.
  if (opts.useOptimal && process.env.PNG_V6_TOURNAMENT === '1' && best.stream.length >= TOURNAMENT_MIN_STREAM) {
    const rowBytes = width * best.form.bpp;
    const stride = rowBytes + 1;
    const initFilters = new Uint8Array(height);
    for (let r = 0; r < height; r++) initFilters[r] = best.stream[r * stride];
    const refined = bandRefineNative(best.form.samples, width, height, best.form.bpp, initFilters);
    if (refined !== null && refined.length === best.stream.length) {
      let same = true;
      for (let i = 0; i < refined.length; i++) if (refined[i] !== best.stream[i]) { same = false; break; }
      if (!same) {
        const z9Refined = deflateZlibBest(refined);
        if (z9Refined.length < comp.zlibBytes.length) {
          const compF3 = compressDeflate(refined, z9Refined);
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
