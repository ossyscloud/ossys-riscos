// Builds the RISC OS add-on from what fetch.ts put into .cache/riscos: one archive that `riscos` fetches at its first
// start from OSSys's own site, checks against the hash it was built with, and unpacks into
// /home/!Boot/Resources/emulators/RISCOS.
//
//   node components/ossys-riscos/ports/riscos/tools/addon.ts [--cache=.cache/riscos] [--out=.cache/riscos/addon] [--no-lock]
//
// Run from the base checkout (or with OSSYS_ROOT naming it): the paths are its.
//
// The archive is a POSIX ustar, uncompressed (a web server may compress it on the wire: curl asks for that), made
// the same way each time (names sorted, fixed times, owners and modes), so the same inputs give the same SHA-256. It
// holds:
//   System/Modules/...   RISC OS 5's modules from the ROM (their fonts and the ROM applications' resources are inside
//                        them: ROMFonts, Messages), with the Index and the system font the program reads, and the
//                        printer drivers PDriver and PDriverPS from the hard disc image's !Printers
//   System/Printers/...  the files PDriverPS reads: its PostScript prologues and paper sizes (!Printers' ps directory)
//   Tools/26bit/...      the 26-bit test programs, when fetch.ts found them (a pinned copy)
//   Manifest.json        every component: name, file, size, sha256, origin, licence
//   LICENCE              what the terms are, and where each notice is
//   Licences/...         the Apache License 2.0 in full, and each component's own notice that its licence asks to keep
// The archive's SHA-256 goes into addon.lock beside the recipe (ours, in git), which build.sh compiles into riscos.
// Nothing fetched goes into git.
//
// Copyright (c) 2026, the OSSys authors. BSD-3-Clause.

