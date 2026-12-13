// A/B timing of riscos builds on the whole stack in Node: each build is installed as its own program, and the
// workloads (BASIC programs) are run alternately with RISCOS_STATS=1, so a loaded machine affects both alike.
//
//   node components/ossys-riscos/ports/riscos/tools/bench.ts --a=<riscos build> --b=<riscos build> [--runs=3] \
//     components/ossys-riscos/ports/riscos/tools/bench/*.bas
//
// Run from a base checkout, whose whole stack in Node it uses (@ossys/test-kit).
//
// Prints, per workload and run, the instructions a second each build reported, then the ratio b/a of the medians.
// The modules come from .cache/riscos/System/Modules. Keep each workload under a minute.
//
// Copyright (c) 2026, the OSSys authors. BSD-3-Clause.

import { readdirSync } from 'node:fs';
import { basename, resolve } from 'node:path';
import { pathToFileURL } from 'node:url';
import { bootStack, root } from '@ossys/test-kit';

const args = process.argv.slice(2);
const opt = (k: string): string | undefined => args.find((a) => a.startsWith(`--${k}=`))?.slice(k.length + 3);
const a = opt('a'), b = opt('b'), runs = Number(opt('runs') ?? 3);
const progs = args.filter((x) => !x.startsWith('--'));
if (!a || !b || !progs.length) {
  console.error('usage: bench.ts --a=<build> --b=<build> [--runs=n] prog ...');
  process.exit(2);
}
const modules = new URL('.cache/riscos/System/Modules/', root);
const files: Record<string, URL> = { 'usr/bin/riscos-a': pathToFileURL(resolve(a)), 'usr/bin/riscos-b': pathToFileURL(resolve(b)) };
for (const name of readdirSync(modules)) files[`usr/systems/riscos/system/System/Modules/${name}`] = new URL(name, modules);
for (const p of progs) files[`home/${basename(p).replace(/(\.bas|,fff)$/, '')},fff`] = pathToFileURL(resolve(p));
const s = await bootStack(files);
await s.run('set RISCOS_SCREEN_NOWAIT 1', 30_000);
await s.run('set RISCOS_STATS 1', 30_000);

const median = (v: number[]): number => [...v].sort((x, y) => x - y)[Math.floor(v.length / 2)]!;
for (const p of progs) {
  const name = basename(p).replace(/(\.bas|,fff)$/, '');
  const got: Record<'a' | 'b', number[]> = { a: [], b: [] };
  for (let i = 0; i < runs; i++) {
    for (const which of ['a', 'b'] as const) {
      const out = await s.run(`/usr/bin/riscos-${which} -quit ${name}`, 120_000);
      const m = /([\d.]+) million a second/.exec(out);
      got[which].push(m ? Number(m[1]) : NaN);
    }
  }
  console.log(`${name}: a ${got.a.join(' ')}  b ${got.b.join(' ')}  ratio b/a ${(median(got.b) / median(got.a)).toFixed(3)}`);
}
process.exit(0);
