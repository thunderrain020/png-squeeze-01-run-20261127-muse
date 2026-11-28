// scripts/benchmark.ts — benchmark the compressor against a set (practice or
// generated): per-image and total bytes, kit score, wall-clock, and the
// per-form/per-choice screen table used for tuning.
// Usage: node scripts/benchmark.ts <input-dir> <manifest.json> [out-dir] [v1-baseline.json]
// Defaults: practice set, out to /tmp/bench-out. The optional V1 baseline
// JSON maps instance id -> V1 PNG bytes, printed as V1 -> V2 per image.
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { deflateSync } from 'node:zlib';
import { decodePng, encodePng } from '../src/png_io.ts';
import { filterImage } from '../src/filters.ts';
import { compressImage, DEFAULT_OPTS } from '../src/pipeline.ts';
import { points } from '/home/hatch/workspace/makefun-auto/png-squeeze-01-run-20261127-kit/program/scorer/checker/check.mjs';

const KIT = '/home/hatch/workspace/makefun-auto/png-squeeze-01-run-20261127-kit';
const inputDir = process.argv[2] ?? join(KIT, 'practice', 'input');
const manifestPath = process.argv[3] ?? join(KIT, 'practice', 'reference', 'manifest.json');
const outDir = process.argv[4] ?? '/tmp/bench-out';
const baselinePath = process.argv[5] ?? '';
const v1Baseline: Record<string, number> = baselinePath
  ? (JSON.parse(readFileSync(baselinePath, 'utf8')) as Record<string, number>)
  : {};

interface Key {
  width: number;
  height: number;
  theme: string;
  floor_bytes: number;
  target_bytes: number;
  scale_bytes: number;
}

const manifest = JSON.parse(readFileSync(manifestPath, 'utf8')) as {
  instances: Array<{ id: string; files: Array<{ name: string }>; key: Key }>;
};

const grouped = (n: number): string => String(n).replace(/\B(?=(\d{3})+(?!\d))/g, ',');

// V9 experiment flags (env overrides; when unset, DEFAULT_OPTS wins):
// PNG_V9_RECOMBINE=1/0, PNG_V9_RECOMB_BANDH=8, PNG_V9_PALRECOMB=1/0,
// PNG_V9_RECOMB_LARGE=1/0.
const benchOpts = {
  ...DEFAULT_OPTS,
  ...(process.env.PNG_V9_RECOMBINE !== undefined ? { recombine: process.env.PNG_V9_RECOMBINE === '1' } : {}),
  ...(process.env.PNG_V9_RECOMB_BANDH !== undefined ? { recombineBandH: parseInt(process.env.PNG_V9_RECOMB_BANDH, 10) } : {}),
  ...(process.env.PNG_V9_PALRECOMB !== undefined ? { paletteRecombine: process.env.PNG_V9_PALRECOMB === '1' } : {}),
  ...(process.env.PNG_V9_RECOMB_LARGE !== undefined ? { recombineLarge: process.env.PNG_V9_RECOMB_LARGE === '1' } : {}),
};

let totalScore = 0;
let totalBytes = 0;
let totalScale = 0;
let totalBaseline = 0;
let totalZlib9 = 0;
let totalV1 = 0;
let totalMs = 0;

