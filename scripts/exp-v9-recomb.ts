// scripts/exp-v9-recomb.ts — §2 gate: 16-row token-distribution filter
// recombination vs the V8 winner stream under the full shipped DEFLATE
// (chain, pb4, polish). Per image: V8 winner PNG bytes, recomb16 PNG
// bytes, recomb8 PNG bytes, large-guard PNG bytes (skipped forms only),
// plus per-band plan choices. Usage:
//   node scripts/exp-v9-recomb.ts [practice|fresh4|both]
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { deflateSync } from 'node:zlib';
import { decodePng, encodePng } from '../src/png_io.ts';
import { formsOf } from '../src/color_reduce.ts';
import { filterImage } from '../src/filters.ts';
import { screenCandidatesNative, recombineStreamsNative, recombineLargeNative, deflateNative, optsForNativeSize } from '../src/deflate_zopfli.ts';

const KIT = '/home/hatch/workspace/makefun-auto/png-squeeze-01-run-20261127-kit';
const GEN4 = '/home/hatch/workspace/makefun-auto/gen-set4';
const SETS = [
  { name: 'practice', inputDir: join(KIT, 'practice', 'input') },
  { name: 'fresh4', inputDir: join(GEN4, 'input') },
];
const only = process.argv[2] ?? 'both';

const hashStream = (s: Uint8Array): number => {
  let h = 0x811c9dc5;
  for (let i = 0; i < s.length; i++) {
    h ^= s[i];
    h = Math.imul(h, 0x01000193) >>> 0;
  }
  return h;
};

for (const set of SETS) {
  if (only !== 'both' && only !== set.name) continue;
  const manifest = JSON.parse(readFileSync(`/tmp/v9-streams/${set.name}.json`, 'utf8')) as Array<{ id: string; bpp: number; colourType: number; order: string; chunkBytes: number }>;
  console.log(`\n=== ${set.name} ===`);
  let totWin = 0, tot16 = 0, tot8 = 0, totL = 0;
  for (const entry of manifest) {
    const image = decodePng(new Uint8Array(readFileSync(join(set.inputDir, entry.id, 'image.png'))));
    const { width: w, height: h } = image;
    const forms = formsOf(image.rgba, w, h);
    const form = forms.find((f) => f.colourType === entry.colourType && f.order === entry.order);
    if (form === undefined) throw new Error(`${entry.id}: winner form ct${entry.colourType}/${entry.order} not found`);
    const winnerStream = new Uint8Array(readFileSync(join('/tmp/v9-streams', set.name, `${entry.id}.bin`)));
    const opts = optsForNativeSize(winnerStream.length);
    const tW0 = performance.now();
    const winDeflate = deflateNative(winnerStream, opts);
    if (winDeflate === null) throw new Error(`${entry.id}: winner deflate failed`);
    const winPng = encodePng(w, h, form, winDeflate).length;
    const winMs = performance.now() - tW0;
    totWin += winPng;
    let did16 = false, did8 = false, didL = false;
    let line = `${entry.id} ct${entry.colourType}/${entry.order} win=${winPng} (${(winMs / 1000).toFixed(1)}s)`;
    if (form.bpp >= 3) {
      // Run BOTH the standard recombination (Top-4 distinct screen plans
      // + tok5 + const-0..4) and the large guard (trimmed 4-plan pool)
      // for every RGB/RGBA form, so the gate does not depend on
      // replicating the pipeline's 150k skip decision; the pipeline
      // benchmark decides which (if any) gets picked per form.
      const cands = screenCandidatesNative(form.samples, w, h, form.bpp, 16, true);
      if (cands === null) throw new Error(`${entry.id}: screen failed`);
      const sorted = [...cands].sort((a, b) => a.zlib6Bytes - b.zlib6Bytes);
      const seen = new Set<number>();
      const plans: Uint8Array[] = [];
      const planNames: string[] = [];
      const take = (name: string, stream: Uint8Array): void => {
        const k = hashStream(stream);
        if (seen.has(k)) return;
        seen.add(k);
        plans.push(stream);
        planNames.push(name);
      };
      for (const c of sorted) {
        if (plans.length >= 4) break;
        take(c.name, c.stream);
      }
      const tok5 = cands.find((c) => c.name === 'tok5');
      if (tok5 !== undefined) take('tok5', tok5.stream);
      for (let f = 0; f < 5; f++) take(`const-${f}`, filterImage(form.samples, w, h, form.bpp, f));
      for (const bandH of [16, 8]) {
        const t0 = performance.now();
        const rec = recombineStreamsNative(plans, bandH, w * form.bpp);
        if (rec === null) { line += ` recomb${bandH}=FAIL`; continue; }
        const out = deflateNative(rec.stream, opts);
        if (out === null) { line += ` recomb${bandH}=DEFLATE-FAIL`; continue; }
        const pngBytes = encodePng(w, h, form, out).length;
        const ms = performance.now() - t0;
        const used = new Set(rec.choices).size;
        line += ` recomb${bandH}=${pngBytes} (${pngBytes - winPng >= 0 ? '+' : ''}${pngBytes - winPng}, ${(ms / 1000).toFixed(1)}s, ${used}/${plans.length} plans)`;
        if (bandH === 16) { tot16 += pngBytes; did16 = true; } else { tot8 += pngBytes; did8 = true; }
      }
      line += ` [plans: ${planNames.join(',')}]`;
      const t0 = performance.now();
      const recL = recombineLargeNative(form.samples, w, h, form.bpp, 16);
      if (recL === null) { line += ' recombL16=FAIL'; }
      else {
        const out = deflateNative(recL.stream, opts);
        if (out === null) { line += ' recombL16=DEFLATE-FAIL'; }
        else {
          const pngBytes = encodePng(w, h, form, out).length;
          totL += pngBytes;
          didL = true;
          line += ` recombL16=${pngBytes} (${pngBytes - winPng >= 0 ? '+' : ''}${pngBytes - winPng}, ${((performance.now() - t0) / 1000).toFixed(1)}s, choices ${recL.choices.join(',')})`;
        }
      }
    }
    // Totals stay comparable: variants not tested on an image count the
    // winner's bytes for that image.
    if (!did16) tot16 += winPng;
    if (!did8) tot8 += winPng;
    if (!didL) totL += winPng;
    console.log(line);
  }
  console.log(`TOTAL ${set.name}: win=${totWin} recomb16=${tot16} (delta ${tot16 - totWin >= 0 ? '+' : ''}${tot16 - totWin}) recomb8=${tot8} (delta ${tot8 - totWin >= 0 ? '+' : ''}${tot8 - totWin}) recombL=${totL}`);
}
