// The Wimp's sprite file out of RISC OS 5's ROM, for the file-type icons of the image's /usr/systems/riscos/riscos/!Boot.
//
//   node sprites.ts extract <Messages module> <out file>      the Wimp's Sprites (Resources.Wimp.Sprites, in ResourceFS
//                                                             inside the module that holds the ROM's resources)
//   node sprites.ts select <png dir> <out dir> <manifest>     file_xxx.png of each type with three hexadecimal digits
//                                                             that OSSys does not show by an extension of its own
//                                                             (the manifest's desktop.types), as riscos_file_xxx.png
//
// The same bytes are RISC OS Open's Sources/Desktop/Wimp/Resources/UK/Sovereign/Sprites,ff9, in a component whose
// LICENSE is the Apache License 2.0 (checked against the IOMD source tree 5.31 when that is in .cache/riscos/dl).
//
// Copyright (c) 2026, the OSSys authors. BSD-3-Clause.

import { createHash } from 'node:crypto';
import { mkdirSync, readdirSync, readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { deflateSync, inflateSync } from 'node:zlib';

const WANT = 'Resources.Wimp.Sprites';

function u32(b: Uint8Array, o: number): number {
  return (b[o]! | (b[o + 1]! << 8) | (b[o + 2]! << 16) | (b[o + 3]! << 24)) >>> 0;
}

/** A file of the ResourceFS data in a module: each is five words (total size, load, execution, length, attributes), its
 * path, padded to a word, the length again (a word more) and the bytes. Found by its path. */
export function resourceFile(module: Uint8Array, path: string): Uint8Array | null {
  const all = Buffer.from(module.buffer, module.byteOffset, module.length), name = Buffer.from(path + '\0', 'latin1');
  for (let at = all.indexOf(name); at >= 20; at = all.indexOf(name, at + 1)) {
    const length = u32(all, at - 8), data = at + ((name.length + 3) & ~3);
    if (u32(all, at - 4) !== 3 || u32(all, data) !== length + 4) continue;
    return all.subarray(data + 4, data + 4 + length);
  }
  return null;
}

function extract(module: string, out: string): void {
  const file = resourceFile(readFileSync(module), WANT);
  if (!file) throw new Error(`${WANT} is not in ${module}`);
  mkdirSync(dirname(out), { recursive: true });
  writeFileSync(out, file);
  console.log(`${out}: ${file.length} bytes, sha256 ${createHash('sha256').update(file).digest('hex')}`);
}

/** A PNG file with its image data compressed (riscos writes it stored, which suits a program with no zlib). */
function squeeze(png: Buffer): Buffer {
  const crcTable = Array.from({ length: 256 }, (_, n) => { let c = n; for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; return c >>> 0; });
  const crc = (b: Buffer): number => { let c = 0xffffffff; for (const x of b) c = crcTable[(c ^ x) & 255]! ^ (c >>> 8); return (c ^ 0xffffffff) >>> 0; };
  const chunk = (type: string, data: Buffer): Buffer => {
    const body = Buffer.concat([Buffer.from(type, 'latin1'), data]), out = Buffer.alloc(body.length + 8);
    out.writeUInt32BE(data.length, 0); body.copy(out, 4); out.writeUInt32BE(crc(body), body.length + 4);
    return out;
  };
  const parts: Buffer[] = [png.subarray(0, 8)], idat: Buffer[] = [];
  for (let at = 8; at < png.length;) {
    const n = png.readUInt32BE(at), type = png.toString('latin1', at + 4, at + 8), data = png.subarray(at + 8, at + 8 + n);
    if (type === 'IDAT') idat.push(data);
    else if (type === 'IEND') parts.push(chunk('IDAT', deflateSync(inflateSync(Buffer.concat(idat)), { level: 9 })), chunk('IEND', Buffer.alloc(0)));
    else parts.push(chunk(type, data));
    at += n + 12;
  }
  return Buffer.concat(parts);
}

function select(pngs: string, out: string, manifest: string): void {
  const types = Object.keys(JSON.parse(readFileSync(manifest, 'utf8')).desktop.types as Record<string, string>).map((t) => t.toLowerCase());
  mkdirSync(out, { recursive: true });
  let n = 0;
  for (const f of readdirSync(pngs).sort()) {
    const m = /^file_([0-9a-f]{3})\.png$/.exec(f);
    if (!m || types.includes(m[1]!)) continue;
    writeFileSync(join(out, `riscos_${f}`), squeeze(readFileSync(join(pngs, f))));
    n++;
  }
  console.log(`${n} file types`);
}

if (process.argv[1] && process.argv[1].endsWith('sprites.ts')) {
  const [cmd, a, b, c] = process.argv.slice(2);
  if (cmd === 'extract' && a && b) extract(a, b);
  else if (cmd === 'select' && a && b && c) select(a, b, c);
  else { console.error('usage: sprites.ts extract <module> <file> | select <png dir> <out dir> <manifest>'); process.exit(2); }
}