console.log('id    theme  ct ord      filter   baseline    zlib9   V1 -> V2 (delta)  score   ms');
for (const inst of manifest.instances) {
  const id = inst.id;
  const key = inst.key;
  const inputBytes = new Uint8Array(readFileSync(join(inputDir, id, 'image.png')));
  const image = decodePng(inputBytes);
  // House baseline: fixed Paeth on RGBA, zlib level 9, type 6.
  const rawPaeth = filterImage(image.rgba, image.width, image.height, 4, 4);
  const baselinePng = encodePng(image.width, image.height, { colourType: 6, plte: null, trns: null }, deflateSync(rawPaeth, { level: 9 }));
  const t0 = performance.now();
  const result = compressImage(image.rgba, image.width, image.height, benchOpts);
  const t1 = performance.now();
  const ms = t1 - t0;
  // Exactness + kit score via the kit's own checker.
  const files = { 'image.png': inputBytes };
  const verdict = points(files, key, { 'image.png': result.png }) as { points: number; valid: boolean; detail: string };
  if (!verdict.valid) throw new Error(`${id}: invalid output: ${verdict.detail}`);
  const score = verdict.points;
  mkdirSync(join(outDir, id), { recursive: true });
  writeFileSync(join(outDir, id, 'image.png'), result.png);
  totalScore += score;
  totalBytes += result.bytes;
  totalScale += key.scale_bytes;
  totalBaseline += baselinePng.length;
  totalZlib9 += result.zlib9PngBytes;
  totalMs += ms;
  const v1 = v1Baseline[id];
  const v1Str = v1 !== undefined ? `${grouped(v1)} -> ${grouped(result.bytes)} (${v1 - result.bytes >= 0 ? '-' : '+'}${grouped(Math.abs(v1 - result.bytes))})` : `${grouped(result.bytes)}`;
  if (v1 !== undefined) totalV1 += v1;
  console.log(
    `${id} ${key.theme.padEnd(5)} ${String(result.colourType).padEnd(2)} ${result.order.padEnd(8)} ${result.filter.padEnd(7)} ` +
      `${String(grouped(baselinePng.length)).padStart(9)} ${String(grouped(result.zlib9PngBytes)).padStart(8)} ` +
      `${v1Str.padStart(22)} ${score.toFixed(1).padStart(7)} ${ms.toFixed(0).padStart(6)} ` +
      `[${result.engine}]${result.runnerUp ? ` runner-up ${result.runnerUp.filter} ${grouped(result.runnerUp.bytes)} [${result.runnerUp.engine}]` : ''}`,
  );
  // Tuning table: per-form/per-choice screen sizes (zlib-6 + chunk bytes).
  const best = Math.min(...result.report.map((r) => r.screenBytes));
  for (const r of result.report) {
    const mark = r.screenBytes === best ? ' *' : '  ';
    console.log(`      ${mark} ct${r.colourType} ${r.order.padEnd(8)} ${r.choice.padEnd(7)} screen ${grouped(r.screenBytes)}`);
  }
  // V7 native screen table (RGB/RGBA forms only): Top-8 by zlib-6.
  if (result.screenReport.length > 0) {
    const sBest = Math.min(...result.screenReport.map((r) => r.zlib6Bytes));
    for (const r of result.screenReport) {
      const mark = r.zlib6Bytes === sBest ? ' *' : '  ';
      console.log(`      ${mark} screen ${r.name.padEnd(24)} zlib6 ${grouped(r.zlib6Bytes)}`);
    }
  }
}

const mean = totalScore / manifest.instances.length;
const totalScoreOut = Math.floor(mean * 1000 + 0.5);
console.log(`TOTAL  score ${totalScoreOut} (mean ${mean.toFixed(1)} pts/inst)  bytes ${grouped(totalBytes)}  scale ${grouped(totalScale)} (${(100 * totalBytes / totalScale).toFixed(1)}% of scale)`);
if (totalV1 > 0) console.log(`       V1 bytes ${grouped(totalV1)} -> V2 bytes ${grouped(totalBytes)} (delta -${grouped(totalV1 - totalBytes)}, ${((100 * (totalV1 - totalBytes)) / totalV1).toFixed(1)}%)`);
console.log(`       baseline ${grouped(totalBaseline)}  zlib9 ${grouped(totalZlib9)}  runtime ${(totalMs / 1000).toFixed(1)}s`);

// Ablation table (V5 §4): if PNG_V5_ABLATE_JSON points at a JSON file with
// measured rows { label, bytes, score, runtime } for this set, print it.
const ablatePath = process.env.PNG_V5_ABLATE_JSON ?? '';
if (ablatePath) {
  const rows = JSON.parse(readFileSync(ablatePath, 'utf8')) as Array<{ label: string; bytes?: number; score?: number; runtime: string; note?: string }>;
  console.log('ABLATION (this set; bytes = PNG total, score = kit score)');
  for (const r of rows) {
    const b = r.bytes === undefined ? '-'.padStart(9) : grouped(r.bytes).padStart(9);
    const s = r.score === undefined ? '-'.padStart(7) : grouped(r.score).padStart(7);
    console.log(`  ${r.label.padEnd(28)} ${b}  ${s}  ${r.runtime.padStart(8)}${r.note ? `  ${r.note}` : ''}`);
  }
}
