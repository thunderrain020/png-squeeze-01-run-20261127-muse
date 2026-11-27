// main.ts — png-squeeze-01 entry: a modular, benchmark-driven, 100%
// deterministic lossless PNG compressor in pure TypeScript (Node 22,
// type stripping, no build step, no dependencies).
// Reads MAKEFUN_INPUT_DIR (default /input), writes MAKEFUN_OUTPUT_DIR
// (default /output); a set is i001..i008, each /input/<id>/image.png in,
// /output/<id>/image.png out.
import { mkdirSync, readdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { decodePng } from './src/png_io.ts';
import { compressImage } from './src/pipeline.ts';

const I = process.env.MAKEFUN_INPUT_DIR ?? '/input';
const O = process.env.MAKEFUN_OUTPUT_DIR ?? '/output';

for (const id of readdirSync(I).sort()) {
  const image = decodePng(new Uint8Array(readFileSync(join(I, id, 'image.png'))));
  const result = compressImage(image.rgba, image.width, image.height);
  mkdirSync(join(O, id), { recursive: true });
  writeFileSync(join(O, id, 'image.png'), result.png);
}