import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { existsSync, mkdirSync, readdirSync, readFileSync, writeFileSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { HD4_ZIP_URL, PRINT_FILES, PRINT_MODULES, SRC_TAR, SRC_TAR_SHA256, SULIB_COPYRIGHT, SULIB_ZIP, SULIB_ZIP_SHA256, SULIB_ZIP_URL, unzipEntry } from './fetch.ts';

export const ADDON_VERSION = '5.30-3';
export const ADDON_FILE = `riscos-addon-${ADDON_VERSION}.tar`;
const MTIME = 1798761600; // 1 January 2027, for every entry
const SRC_ROOT = 'IOMDHAL/RiscOS/';
const APACHE_URL = 'https://www.apache.org/licenses/LICENSE-2.0.txt';
const APACHE_SHA256 = 'cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30';
const ORIGIN_ROM = 'RISC OS Open, IOMD ROM 5.30 (https://www.riscosopen.org/zipfiles/platform/riscpc/IOMD-Soft.5.30.zip)';
const ORIGIN_SRC = `RISC OS Open, IOMD source tree 5.31 (${SRC_TAR})`;
const ORIGIN_HD4 = `RISC OS Open, the stable hard disc image 5.30, its !Printers (${HD4_ZIP_URL})`;
const ORIGIN_SULIB = `the GCCSDK developers, the package SharedUnixLibrary 1.16-1 (${SULIB_ZIP_URL})`;

/** Notices beside the Apache licence: the file in the source tree, and the modules (by title) they cover. */
const NOTICES: { file: string; src: string; modules: string[]; licence: string }[] = [
  { file: 'SpriteExtend', src: 'Sources/Video/Render/SprExtend/LICENSE', modules: ['SpriteExtend'], licence: 'Apache-2.0 AND IJG' },
  { file: 'Internet', src: 'Sources/Networking/AUN/Internet/LICENSE', modules: ['Internet'], licence: 'Apache-2.0 AND BSD-4-Clause' },
  { file: 'TCPIPLibs', src: 'Sources/Lib/TCPIPLibs/LICENSE', modules: ['Internet', 'Resolver', 'DHCP', 'Freeway', 'ShareFS', 'LanManFS', 'MbufManager', 'BootNet'], licence: 'Apache-2.0 AND BSD-4-Clause' },
  { file: 'InetRes', src: 'Sources/SystemRes/InetRes/LICENSE', modules: ['Internet'], licence: 'Apache-2.0 AND BSD-4-Clause' },
  { file: 'MimeMap', src: 'Sources/Networking/MimeMap/LICENSE', modules: ['MimeMap'], licence: 'BSD-3-Clause' },
  { file: 'RTC', src: 'Sources/HWSupport/RTC/LICENSE', modules: ['RTC'], licence: 'BSD-3-Clause' },
  { file: 'BlendTable', src: 'Sources/Video/Render/BlendTable/LICENSE', modules: ['BlendTable'], licence: 'BSD-3-Clause' },
  { file: 'WindowScroll', src: 'Sources/Desktop/WindowScroll/LICENSE', modules: ['WindowScroll'], licence: 'BSD-3-Clause' },
  { file: 'Squash', src: 'Sources/Programmer/Squash/LICENSE', modules: ['Squash'], licence: 'Apache-2.0 AND BSD-3-Clause' },
  { file: 'SharedSound', src: 'Sources/Audio/SharedSnd/LICENSE', modules: ['SharedSound'], licence: 'BSD-3-Clause' },
];
const APACHE_SRC = 'Sources/Kernel/LICENSE'; // the full Apache License 2.0, as each Apache component carries it

const sha256 = (b: Uint8Array): string => createHash('sha256').update(b).digest('hex');

/** The licence texts the add-on carries, kept here (../notices, by their paths in RISC OS Open's source tree), so that the build needs no source archive for them. */
const KEPT = resolve(dirname(new URL(import.meta.url).pathname), '..', 'notices');

/** A text from RISC OS Open's source tree: the copy kept in ../notices, else the unpacked tree in dl/src, else the tarball (Python reads bzip2). */
function sourceText(dl: string, path: string): Uint8Array | null {
  const kept = join(KEPT, path);
  if (existsSync(kept)) return readFileSync(kept);
  const unpacked = join(dl, 'src', SRC_ROOT, path);
  if (existsSync(unpacked)) return readFileSync(unpacked);
  const tar = join(dl, SRC_TAR);
  if (!existsSync(tar)) return null;
  if (sha256(readFileSync(tar)) !== SRC_TAR_SHA256) throw new Error(`${tar}: not the pinned tarball`);
  const r = spawnSync('python3', ['-I', '-c', 'import sys,tarfile\nsys.stdout.buffer.write(tarfile.open(sys.argv[1]).extractfile(sys.argv[2]).read())', tar, SRC_ROOT + path], { maxBuffer: 1 << 24 });
  return r.status === 0 ? new Uint8Array(r.stdout) : null;
}

async function apacheText(dl: string): Promise<Uint8Array> {
  const own = sourceText(dl, APACHE_SRC);
  if (own && sha256(own) === APACHE_SHA256) return own;
  const cached = join(dl, 'LICENSE-2.0.txt');
  let data: Uint8Array;
  if (existsSync(cached)) data = readFileSync(cached);
  else {
    const res = await fetch(APACHE_URL, { headers: { 'user-agent': 'riscos-addon' } });
    if (!res.ok) throw new Error(`${APACHE_URL}: ${res.status}`);
    data = new Uint8Array(await res.arrayBuffer());
    writeFileSync(cached, data);
  }
  if (sha256(data) !== APACHE_SHA256) throw new Error(`${cached}: not the pinned Apache License 2.0 text`);
  return data;
}

/** One ustar header and the data padded to 512 bytes. */
function tarEntry(name: string, data: Uint8Array | null): Uint8Array {
  const h = Buffer.alloc(512);
  let prefix = '', base = name;
  if (Buffer.byteLength(name) > 100) {
    const cut = name.lastIndexOf('/', 155);
    if (cut < 0 || Buffer.byteLength(name.slice(cut + 1)) > 100) throw new Error(`${name}: too long for ustar`);
    prefix = name.slice(0, cut); base = name.slice(cut + 1);
  }
  const oct = (v: number, len: number, at: number): void => { h.write(v.toString(8).padStart(len - 1, '0') + '\0', at, 'latin1'); };
  h.write(base, 0, 'latin1');
  oct(data ? 0o644 : 0o755, 8, 100); oct(0, 8, 108); oct(0, 8, 116);
  oct(data ? data.length : 0, 12, 124); oct(MTIME, 12, 136);
  h.write('        ', 148, 'latin1');
  h.write(data ? '0' : '5', 156, 'latin1');
  h.write('ustar\0' + '00', 257, 'latin1');
  h.write('root', 265, 'latin1'); h.write('root', 297, 'latin1');
  h.write(prefix, 345, 'latin1');
  let sum = 0; for (const b of h) sum += b;
  h.write(sum.toString(8).padStart(6, '0') + '\0 ', 148, 'latin1');
  if (!data) return h;
  const body = Buffer.alloc(Math.ceil(data.length / 512) * 512); body.set(data);
  return Buffer.concat([h, body]);
}

/** A deterministic ustar of these files (and the directories they need), names sorted. */
export function makeTar(files: Map<string, Uint8Array>): Uint8Array {
  const dirs = new Set<string>();
  for (const name of files.keys()) for (let i = name.indexOf('/'); i > 0; i = name.indexOf('/', i + 1)) dirs.add(name.slice(0, i));
  const names = [...[...dirs].map((d) => d + '/'), ...files.keys()].sort();
  const parts = names.map((n) => (n.endsWith('/') ? tarEntry(n, null) : tarEntry(n, files.get(n)!)));
  const body = Buffer.concat([...parts, Buffer.alloc(1024)]);
  return Buffer.concat([body, Buffer.alloc((10240 - (body.length % 10240)) % 10240)]);
}

interface Component { name: string; file: string; size: number; sha256: string; origin: string; licence: string }

export async function buildAddon(cache: string, out: string): Promise<{ file: string; sha256: string; size: number; missing: string[]; components: number }> {
  const dl = join(cache, 'dl');
  const modDir = join(cache, 'System/Modules');
  if (!existsSync(join(modDir, 'Index'))) throw new Error(`${modDir}/Index: run tools/fetch.ts first`);
  const files = new Map<string, Uint8Array>();
  const comps: Component[] = [];
  const add = (path: string, data: Uint8Array, c: Omit<Component, 'file' | 'size' | 'sha256'> | null): void => {
    files.set(path, data);
    if (c) comps.push({ ...c, file: path, size: data.length, sha256: sha256(data) });
  };
  const notices = new Map<string, string[]>();
  for (const n of NOTICES) for (const m of n.modules) notices.set(m, [...(notices.get(m) ?? []), n.file]);
  const licenceOf = (title: string): string => {
    const ns = (notices.get(title) ?? []).map((f) => NOTICES.find((n) => n.file === f)!);
    if (!ns.length) return 'Apache-2.0';
    return `${[...new Set(ns.flatMap((n) => n.licence.split(' AND ')))].join(' AND ')} (Licences/${ns.map((n) => n.file).join(', Licences/')})`;
  };
  // The modules the program can load: those its Index names (fetch.ts leaves out what the kernel does itself).
  const index = readFileSync(join(modDir, 'Index'));
  add('System/Modules/Index', index, null);
  for (const line of index.toString('latin1').split('\n')) {
    if (!line || line.startsWith('#')) continue;
    const [title, file] = line.split('\t') as [string, string];
    const printing = Object.values(PRINT_MODULES).some((l) => l[0] === title);
    const ours = title === 'SharedUnixLibrary' ? { origin: ORIGIN_SULIB, licence: 'BSD-3-Clause (Licences/SharedUnixLibrary)' } : printing ? { origin: ORIGIN_HD4, licence: 'Apache-2.0' } : { origin: ORIGIN_ROM, licence: licenceOf(title) };
    add(`System/Modules/${file}`, readFileSync(join(modDir, file)), { name: title, ...ours });
  }
  for (const f of PRINT_FILES) {
    const p = join(cache, 'System/Printers', f);
    if (!existsSync(p)) throw new Error(`${p}: run tools/fetch.ts first`);
    add(`System/Printers/${f}`, readFileSync(p), { name: `PDriverPS's ${f}`, origin: ORIGIN_HD4, licence: 'Apache-2.0' });
  }
  if (existsSync(join(modDir, 'SystemFont'))) add('System/Modules/SystemFont', readFileSync(join(modDir, 'SystemFont')), { name: 'System font (the Kernel\'s)', origin: ORIGIN_ROM, licence: 'Apache-2.0' });
  const old = join(cache, 'Tools/26bit');
  // (Files only: the Wimp's test application, a directory beside them, is for the tests and not carried.)
  if (existsSync(old)) for (const f of readdirSync(old, { withFileTypes: true }).filter((e) => e.isFile()).map((e) => e.name).sort())
    add(`Tools/26bit/${f}`, readFileSync(join(old, f)), { name: `26-bit test program ${f}`, origin: ORIGIN_SRC, licence: f.startsWith('makegen') ? 'Apache-2.0' : licenceOf('SpriteExtend') });
  // The licences.
  add('Licences/Apache-2.0', await apacheText(dl), null);
  // SharedUnixLibrary's licence: its package's Copyright file, whole.
  const sulibZip = join(dl, SULIB_ZIP);
  if (!existsSync(sulibZip) || sha256(readFileSync(sulibZip)) !== SULIB_ZIP_SHA256) throw new Error(`${sulibZip}: run tools/fetch.ts first`);
  add('Licences/SharedUnixLibrary', unzipEntry(readFileSync(sulibZip), SULIB_COPYRIGHT), null);
  const missing: string[] = [];
  for (const n of NOTICES) {
    const t = sourceText(dl, n.src);
    if (t) add(`Licences/${n.file}`, t, null); else missing.push(n.src);
  }
  const lic = [
    'The RISC OS add-on for OSSys',
    '',
    'These files are RISC OS 5\'s, unchanged, from RISC OS Open (https://www.riscosopen.org): the modules of the IOMD',
    'ROM image 5.30 (with the ROM fonts and the ROM applications\' resources inside them) and, under Tools/26bit, 26-bit',
    'test programs from the IOMD source tree 5.31, and, from the stable hard disc image 5.30\'s !Printers, the printer',
    'drivers PDriver and PDriverPS (System/Modules) with PDriverPS\'s prologues and paper sizes (System/Printers).',
    'RISC OS Open publishes them under the Apache License, Version 2.0',
    '(Licences/Apache-2.0; https://www.riscosopen.org/content/documents/licences). Some components carry further notices',
    'that their licences ask to keep; each is in Licences/ under the component\'s name:',
    ...NOTICES.filter((n) => !missing.includes(n.src)).map((n) => `  ${n.file}: ${n.licence}, for ${n.modules.join(', ')} (RISC OS Open's ${n.src})`),
    '',
    'One module is not RISC OS Open\'s: System/Modules/SharedULib,ffa, SharedUnixLibrary 1.16, the support module of',
    'UnixLib (the C library of programs ported to RISC OS with GCCSDK), unchanged from the GCCSDK developers\' package',
    `SharedUnixLibrary 1.16-1 (${SULIB_ZIP_URL}). Its licence is UnixLib's revised BSD licence; Licences/SharedUnixLibrary`,
    'is the package\'s Copyright file, whole, with the notices of the parts of UnixLib that came from others.',
    '',
    'Manifest.json lists every file with its size, SHA-256, origin and licence. The sources are offered by RISC OS',
    'Open at https://www.riscosopen.org/content/downloads/risc-os-tarballs. Index (the list of modules) was made from',
    'the ROM by OSSys\'s fetch tool.',
    '',
  ].join('\n');
  add('LICENCE', Buffer.from(lic, 'latin1'), null);
  const manifest = { name: 'RISC OS add-on for OSSys', version: ADDON_VERSION, components: comps };
  add('Manifest.json', Buffer.from(JSON.stringify(manifest, null, 1) + '\n'), null);
  const tar = makeTar(files);
  mkdirSync(out, { recursive: true });
  const file = join(out, ADDON_FILE);
  writeFileSync(file, tar);
  const hash = sha256(tar);
  writeFileSync(join(out, `${ADDON_FILE}.sha256`), `${hash}  ${ADDON_FILE}\n`);
  return { file, sha256: hash, size: tar.length, missing, components: comps.length };
}

async function main(): Promise<void> {
  const args = Object.fromEntries(process.argv.slice(2).map((a) => a.replace(/^--/, '').split('=') as [string, string]));
  const pkg = resolve(dirname(new URL(import.meta.url).pathname), '..');
  const root = resolve(process.env.OSSYS_ROOT ?? '.');
  const r = await buildAddon(resolve(root, args.cache ?? '.cache/riscos'), resolve(root, args.out ?? '.cache/riscos/addon'));
  console.log(`${r.file}: ${r.size} bytes, ${r.components} components, sha256 ${r.sha256}`);
  for (const m of r.missing) console.log(`notice missing (it belongs in ports/riscos/notices): ${m}`);
  if (!('no-lock' in args)) {
    writeFileSync(join(pkg, 'addon.lock'), JSON.stringify({ file: ADDON_FILE, version: ADDON_VERSION, size: r.size, sha256: r.sha256 }, null, 2) + '\n');
    console.log(`wrote ${join(pkg, 'addon.lock')}`);
  }
}

if (process.argv[1] && resolve(process.argv[1]) === resolve(new URL(import.meta.url).pathname)) {
  main().catch((e: unknown) => {
    console.error(e instanceof Error ? e.message : e);
    process.exit(1);
  });
}
