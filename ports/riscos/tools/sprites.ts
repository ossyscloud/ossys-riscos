// The Wimp's sprite files out of RISC OS Open's releases, for the file-type icons of the image's
// /usr/systems/riscos/riscos/!Boot.
//
//   node sprites.ts extract <Messages module> <out file>      the Wimp's Sprites (Resources.Wimp.Sprites, in ResourceFS
//                                                             inside the module that holds the ROM's resources): 90 dots
//                                                             an inch, 34 pixels an icon
//   node sprites.ts extract11 <cache dir> <out file>          the same theme's Sprites11, for 180 dots an inch: 68 pixels an
//                                                             icon, the same pictures drawn finer. From RISC OS Open's
//                                                             stable hard disc image 5.30 (fetched into <cache dir>/dl, as
//                                                             fetch.ts does, checked by its SHA-256), where it is the
//                                                             Sovereign theme's: !Boot/Resources/!ThemeDefs/Themes/Sovereign/Sprites11
//   node sprites.ts select <out dir> <manifest> <png dir> <png dir at twice the pixels>
//                                                             file_xxx.png of each type with three hexadecimal digits that
//                                                             OSSys does not show by an extension of its own (the manifest's
//                                                             desktop.types), as riscos_file_xxx.png, and where the second
//                                                             directory has the same picture at twice the pixels, that as the
//                                                             sprite's companion, riscos_file_xxx@2x.png
//
// Both files are RISC OS Open's Sources/Desktop/Wimp/Resources/UK/Sovereign (Sprites, and DiscSprites/Sprites11) in the IOMD
// source tree 5.31, in a component whose LICENSE is the Apache License 2.0 (checked against that tree when it is in
// .cache/riscos/dl: the bytes are the same).
//
// Copyright (c) 2026, the OSSys authors. BSD-3-Clause.

