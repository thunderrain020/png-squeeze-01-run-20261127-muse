// scripts/exp-v9-palette.ts — §3 gate: adaptive palette permutations
// (tsp2opt, runlen) + 16-row palette filter recombination over {0,1,2,4}
// vs the V8 palette winners under the full shipped DEFLATE (chain, pb4).
// Palette images only (i001, i005 on both sets). Usage:
//   node scripts/exp-v9-palette.ts [practice|fresh4|both]
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { decodePng, encodePng } from '../src/png_io.ts';
import { formsOf } from '../src/color_reduce.ts';
import { filterImage } from '../src/filters.ts';
import { recombineStreamsNative, deflateNative, optsForNativeSize } from '../src/deflate_zopfli.ts';

const KIT = '/home/hatch/workspace/makefun-auto/png-squeeze-01-run-20261127-kit';
const GEN4 = '/home/hatch/workspace/makefun-auto/gen-set4';
const SETS = [
  { name: 'practice', inputDir: join(KIT, 'practice', 'input') },
  { name: 'fresh4', inputDir: join(GEN4, 'input') },
];
const only = process.argv[2] ?? 'both';
const ORDERS = ['freq', 'luma', 'morton', 'cooccur', 'tsp2opt', 'runlen'];

for (const set of SETS) {
  if (only !== 'both' && only !== set.name) continue;
  const manifest = JSON.parse(readFileSync(`/tmp/v9-streams/${set.name}.json`, 'utf8')) as Array<{ id: string; bpp: number; colourType: number; order: string }>;
  console.log(`\n=== ${set.name} ===`);
  for (const entry of manifest) {
    if (entry.colourType !== 3) continue;
    const image = decodePng(new Uint8Array(readFileSync(join(set.inputDir, entry.id, 'image.png'))));
    const { width: w, height: h } = image;
    // Recover the image's colour list from the winner form (any palette
    // form carries the same colour set).
    const forms = formsOf(image.rgba, w, h);
    const winForm = forms.find((f) => f.colourType === 3 && f.order === entry.order);
    if (winForm === undefined) throw new Error(`${entry.id}: winner palette form not found`);
    const winnerStream = new Uint8Array(readFileSync(join('/tmp/v9-streams', set.name, `${entry.id}.bin`)));
    const winDeflate = deflateNative(winnerStream, optsForNativeSize(winnerStream.length));
    if (winDeflate === null) throw new Error(`${entry.id}: winner deflate failed`);
    const winPng = encodePng(w, h, winForm, winDeflate).length;
    console.log(`${entry.id} V8 winner ${entry.order}/0 = ${winPng} PNG bytes`);
    // formsOf builds all six palette orderings; measure each filter-0.
    let bestOrder = '', bestBytes = Infinity;
    for (const order of ORDERS) {
      const form = forms.find((f) => f.colourType === 3 && f.order === order);
      if (form === undefined) continue;
      const stream = filterImage(form.samples, w, h, 1, 0);
      const out = deflateNative(stream, optsForNativeSize(stream.length));
      if (out === null) throw new Error(`${entry.id}/${order}: deflate failed`);
      const pngBytes = encodePng(w, h, form, out).length;
      if (pngBytes < bestBytes) { bestBytes = pngBytes; bestOrder = order; }
      console.log(`  ${order.padEnd(8)}/0 = ${pngBytes} (${pngBytes - winPng >= 0 ? '+' : ''}${pngBytes - winPng} vs V8 winner)`);
    }
    // Palette recombination on the best ordering + on the V8 winner
    // ordering, bandH 16 and 8.
    for (const order of [bestOrder, entry.order].filter((v, i, a) => a.indexOf(v) === i)) {
      const form = forms.find((f) => f.colourType === 3 && f.order === order);
      if (form === undefined) continue;
      const plans = [0, 1, 2, 4].map((f) => filterImage(form.samples, w, h, 1, f));
      for (const bandH of [16, 8]) {
        const rec = recombineStreamsNative(plans, bandH, w);
        if (rec === null) { console.log(`  ${order}/palrecomb${bandH} = FAIL`); continue; }
        const out = deflateNative(rec.stream, optsForNativeSize(rec.stream.length));
        if (out === null) { console.log(`  ${order}/palrecomb${bandH} = DEFLATE-FAIL`); continue; }
        const pngBytes = encodePng(w, h, form, out).length;
        const used = [...new Set(rec.choices)].sort().join(',');
        console.log(`  ${order}/palrecomb${bandH} = ${pngBytes} (${pngBytes - winPng >= 0 ? '+' : ''}${pngBytes - winPng} vs V8 winner, plans used {${used}})`);
      }
    }
  }
}
