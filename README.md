# ossys-riscos

The RISC OS personality: a component of OSSys. It runs RISC OS programs on
OSSys: BBC BASIC (`,ffb`), Obey (`,feb`), Absolute (`,ff8`) and Utility
(`,ffc`) files, and applications whose run file is `!Run,feb`. Each task is an
OSSys process and its windows are OSSys windows. The program, `riscos`, holds
an ARM interpreter (with the 26-bit shim and the FPA's instructions), a RISC
OS kernel of its own, the Wimp in OSSys's terms, and the screen; RISC OS 5's
own modules (BASIC, the SharedCLibrary, the FontManager, the Toolbox, the ROM
applications...) run on it.

Licence: BSD-3-Clause, OSSys's own work, as the base is. NOTICE says what in it
follows RISC OS Open's sources, and the terms of RISC OS 5's modules, which are
not kept here.

Optional: an image built without it simply has no RISC OS personality. It
builds on the base.

## How it plugs in

A personality is two files in the image: its program, and its manifest in
/usr/lib/personalities/<name>.json. The base knows no personality by name. Its
Personalities module reads every manifest there when first asked: the files a
manifest recognises (`recognise`: a name's suffix or extension, or magic
bytes) are started with its `launch` words, as a `#!` line's are, by the
kernel, by execve and posix_spawn, and by the Filer; Configure ▸ System lists
it, so that it can be turned off; and its program, marked with a WebAssembly
custom section `ossys.confine` naming it, is held to the `reach` the manifest
gives (the interfaces, files, programs, network, clipboard and printing it may
use). Its optional `desktop` object is read by the desktop's own programs,
which name no personality either: `typed` (`,xxx`, a name carrying a RISC OS
file type in three hexadecimal digits: the Filer shows the name without it,
and the type by its sprite) with `types` (the types that are an extension of
OSSys's: `fff` text, `b60` PNG, `c85` JPEG, `695` GIF, `faf` HTML, `adf` PDF,
`a91` zip); `app` (`!Run,feb`, the run file that marks a RISC OS
application) with `boot` (`riscos --boot`, which the Filer starts with such an
application's directory and a file, to read its `!Boot,feb` and convert its
sprites, writing plain `filer` lines); `sprites` (`riscos_`, the prefix of
RISC OS's sprites, kept apart from OSSys's); and `label` (`RISC OS`: Tasks
shows a `riscos` process by its task's name and "(RISC OS)"). This
component's manifest is `ports/riscos/personality.json`.

## How it is built

`pnpm ports`, in the base, runs its one recipe, `ports/riscos/build.sh`
(`component.json`'s `ports`), after the base's own. It sources the base's
`toolchains/ports/lib.sh` (through `OSSYS_ROOT`), compiles `ports/riscos/src`
with the base's C bindings (`packages/c`) using `ossys-cc -ossys-sjlj`, marks
the program as the confined personality `riscos`, and installs it into the
base's ports tree (`.cache/ports/out`) as /usr/bin/riscos, with its manifest
as /usr/lib/personalities/riscos.json. `pnpm image` packs them with everything
else there. The program is built in `.cache/riscos/bin/riscos`;
`ports/riscos/build.sh --native` also builds one for the build machine, in
`.cache/riscos/native/riscos`, for quick runs.

## RISC OS 5's modules: the add-on

RISC OS 5's modules and fonts are not in this repository and not in a release
image. They are RISC OS Open's, published under the Apache License, Version
2.0 (a few components with BSD or IJG notices of their own beside it:
https://www.riscosopen.org/content/documents/licences). From the base
checkout:

    node components/ossys-riscos/ports/riscos/tools/fetch.ts   # the IOMD ROM image, checked by its SHA-256, split into its modules, in .cache/riscos/System
    node components/ossys-riscos/ports/riscos/tools/addon.ts   # packs them, with the licence texts, as the add-on archive; writes its hash into ports/riscos/addon.lock

The add-on (`riscos-addon-<version>.tar`, an uncompressed ustar made the same
way each time) carries the modules unchanged, a manifest of every component
with its origin and licence, the full Apache License 2.0 and each notice the
components' licences ask to keep. `riscos` fetches it at its first start,
checks it against the hash compiled in from `addon.lock`, and unpacks it into
the user's /home. Where it is fetched from is a build-time setting:

- `OSSYS_RISCOS_ADDON_URL`: the add-on's address on the site that serves
  OSSys, in the environment or the base's `.env`. Unset by default: `riscos`
  then says so, and only its own *commands work. `RISCOS_ADDON_URL` in a
  program's environment names another address (the hash stays the compiled
  one).
- `OSSYS_RISCOS_MODULES=1` (development only): the recipe also puts the
  fetched modules into the image, as /usr/lib/riscos/Modules with their
  LICENCE, so that no add-on is needed. Without it, any an earlier run put
  there are taken out again.

## Tests

Its own tests are in `tests/`: Vitest files (`*.test.ts`, the whole stack in
Node, and the interpreter and the modules built natively with gcc) and a
Playwright spec (`*.spec.ts`, the desktop in a browser). They import the
base's helpers only from `@ossys/test-kit` (the base's packages/test-kit), so
they are run from a base checkout, against the image as built there:

    pnpm components check ossys-riscos            # its Vitest files, and its specs in Chromium
    pnpm components check ossys-riscos --record   # the same; once they pass, `tested-with` in component.json

What needs the fetched modules or the built program is skipped without them;
the spec needs `riscos` in the image, and most of it an image built with
`OSSYS_RISCOS_MODULES=1`.

The base's `pnpm check` runs them when this component's files have changed,
and `pnpm check:full` always, in both browsers. The base's own tests do not
assume this component. `component.json`'s `tests` lists them all.

Here: `tests/riscos.test.ts` (its manifest, the ARM interpreter's instruction
tests, the 26-bit shim, RISC OS 5's C modules and ROM applications natively,
BASIC, C programs and the screen on the whole stack), `tests/addon.test.ts`
(the add-on built, fetched, checked and refused), `tests/riscos.spec.ts` (BBC
BASIC at the console, RISC OS files and applications in the Filer, the ROM's
!Edit, !Help and !Paint on the desktop). `ports/riscos/tools/bench.ts` times
two builds of `riscos` against each other on BASIC workloads.

## Where it lives

Its repository is named in the base's `components.json`
(https://github.com/ossyscloud/ossys-riscos), which pins the commit the base is
built with. In a checkout of the base it sits at `components/ossys-riscos`, or
`pnpm components fetch` puts it in `.cache/components/ossys-riscos`.