import { createHash } from 'node:crypto';
import { existsSync, mkdirSync, readdirSync, readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { cached, HD4_ZIP_SHA256, HD4_ZIP_URL, unzipEntry } from './fetch.ts';
import { deflateSync, inflateSync } from 'node:zlib';

const WANT = 'Resources.Wimp.Sprites';
const HD4_ENTRY = 'HardDisc4/!Boot/Resources/!ThemeDefs/Themes/Sovereign/Sprites11';
const SPRITES11_SHA256 = '7117508350a6d6f212b23b07b6675e04c6baac33e55549fbb49a85f1d9f01c34';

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

async function extract11(cache: string, out: string): Promise<void> {
  const zip = await cached(join(cache, 'dl/HardDisc4.5.30.zip'), HD4_ZIP_URL, HD4_ZIP_SHA256);
  const file = unzipEntry(zip, HD4_ENTRY);
  const hash = createHash('sha256').update(file).digest('hex');
  if (hash !== SPRITES11_SHA256) throw new Error(`${HD4_ENTRY}: sha256 ${hash}, expected ${SPRITES11_SHA256}`);
  mkdirSync(dirname(out), { recursive: true });
  writeFileSync(out, file);
  console.log(`${out}: ${file.length} bytes, sha256 ${hash}`);
}

/** A PNG file as small as it goes: an 8-bit RGBA picture of at most 256 colours (with their transparency) becomes an indexed
 * one, and the image data is compressed (riscos writes it stored, which suits a program with no zlib). */
function squeeze(png: Buffer): Buffer {
  const crcTable = Array.from({ length: 256 }, (_, n) => { let c = n; for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; return c >>> 0; });
  const crc = (b: Buffer): number => { let c = 0xffffffff; for (const x of b) c = crcTable[(c ^ x) & 255]! ^ (c >>> 8); return (c ^ 0xffffffff) >>> 0; };
  const chunk = (type: string, data: Buffer): Buffer => {
    const body = Buffer.concat([Buffer.from(type, 'latin1'), data]), out = Buffer.alloc(body.length + 8);
    out.writeUInt32BE(data.length, 0); body.copy(out, 4); out.writeUInt32BE(crc(body), body.length + 4);
    return out;
  };
  const chunks: { type: string; data: Buffer }[] = [];
  for (let at = 8; at < png.length;) {
    const n = png.readUInt32BE(at);
    chunks.push({ type: png.toString('latin1', at + 4, at + 8), data: png.subarray(at + 8, at + 8 + n) });
    at += n + 12;
  }
  const head = chunks.find((c) => c.type === 'IHDR')!.data;
  const w = head.readUInt32BE(0), h = head.readUInt32BE(4);
  const raw = inflateSync(Buffer.concat(chunks.filter((c) => c.type === 'IDAT').map((c) => c.data)));
  let image = raw, ihdr = head, extra: Buffer[] = [];
  if (head[8] === 8 && head[9] === 6 && raw.length === h * (1 + 4 * w)) {
    const colours = new Map<number, number>(), index = Buffer.alloc(h * (1 + w));
    let plain = true;
    for (let y = 0; y < h && plain; y++) {
      if (raw[y * (1 + 4 * w)] !== 0) { plain = false; break; }
      for (let x = 0; x < w; x++) {
        const o = y * (1 + 4 * w) + 1 + 4 * x, key = raw[o + 3] === 0 ? 0 : raw.readUInt32BE(o);
        let i = colours.get(key);
        if (i === undefined) { i = colours.size; colours.set(key, i); }
        if (i > 255) { plain = false; break; }
        index[y * (1 + w) + 1 + x] = i;
      }
    }
    if (plain) {
      const plte = Buffer.alloc(3 * colours.size), trns = Buffer.alloc(colours.size);
      for (const [key, i] of colours) { plte[3 * i] = key >>> 24; plte[3 * i + 1] = (key >>> 16) & 255; plte[3 * i + 2] = (key >>> 8) & 255; trns[i] = key & 255; }
      ihdr = Buffer.from(head); ihdr[9] = 3;
      image = index;
      extra = [chunk('PLTE', plte), ...(trns.some((v) => v !== 255) ? [chunk('tRNS', trns)] : [])];
    }
  }
  return Buffer.concat([png.subarray(0, 8), chunk('IHDR', ihdr), ...extra, chunk('IDAT', deflateSync(image, { level: 9 })), chunk('IEND', Buffer.alloc(0))]);
}

function select(out: string, manifest: string, base: string, double: string): void {
  const types = Object.keys(JSON.parse(readFileSync(manifest, 'utf8')).desktop.types as Record<string, string>).map((t) => t.toLowerCase());
  mkdirSync(out, { recursive: true });
  let n = 0, pairs = 0;
  for (const f of readdirSync(base).sort()) {
    const m = /^file_([0-9a-f]{3})\.png$/.exec(f);
    if (!m || types.includes(m[1]!)) continue;
    const small = readFileSync(join(base, f));
    writeFileSync(join(out, `riscos_${f}`), squeeze(small));
    n++;
    // (The companion: the same picture at twice the pixels, where the other set has it.)
    const big = existsSync(join(double, f)) ? readFileSync(join(double, f)) : null;
    if (big && big.readUInt32BE(16) === 2 * small.readUInt32BE(16) && big.readUInt32BE(20) === 2 * small.readUInt32BE(20)) {
      writeFileSync(join(out, `riscos_${f.replace(/\.png$/, '@2x.png')}`), squeeze(big));
      pairs++;
    }
  }
  console.log(`${n} file types, ${pairs} with a companion at twice the pixels`);
}

if (process.argv[1] && process.argv[1].endsWith('sprites.ts')) {
  const [cmd, a, b, ...rest] = process.argv.slice(2);
  if (cmd === 'extract' && a && b) extract(a, b);
  else if (cmd === 'extract11' && a && b) extract11(a, b).catch((e: unknown) => { console.error(e instanceof Error ? e.message : e); process.exit(1); });
  else if (cmd === 'select' && a && b && rest.length === 2) select(a, b, rest[0]!, rest[1]!);
  else { console.error('usage: sprites.ts extract <module> <file> | extract11 <cache dir> <file> | select <out dir> <manifest> <png dir> <png dir at twice the pixels>'); process.exit(2); }
}
