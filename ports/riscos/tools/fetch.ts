// Fetches RISC OS 5's modules for the riscos program: the official IOMD ROM image from RISC OS Open, checked
// against a pinned hash, split into its relocatable modules, with an index the program reads.
//
//   node components/ossys-riscos/ports/riscos/tools/fetch.ts [--out=.cache/riscos/System] [--zip=path] [--no-tools]
//
// Run from the base checkout (or with OSSYS_ROOT naming it): the paths are its, .cache/riscos among them.
//
// Writes <out>/Modules/<Title>,ffa for each module in the ROM, <out>/Modules/Index (one line a module: title,
// file, SWI chunk, SWI prefix, SWI names, *commands, tab-separated), <out>/Modules/SystemFont (the kernel's 8 by 8
// font, for the screen) and <out>/LICENCE (the Apache License 2.0
// under which RISC OS Open publishes these components). Nothing of this
// goes into git: it is fetched into .cache, as libc-test is.
//
// Copyright (c) 2026, the OSSys authors. BSD-3-Clause.

import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { existsSync, mkdirSync, readFileSync, writeFileSync, rmSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { inflateRawSync } from 'node:zlib';

export const ROM_ZIP_URL = 'https://www.riscosopen.org/zipfiles/platform/riscpc/IOMD-Soft.5.30.zip';
export const ROM_ZIP_SHA256 = '69defdaa0429c0cb22432eb5df648cde51a73b1810cf77e6ccaded2418853dfa';
const ROM_ENTRY = 'soft/!Boot/Resources/SoftLoad/riscos';
const CHAIN = 0x17c18;
const ROM_BASE = 0xfc000000; // where the ROM is in a Risc PC's memory: some modules hold addresses within themselves // the module chain in this ROM: a length word (itself included) before each module, 0 at the end

// Modules the riscos program provides itself (or that drive hardware an emulated task never sees).
const LEFT_OUT = new Set(['UtilityModule', 'Podule', 'FileSwitch', 'ResourceFS', 'FPEmulator']);

const LICENCE_NOTE = `The modules in this directory are taken unchanged from RISC OS Open's IOMD ROM image
(${ROM_ZIP_URL}, RISC OS 5.30). RISC OS Open publishes most of RISC OS, including the
Kernel, BASIC, the SharedCLibrary (RISC_OSLib), MessageTrans, the FontManager and the ROM fonts,
under the Apache License, Version 2.0: https://www.apache.org/licenses/LICENSE-2.0
See https://www.riscosopen.org/content/documents/licences for the terms of each component.
`;

function u32(b: Uint8Array, o: number): number {
  return (b[o]! | (b[o + 1]! << 8) | (b[o + 2]! << 16) | (b[o + 3]! << 24)) >>> 0;
}
function cstr(b: Uint8Array, o: number, max = 256): string {
  let e = o;
  while (e < b.length && e < o + max && b[e] !== 0) e++;
  return Buffer.from(b.subarray(o, e)).toString('latin1');
}

/** One entry of a zip file, by name (stored or deflated). */
export function unzipEntry(zip: Uint8Array, name: string): Uint8Array {
  let eocd = zip.length - 22;
  while (eocd >= 0 && u32(zip, eocd) !== 0x06054b50) eocd--;
  if (eocd < 0) throw new Error('not a zip file');
  const count = zip[eocd + 10]! | (zip[eocd + 11]! << 8);
  let p = u32(zip, eocd + 16);
  for (let i = 0; i < count; i++) {
    const method = zip[p + 10]! | (zip[p + 11]! << 8);
    const csize = u32(zip, p + 20);
    const nlen = zip[p + 28]! | (zip[p + 29]! << 8);
    const xlen = zip[p + 30]! | (zip[p + 31]! << 8);
    const clen = zip[p + 32]! | (zip[p + 33]! << 8);
    const local = u32(zip, p + 42);
    const n = cstr(zip, p + 46, nlen);
    if (n === name) {
      const lnlen = zip[local + 26]! | (zip[local + 27]! << 8);
      const lxlen = zip[local + 28]! | (zip[local + 29]! << 8);
      const data = zip.subarray(local + 30 + lnlen + lxlen, local + 30 + lnlen + lxlen + csize);
      if (method === 0) return data;
      if (method === 8) return inflateRawSync(data);
      throw new Error(`zip method ${method} not supported`);
    }
    p += 46 + nlen + xlen + clen;
  }
  throw new Error(`${name} not in the zip`);
}

export interface ModuleInfo {
  title: string;
  file: string;
  swiBase: number;
  prefix: string;
  swis: string[];
  commands: string[];
  data: Uint8Array;
  address: number; // where it ran in the ROM
}

/** A module's header: title, SWI chunk and names, commands. */
export function describe(m: Uint8Array): Omit<ModuleInfo, 'file' | 'data' | 'address'> {
  const title = cstr(m, u32(m, 16), 64);
  const swiBase = u32(m, 28) & ~63;
  const dec = u32(m, 36);
  let prefix = '';
  const swis: string[] = [];
  if (swiBase && dec && dec < m.length) {
    let o = dec;
    prefix = cstr(m, o);
    o += prefix.length + 1;
    while (o < m.length && m[o] !== 0) {
      const s = cstr(m, o);
      swis.push(s);
      o += s.length + 1;
    }
  }
  const commands: string[] = [];
  const ct = u32(m, 24);
  if (ct && ct < m.length) {
    let o = ct;
    while (o < m.length && m[o] !== 0) {
      const n = cstr(m, o);
      commands.push(n);
      o = ((o + n.length + 1 + 3) & ~3) + 16;
    }
  }
  return { title, swiBase, prefix, swis, commands };
}

/** The kernel's system font (HardFont): 224 characters of 8 bytes from the space, found by its first glyphs. */
export function findSystemFont(rom: Uint8Array): Uint8Array | null {
  const sig = [0, 0, 0, 0, 0, 0, 0, 0, 0x18, 0x18, 0x18, 0x18, 0x18, 0, 0x18, 0];
  for (let o = 0; o + 224 * 8 <= rom.length; o += 4) {
    let ok = true;
    for (let i = 0; i < sig.length && ok; i++) ok = rom[o + i] === sig[i];
    if (ok) return rom.slice(o, o + 224 * 8);
  }
  return null;
}

/** Splits a ROM's module chain. */
export function splitRom(rom: Uint8Array, chain = CHAIN): ModuleInfo[] {
  const out: ModuleInfo[] = [];
  for (let o = chain; o + 4 <= rom.length; ) {
    const len = u32(rom, o);
    if (len === 0) break;
    if (len < 52 || o + len > rom.length) throw new Error(`bad module chain at ${o.toString(16)}`);
    const data = rom.slice(o + 4, o + len);
    const d = describe(data);
    out.push({ ...d, file: `${d.title.replace(/[^A-Za-z0-9!_-]/g, '_')},ffa`, data, address: ROM_BASE + o + 4 });
    o += len;
  }
  return out;
}

// SharedUnixLibrary, the support module of UnixLib (GCCSDK's C library for programs ported to RISC OS), which every
// UnixLib program asks for at its start (RMEnsure SharedUnixLibrary ... RMLoad System:Modules.SharedULib). The
// GCCSDK developers' package of it, from riscos.info's package index: the module unchanged, and the package's
// Copyright file, its licence (the revised BSD licence of UnixLib, with the notices of the parts UnixLib took from
// others), which the add-on carries.
export const SULIB_ZIP_URL = 'https://www.riscos.info/packages/arm/Develop/gcc/SharedUnixLibrary_1.16-1.zip';
export const SULIB_ZIP_SHA256 = '1c3adacacb22cd4e3efd1af24f0160bd500710f3ade726ba726c6a67dfd4ee6e';
export const SULIB_ZIP = 'SharedUnixLibrary_1.16-1.zip';
export const SULIB_COPYRIGHT = 'RiscPkg/Copyright';
const SULIB_ENTRY = 'System/310/Modules/SharedULib';
const SULIB_INDEX = ['SharedUnixLibrary', 'SharedULib,ffa', '55c80', 'SharedUnixLibrary', 'RegisterUpCall,DeRegisterUpCall,SetValue,Count,Initialise', '', ''];

// The tests' C programs, from RISC OS Open's stable hard disc image (not the add-on: only for the tests, into .cache):
// djpeg and cjpeg (the Independent JPEG Group's, IJG licence), MD5 and Squash, each linked with the SharedCLibrary's stubs.
export const HD4_ZIP_URL = 'https://www.riscosopen.org/zipfiles/platform/common/HardDisc4.5.30.zip';
export const HD4_ZIP_SHA256 = '2d0ae90df9412622950b05d1b95dbb07ed95c144213e7d677401a75c330c570e';
const TOOLS: Record<string, string> = {
  'HardDisc4/Utilities/!ChangeFSI/djpeg/djpeg': 'djpeg,ff8',
  'HardDisc4/Utilities/!ChangeFSI/cjpeg': 'cjpeg,ff8',
  'HardDisc4/!Boot/Resources/!Internet/bin/MD5': 'md5,ff8',
  'HardDisc4/Apps/!Squash/Squash': 'squash,ff8',
};

// The printer drivers, from RISC OS Open's stable hard disc image (its !Printers, Apache 2.0), for the add-on: PDriver
// (the sharer, whose SWIs the drivers serve) and PDriverPS (the PostScript driver), unchanged, with the files PDriverPS
// reads (the prologues and the paper sizes), which the personality names as !Printers would (System:Printers.ps...).
// Their Index lines are written here (the modules are squeezed: their headers are not readable as they are); neither
// has *commands, and PDriverPS no SWIs of its own.
const PRINTERS = 'HardDisc4/Printing/!Printers/';
export const PRINT_MODULES: Record<string, string[]> = {
  'Modules/PDriver': ['PDriver', 'PDriver,ffa', '80140', 'PDriver', 'Info,SetInfo,CheckFeatures,PageSize,SetPageSize,SelectJob,CurrentJob,FontSWI,EndJob,AbortJob,Reset,GiveRectangle,DrawPage,GetRectangle,CancelJob,ScreenDump,EnumerateJobs,SetPrinter,CancelJobWithError,SelectIllustration,InsertIllustration,DeclareFont,DeclareDriver,RemoveDriver,SelectDriver,EnumerateDrivers,MiscOp,MiscOpForDriver,SetDriver,JPEGSWI', '', ''],
  'Modules/PDriverPS': ['PDriverPS', 'PDriverPS,ffa', '0', '', '', '', ''],
};
export const PRINT_FILES = ['ps/PSFiles/PSprolog', 'ps/PSFiles/Level1/PSprolog2', 'ps/PSFiles/Level2/PSprolog2', 'ps/PSFiles/PSepilog', 'ps/Paper/a4', 'ps/Paper/letter'];

// 26-bit C programs for the shim's tests (Apache 2.0), from RISC OS Open's IOMD source tree, when that archive has been
// put in .cache/riscos/dl by hand (it is large, and its address changes with each build): makegen, and SpriteExtend's
// test programs with the sprite file they read, and the Wimp's test application (a 26-bit desktop task). Without it,
// those tests are skipped.
export const SRC_TAR = 'src-iomd-dev.tar.bz2';
export const SRC_TAR_SHA256 = '2d40f7b082323f15951becb4f018f9c010a88bda07bd9ce40e0e97bbc658cfaf';
const SRC_PROGRAMS: Record<string, string> = {
  'IOMDHAL/RiscOS/Sources/Toolbox/ToolboxLib/toolboxlib/tools/MakeGen/makegen,ff8': 'makegen,ff8',
  'IOMDHAL/RiscOS/Sources/Video/Render/SprExtend/Test/spr37,ff8': 'spr37,ff8',
  'IOMDHAL/RiscOS/Sources/Video/Render/SprExtend/Test/spr56,ff8': 'spr56,ff8',
  'IOMDHAL/RiscOS/Sources/Video/Render/SprExtend/Test/Sprites3,ff9': 'Sprites3,ff9',
  'IOMDHAL/RiscOS/Sources/Desktop/Wimp/TestO/!Test/!Run,feb': '!WTest/!Run,feb',
  'IOMDHAL/RiscOS/Sources/Desktop/Wimp/TestO/!Test/!RUNIMAGE,ff8': '!WTest/!RunImage,ff8',
  'IOMDHAL/RiscOS/Sources/Desktop/Wimp/TestO/!Test/!Sprites,ff9': '!WTest/!Sprites,ff9',
  'IOMDHAL/RiscOS/Sources/Desktop/Wimp/TestO/!Test/Templates,fec': '!WTest/Templates,fec',
  'IOMDHAL/RiscOS/Sources/Desktop/Wimp/TestO/!Test/sprites,ff9': '!WTest/Sprites,ff9',
};

function extractSourcePrograms(tar: string, to: string): boolean {
  if (!existsSync(tar)) return false;
  const hash = createHash('sha256').update(readFileSync(tar)).digest('hex');
  if (hash !== SRC_TAR_SHA256) throw new Error(`${tar}: sha256 ${hash}, expected ${SRC_TAR_SHA256}`);
  mkdirSync(to, { recursive: true });
  // Node has no bzip2: Python's tarfile reads it.
  const script = 'import os,sys,tarfile\nt=tarfile.open(sys.argv[1])\nfor a,b in zip(sys.argv[3::2],sys.argv[4::2]):\n  p=sys.argv[2]+"/"+b\n  os.makedirs(os.path.dirname(p),exist_ok=True)\n  open(p,"wb").write(t.extractfile(a).read())\n';
  const args = Object.entries(SRC_PROGRAMS).flat();
  const r = spawnSync('python3', ['-I', '-c', script, tar, to, ...args], { encoding: 'utf8' });
  if (r.status !== 0) throw new Error(`extracting from ${tar}: ${r.stderr}`);
  return true;
}

/** A file from the cache, else fetched into it; checked against its hash either way. */
export async function cached(path: string, url: string, sha256: string): Promise<Uint8Array> {
  let data: Uint8Array;
  if (existsSync(path)) data = readFileSync(path);
  else {
    console.log(`fetching ${url}`);
    const res = await fetch(url, { headers: { 'user-agent': 'riscos-fetch' } });
    if (!res.ok) throw new Error(`${url}: ${res.status}`);
    data = new Uint8Array(await res.arrayBuffer());
    mkdirSync(dirname(path), { recursive: true });
    writeFileSync(path, data);
  }
  const hash = createHash('sha256').update(data).digest('hex');
  if (hash !== sha256) throw new Error(`${path}: sha256 ${hash}, expected ${sha256}`);
  return data;
}

async function main(): Promise<void> {
  const args = Object.fromEntries(process.argv.slice(2).map((a) => a.replace(/^--/, '').split('=') as [string, string]));
  const root = resolve(process.env.OSSYS_ROOT ?? '.');
  const out = resolve(root, args.out ?? '.cache/riscos/System');
  const dl = resolve(root, '.cache/riscos/dl');
  const zip = await cached(args.zip ?? join(dl, 'IOMD-Soft.5.30.zip'), ROM_ZIP_URL, ROM_ZIP_SHA256);
  const rom = unzipEntry(zip, ROM_ENTRY);
  const mods = splitRom(rom);
  const dir = join(out, 'Modules');
  rmSync(dir, { recursive: true, force: true });
  mkdirSync(dir, { recursive: true });
  const index: string[] = ['# title\tfile\tSWI chunk\tprefix\tSWIs\tcommands\taddress in the ROM (from RISC OS 5.30, IOMD)'];
  for (const m of mods) {
    writeFileSync(join(dir, m.file), m.data);
    if (LEFT_OUT.has(m.title)) continue;
    index.push([m.title, m.file, m.swiBase.toString(16), m.prefix, m.swis.join(','), m.commands.join(','), m.address.toString(16)].join('\t'));
  }
  const sulib = await cached(join(dl, SULIB_ZIP), SULIB_ZIP_URL, SULIB_ZIP_SHA256);
  writeFileSync(join(dir, SULIB_INDEX[1]!), unzipEntry(sulib, SULIB_ENTRY));
  index.push(SULIB_INDEX.join('\t'));
  const hd4 = await cached(join(dl, 'HardDisc4.5.30.zip'), HD4_ZIP_URL, HD4_ZIP_SHA256);
  for (const [from, line] of Object.entries(PRINT_MODULES)) {
    writeFileSync(join(dir, line[1]!), unzipEntry(hd4, PRINTERS + from));
    index.push(line.join('\t'));
  }
  const printers = join(out, 'Printers');
  rmSync(printers, { recursive: true, force: true });
  for (const f of PRINT_FILES) {
    mkdirSync(dirname(join(printers, f)), { recursive: true });
    writeFileSync(join(printers, f), unzipEntry(hd4, PRINTERS + f));
  }
  writeFileSync(join(dir, 'Index'), index.join('\n') + '\n');
  writeFileSync(join(out, 'LICENCE'), LICENCE_NOTE);
  // Kept beside the modules, so that whatever packs them (the development image, the tests) takes it too.
  const font = findSystemFont(rom);
  if (font) writeFileSync(join(dir, 'SystemFont'), font);
  console.log(`${mods.length} modules into ${dir}`);
  if (!('no-tools' in args)) {
    const tools = resolve(root, '.cache/riscos/Tools');
    mkdirSync(tools, { recursive: true });
    for (const [from, to] of Object.entries(TOOLS)) writeFileSync(join(tools, to), unzipEntry(hd4, from));
    console.log(`${Object.keys(TOOLS).length} test programs into ${tools}`);
    if (extractSourcePrograms(join(dl, SRC_TAR), join(tools, '26bit'))) console.log(`26-bit test programs into ${tools}/26bit`);
  }
}

if (process.argv[1] && resolve(process.argv[1]) === resolve(new URL(import.meta.url).pathname)) {
  main().catch((e: unknown) => {
    console.error(e instanceof Error ? e.message : e);
    process.exit(1);
  });
}
