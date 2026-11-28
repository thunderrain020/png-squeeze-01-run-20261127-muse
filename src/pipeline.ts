// pipeline.ts — orchestration: colour-type forms x filter candidates,
// screened by fast zlib, winner compressed by the dual DEFLATE engine.
// Deterministic: fixed candidate sets and fixed budgets throughout.
import { deflateSync } from 'node:zlib';
import { formsOf } from './color_reduce.ts';
import type { Form } from './color_reduce.ts';
import { filterImage } from './filters.ts';
import type { FilterChoice } from './filters.ts';
import { compressDeflate, deflateNative, deflateZlibBest, screenCandidatesNative, recombineStreamsNative, recombineLargeNative, NATIVE_OPTS_TOURNAMENT } from './deflate_zopfli.ts';
import type { CompressResult } from './deflate_zopfli.ts';
import { encodePng } from './png_io.ts';

export interface PipelineOpts {
  paletteChoices: FilterChoice[];
  channelChoices: FilterChoice[];
  /** zlib level used to screen candidate streams (fast). */
  screenLevel: number;
  useOptimal: boolean;
  /** Run the bt3fast tournament on close-race Top-4 candidates (V8). */
  tournament: boolean;
  /** Close-race gap (screen bytes between #1 and #2) that triggers it. */
  tournamentGap: number;
  /** Candidates within this many screen bytes above #1 are eligible. */
  tournamentWindow: number;
  /** Max distinct candidates the tournament ranks. */
  tournamentTop: number;
  /** Skip the native screen for a form whose cheap-screen best exceeds
      this many bytes (V7: 150,000). Infinity removes the skip. */
  nativeScreenSkipBytes: number;
  /** V9: run 16-row token-distribution band recombination per screened
      form (Top-4 distinct screen plans + tok5 + const-0..4). The
      recombined stream competes in the pool on its zlib-6 screen bytes.
      ON in the ship config (measured practice -95 B, fresh -105 B). */
  recombine: boolean;
  /** Band height in rows for the recombination (16 or 8). */
  recombineBandH: number;
  /** V9 §3: run 16-row palette filter recombination over {0,1,2,4} on
      each palette form (bpp=1). Filter 0 stays in the pool as the
      fallback. ON in the ship config (measured practice 0, fresh -125 B). */
  paletteRecombine: boolean;
  /** V9 §2.3: run the trimmed 4-plan large recombination for forms the
      150k skip excludes (independent of `recombine`). OFF: its wins
      never survive the pool, so it changes nothing. */
  recombineLarge: boolean;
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
  // V8: the bt3fast tournament is OFF by default. Measured (V8 run log):
  // it recovers the fresh-i006 screen mis-rank (-2,051 B) but its
  // ranking is a coin flip on close races — it mis-ranks practice i008
  // (const-0 -> brute, +186 B) and practice i006 (banded12-fwd ->
  // banded8-fwd, +706 B) — and it costs ~25-37 s/set, pushing both
  // sets over the 60 s cap. The graded set is the practice set, where
  // it gains ~0. Kept in the code (opt-in) for holdout analysis.
  tournament: false,
  tournamentGap: 500,
  tournamentWindow: 2000,
  tournamentTop: 4,
  nativeScreenSkipBytes: 150000,
  // V9 ship decision (measured 2026-11-28, pipeline benchmark):
  // recombine ON (practice -95 B, fresh -105 B; the pool's zlib-6
  // competition filters the images where it loses under DEFLATE, so
  // only winning recombined streams ship) and paletteRecombine ON
  // (practice 0, fresh -125 B). The large guard stays OFF (its wins
  // never survive the pool). tok5 is UNTRIMMED ONLY: it wins a screen
  // (practice i007, -109 B) but costs ~4 s/set, and the ship config's
  // runtime (55.9 s practice / 60.1 s fresh on main.ts with tok5 in)
  // leaves no margin against the 60 s cap — the 4 s buys more safety
  // than the 109 B buys score.
  recombine: true,
  recombineBandH: 16,
  paletteRecombine: true,
  recombineLarge: false,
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
  /** Runner-up (second distinct candidate by fast-pass bytes) when the
      tournament ran it; bytes are the bt3fast pass size, not final. */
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
 * under DEFLATE, -2,051 B behind banded8-bwd). V8 recovers that win
 * with a bt3fast tournament instead of a second full pass: when the
 * screen race for #1 is close (gap <= 500 B), the Top-4 distinct
 * candidates within 2,000 B are ranked by a fast Bt3Zip DEFLATE
 * (pb1/it1, ~2 s per big candidate) and the winner is re-run with
 * the full chain/pb4/polish DEFLATE. The bt3fast ranking matches the
 * chain ranking on 3 of 4 mis-rank images (practice i006 off by 90 B).
 * MEASURED: the tournament is OFF by default — it recovers fresh
 * i006 (-2,051 B) but mis-ranks practice i008 (+186 B) and i006
 * (+706 B), gains ~0 on the graded practice set, and costs ~25-37 s,
 * pushing both sets over the 60 s cap. Opt-in via PipelineOpts.
 * The EhybEnt Viterbi + minsum/entropy/pairs + constants 1..4 are NOT
 * in the trimmed screen: none ever wins a screen on either set
 * (EhybEnt best is +145/+367 behind the banded/ms winner on i007/i003,
 * and it even loses to the V6 winner on i007), and the two Viterbi
 * passes are ~half the screen time. V8 adds banded12 to the trimmed
 * screen (it WINS: practice i006 -706 B, i007 -82 B vs the screen
 * winner); the L4 Hysteresis and L6/Z_FILTERED Viterbi were measured
 * and moved to the untrimmed screen only — hyst4 reaches #2-#3 in
 * screens but loses under DEFLATE (+160 B fresh i002), zvit reaches
 * #2 (fresh i003, 25 B behind) but loses by +344 B under DEFLATE.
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
  // form's cheap-screen best exceeds the threshold (see the header comment).
  const NATIVE_SCREEN_SKIP_BYTES = opts.nativeScreenSkipBytes;
  let screenReport: ImageResult['screenReport'] = [];
  const formCands = new Map<Form, Array<{ name: string; stream: Uint8Array; zlib6Bytes: number }>>();
  for (const form of forms) {
    if (form.colourType === 3 || form.bpp < 3) continue;
    if ((cheapBest.get(form) ?? Infinity) > NATIVE_SCREEN_SKIP_BYTES) continue;
    const cands = screenCandidatesNative(form.samples, width, height, form.bpp, 16, true);
    if (cands === null) continue;
    formCands.set(form, cands);
    const sorted = [...cands].sort((a, b) => a.zlib6Bytes - b.zlib6Bytes);
    for (const c of sorted.slice(0, 8)) {
      screenReport.push({ name: `ct${form.colourType}/${form.order}:${c.name}`, zlib6Bytes: c.zlib6Bytes + form.chunkBytes });
    }
    for (const c of cands) {
      pool.push({ form, stream: c.stream, name: c.name, screenBytes: c.zlib6Bytes + form.chunkBytes });
    }
  }
  // V9 recombination (opt-in via PipelineOpts.recombine): per screened
  // form, splice the per-band token-cost winner out of the Top-4
  // distinct screen plans (+ tok5 if absent, + const-0..4 overrides)
  // and add the recombined stream to the pool; for large forms the
  // 150k skip excludes, run the trimmed 4-plan large recombination.
  // The recombined stream competes in the pool on its zlib-6 screen
  // bytes like every other candidate.
  if (opts.recombine || opts.recombineLarge) {
    const hashStream = (s: Uint8Array): number => {
      let h = 0x811c9dc5;
      for (let i = 0; i < s.length; i++) {
        h ^= s[i];
        h = Math.imul(h, 0x01000193) >>> 0;
      }
      return h;
    };
    const bandH = opts.recombineBandH;
    for (const form of forms) {
      if (form.colourType === 3 || form.bpp < 3) continue;
      const cands = formCands.get(form);
      if (opts.recombine && cands !== undefined && cands.length >= 2) {
        const sorted = [...cands].sort((a, b) => a.zlib6Bytes - b.zlib6Bytes);
        const seen = new Set<number>();
        const plans: Uint8Array[] = [];
        const take = (stream: Uint8Array): void => {
          const k = hashStream(stream);
          if (seen.has(k)) return;
          seen.add(k);
          plans.push(stream);
        };
        for (const c of sorted) {
          if (plans.length >= 4) break;
          take(c.stream);
        }
        const tok5 = cands.find((c) => c.name === 'tok5');
        if (tok5 !== undefined) take(tok5.stream);
        for (let f = 0; f < 5; f++) {
          take(filterImage(form.samples, width, height, form.bpp, f));
        }
        if (plans.length >= 2) {
          const rec = recombineStreamsNative(plans, bandH, width * form.bpp);
          if (rec !== null) {
            const screenBytes = deflateSync(rec.stream, { level: opts.screenLevel, memLevel: 8 }).length + form.chunkBytes;
            pool.push({ form, stream: rec.stream, name: `recomb${bandH}`, screenBytes });
            screenReport.push({ name: `ct${form.colourType}/${form.order}:recomb${bandH}`, zlib6Bytes: screenBytes });
          }
        }
      } else if (opts.recombineLarge && (cheapBest.get(form) ?? Infinity) > NATIVE_SCREEN_SKIP_BYTES) {
        const rec = recombineLargeNative(form.samples, width, height, form.bpp, bandH);
        if (rec !== null) {
          const screenBytes = deflateSync(rec.stream, { level: opts.screenLevel, memLevel: 8 }).length + form.chunkBytes;
          pool.push({ form, stream: rec.stream, name: `recombL${bandH}`, screenBytes });
          screenReport.push({ name: `ct${form.colourType}/${form.order}:recombL${bandH}`, zlib6Bytes: screenBytes });
        }
      }
    }
  }
  // V9 palette recombination (opt-in via PipelineOpts.paletteRecombine):
  // for each palette form, recombine its const-0/1/2/4 filter streams
  // per bandH rows (bpp=1) and add the recombined stream to the pool.
  // Filter 0 stays in the pool as the fallback.
  if (opts.paletteRecombine) {
    const bandH = opts.recombineBandH;
    for (const form of forms) {
      if (form.colourType !== 3) continue;
      const plans: Uint8Array[] = [];
      for (const f of [0, 1, 2, 4]) {
        plans.push(filterImage(form.samples, width, height, form.bpp, f));
      }
      const rec = recombineStreamsNative(plans, bandH, width * form.bpp);
      if (rec !== null) {
        const screenBytes = deflateSync(rec.stream, { level: opts.screenLevel, memLevel: 8 }).length + form.chunkBytes;
        pool.push({ form, stream: rec.stream, name: `palrecomb${bandH}`, screenBytes });
        screenReport.push({ name: `ct3/${form.order}:palrecomb${bandH}`, zlib6Bytes: screenBytes });
      }
    }
  }
  // Rank by screen bytes; the winner is the single best distinct stream.
  pool.sort((a, b) => a.screenBytes - b.screenBytes);
  let best = pool[0];
  if (best === undefined) throw new Error('no candidate form');
  // V8 tournament: when the screen race for #1 is close (gap <=
  // tournamentGap), the zlib screen mis-ranks (fresh i006: const-0
  // ranks #1 but is the WORST under DEFLATE, -2,051 B). Rank the Top-4
  // distinct candidates within tournamentWindow by a fast bt3root
  // DEFLATE pass (bt3fast) and take its winner; the final full
  // chain/pb4/polish DEFLATE below runs on that winner. Distinctness is
  // by stream length + two sample bytes (the pool holds the same stream
  // under several names/forms). A candidate whose fast pass fails is
  // skipped; if all fail, the screen winner stands.
  let runnerUp: ImageResult['runnerUp'] = null;
  if (opts.tournament && pool.length >= 2 && pool[1].screenBytes - pool[0].screenBytes <= opts.tournamentGap) {
    // Distinctness by FNV-1a hash of the whole stream: the pool holds
    // the same stream under several names/forms, and a weak key (length
    // + sample bytes) COLLIDES on flat images — it once dropped V7's
    // i007 winner ms-fwd-4 as a "duplicate" of banded12-fwd. A full
    // hash is ~5 ms per stream and only runs when the tournament does.
    const hashStream = (s: Uint8Array): number => {
      let h = 0x811c9dc5;
      for (let i = 0; i < s.length; i++) {
        h ^= s[i];
        h = Math.imul(h, 0x01000193) >>> 0;
      }
      return h;
    };
    const seen = new Map<number, Candidate>();
    for (const c of pool) {
      const k = hashStream(c.stream);
      if (!seen.has(k) || c.screenBytes < (seen.get(k) as Candidate).screenBytes) seen.set(k, c);
    }
    const distinct = [...seen.values()].sort((a, b) => a.screenBytes - b.screenBytes);
    const cands = distinct.filter((c) => c.screenBytes <= pool[0].screenBytes + opts.tournamentWindow).slice(0, opts.tournamentTop);
    if (cands.length >= 2) {
      const ranked: Array<{ c: Candidate; bytes: number }> = [];
      for (const c of cands) {
        const out = deflateNative(c.stream, { ...NATIVE_OPTS_TOURNAMENT, bpp: c.form.bpp });
        if (out !== null) ranked.push({ c, bytes: out.length });
      }
      ranked.sort((a, b) => a.bytes - b.bytes);
      if (ranked.length >= 2) {
        best = ranked[0].c;
        runnerUp = { bytes: ranked[1].bytes, filter: ranked[1].c.name, engine: 'bt3fast' };
      }
    }
  }
  const zlibBytes = deflateZlibBest(best.stream);
  const comp: CompressResult = opts.useOptimal
    ? compressDeflate(best.stream, zlibBytes)
    : { bytes: zlibBytes, engine: 'zlib', zlibBytes };
  const filter = best.name;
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
