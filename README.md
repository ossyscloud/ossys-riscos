# ossys-riscos

The RISC OS personality: a component of OSSys. It runs RISC OS programs on
OSSys: BBC BASIC (`,ffb`), Obey (`,feb`), Absolute (`,ff8`) and Utility
(`,ffc`) files, and applications whose run file is `!Run,feb`. Each task is an
OSSys process and its windows are OSSys windows. The program, `riscos`, holds
an ARM interpreter (with the 26-bit shim and the FPA's instructions), a RISC
OS kernel of its own, the Wimp in OSSys's terms, and the screen; RISC OS 5's
own modules (BASIC, the SharedCLibrary, the FontManager, the Toolbox, the ROM
applications...) run on it.

Hot ARM code is translated to WebAssembly while it runs (`src/jit.c`, the
base's ADR 0097): the ROM modules', applications' own, and the module and
dynamic areas'. BASIC and the FontManager run about three times as fast, C
programs such as MD5 and cjpeg three to four times. A store into a 4 KiB granule
holding translated code, or the kernel's write there, drops the blocks it
changes, so code that is loaded, decompressed or assembled at run time stays
correct. 26-bit code (the shim's programs and modules) is translated too, since
0.14, its blocks kept apart from 32-bit ones by the mode they run in: a loop of
26-bit code runs about four times as fast. Configure ▸ RISC OS has a tick for
it; `RISCOS_JIT=0` in a program's environment turns the translator off,
`RISCOS_JIT26=0` leaves 26-bit code to the interpreter,
`RISCOS_JIT_RANGE=rom` keeps it to the ROM modules' range (as in 0.12),
`RISCOS_JIT_HOT=n` sets how many entries make a block hot, and
`RISCOS_STATS=1` reports what it did. `RISCOS_JIT_CHECK=1` makes the recipe
also build a checking `riscos` that runs every translated block both ways and
compares them.

`OS_BGet` reads through a 64 KiB read-ahead kept in each open file's handle
(`src/files.c`), used only while nothing has changed any file since it was read.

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
RISC OS's sprites, kept apart from OSSys's); `label` (`RISC OS`: Tasks
shows a `riscos` process by its task's name and "(RISC OS)"); and `configure`
(Configure ▸ RISC OS, the section in `ports/riscos/configure`, which the
recipe installs in `/usr/lib/personalities/riscos`: Configure lists it only
while the personality is there, the user's and on). This component's manifest
is `ports/riscos/personality.json`.

## What it may reach of /home/!Boot (24 Dec 2026)

FileSwitch holds `/home/!Boot` read-only for every confined personality, by any
spelling, and hides its `snapshots` and `Recovery` (ADR 0108). The manifest
(0.15.3) names RISC OS's own two directories there read-write:
`Choices/emulators/RISCOS` (Choices$Write) and `Resources/emulators/RISCOS`
(the add-on). The Filer applies from `riscos --boot` only `filer sprites`
(with the prefix `riscos_`) and `filer type ... /usr/bin/riscos ...` lines,
runs nothing it prints, and a RISC OS program's windows carry "RISC OS" in
their title bars. A claim of file types from it takes plain types only.

The rest of `/home` is RISC OS's to read and write (the manifest names `/home`
read-write, and the owner kept it so on 24 Dec 2026): the confinement runs
RISC OS programs apart from the rest of the system (their own processes and
terminals, nothing of OSSys's tree but what the manifest names), not away from
the user's files.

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

- `OSSYS_RISCOS_ADDON_URL`: the add-on's address on a site that serves it
  (one without `/usr/systems/riscos`), in the environment or the base's
  `.env`. Unset by default, as for OSSys's own site: `riscos` then fetches
  nothing. `RISCOS_ADDON_URL` in a
  program's environment names another address (the hash stays the compiled
  one).
- `OSSYS_RISCOS_MODULES=1`: the recipe also puts the add-on's contents into
  the image, in `/usr/systems/riscos/system` (laid out as the add-on unpacks:
  `System/Modules`, `Tools/26bit`, `LICENCE`, `Licences/`, `Manifest.json`),
  with OSSys's half beside it, `/usr/systems/riscos/riscos` (below): a directory of the group `riscos` (`image-groups` in `component.json`): only
  that group's members see it, and a gate gives its files only to them.
  `riscos` uses it in place, read-only, and fetches nothing. The files are
  staged in the base's `.cache/ports/systems/riscos`, outside what goes into
  the image whole; without the variable they are taken out again. An image
  with them may be released only with them inside that directory and the
  access map given to the gate.

The add-on also carries RISC OS 5's printer driver: PDriver and PDriverPS (the
PostScript driver) from RISC OS Open's HardDisc4 image (Apache-2.0, as the
ROM), with the few files of its `!Printers` that PDriverPS reads (its prologues,
epilogue and two paper sizes, in `System/Printers`).

The add-on also carries SharedUnixLibrary (`System/Modules/SharedULib,ffa`),
the support module every UnixLib program asks for: GCCSDK's, under UnixLib's
revised BSD licence, fetched by `fetch.ts` from riscos.info's package index
(pinned by its SHA-256) with the package's Copyright file, which the add-on
keeps as `Licences/SharedUnixLibrary`.

`riscos` looks for the modules in `-modules`, `RISCOS_MODULES`,
`/usr/systems/riscos/system/System/Modules`, then an add-on already unpacked in
`/home/!Boot/Resources/emulators/RISCOS`; with none, it fetches the add-on
only if built with an address, and otherwise says that RISC OS's system files
are not available to this user (membership of the group `riscos` gives them).

## OSSys's half of /usr/systems/riscos

`/usr/systems/riscos/riscos` holds a `!Boot`, which the Filer runs at the desktop's
start for the group's members (the manifest's `desktop.start`; before the user's
own `!Boot`, so the user can override it), and applications and utilities beside
it. The `!Boot` is a plain list of `filer` lines, made by the recipe, so
starting the desktop never starts the emulator: `filer sprites` for RISC OS 5's
file-type sprites (34 types at 34 by 34, each with a companion at 68 by 68 that
the desktop chooses by the size drawn, converted to PNG at build time
from the Wimp's Sprites and Sprites11 files, RISC OS Open's, Apache-2.0: see NOTICE; fetched
with the stable hard disc image into `.cache/riscos/dl`) and `filer type` for the
types RISC OS 5's own !Draw and !Paint open. To add an application, put its
`!Name` directory in `ports/riscos/riscos/`: the recipe copies it there, reads its
`!Boot,feb` with `riscos --boot <app> <file> --into <dir>` and appends the
lines for its sprites and the types it opens.

`/apps/Utilities/!RISCOS` (this component's `apps/Utilities/!RISCOS`) opens that
directory in the Filer, as `!Apps` opens `/apps`: its `!Run` is the Filer run for
`/usr/systems/riscos/riscos`, and its `!Boot` loads its own sprite, a disc drive's front
drawn for it as an SVG. It is the group `riscos`'s too: a second entry of `image-groups`,
staged by the recipe beside `/usr/systems/riscos` and only with it, in
`.cache/ports/systems/riscos-apps`, so nobody else sees it in `/apps/Utilities` and the gate
gives its files only to the members; without `OSSYS_RISCOS_MODULES=1` it is not in the
image at all. (`component.json`'s `apps` names it; the image builder takes an application
that is also a group's directory from where its recipe staged it.)

A directory of RISC OS applications of the builder's own can be added the same
way: `OSSYS_RISCOS_APPS=<dir>` (in the environment or the base's `.env`; it
takes effect with `OSSYS_RISCOS_MODULES=1`), a directory laid out as
`/usr/systems/riscos/riscos` should be (directories of applications, at any
depth). The recipe copies it there beside the `!Boot`, which it never replaces:
a `!Boot` at the top of the directory is refused. Each application in it (a
`!Name` directory with a `!Run,feb`, not looked inside) is read as above, under
a time limit, its lines naming its path in the image and its sprites kept in
`!Boot/Added`, which the image fetches as one bundle (`component.json`'s
`bundles`). Its lines go in a `.filer-boot` in its directory, under
`# <its name>`, which the Filer reads once when a viewer first shows that
directory, so no `riscos --boot` is started in the browser for it; only the
types it opens go in the `!Boot`, so the desktop's start loads none of its
sprites. `component.json`'s `viewed` lets the directories holding them be
pieces of the image of their own, so the start does not read their lists
either; one that cannot be read is left without its sprites and types, with
a line saying so, and the build goes on. Unset (or set empty in the
environment), nothing is added.

A `Resources` directory at the top of that tree holds resource applications,
as RISC OS's `!Boot.Resources` does (`!System`, `!Fonts`, `!SharedLibs` and
the like), and `Resources/PreDesk` files a boot's PreDesk stage would load.
They are booted at the personality's start, without being run there: when the
image is built, each resource's `!Boot` is run once by the build machine's
`riscos` (`!System` first), on a copy that is thrown away, then `PreDesk`'s
files (a module loaded, anything else run), each step with the variables the
one before left (`riscos -vars <file>`, and `-loaded <file>` for the modules
loaded from outside the system's). What changed goes in `!Boot/Variables`,
with the image's paths, the modules in `!Boot/Modules`, and
`BootResources$Path` names the directory; the personality reads both at every
start, a module so listed being loaded when first used, as the system's own
are. `System$Path` keeps the system's modules first, so a module both have is
the system's; the personality's own scrap and choices directories are never
taken from the resources, so nothing writes into the image.

The applications' own `!Boot` files are run the same way, each once, in the
order of their paths, each after the last (from where the resources left the
variables), as RISC OS's Filer runs one when it first sees the application:
what they set is kept with the image's paths, so a later program has it as on
a RISC OS machine whose directories have all been opened. A variable new to
them goes in `!Boot/AppVariables`, which the personality reads at the first
variable not found and takes from when a variable is first asked for (by its
name, a wildcard or `*Show`; one the program sets or unsets first is the
program's), so the list every lookup walks does not grow; a filter of the
names it holds, in `!Boot/Variables`, keeps a variable it cannot hold from
reading it at all (`riscos --lazy-filter`). One they changed
that was set before (`Run$Path`, a resource's) goes in `!Boot/Variables`.
Where two applications set a variable differently the last by path wins and
the build lists them. What these `!Boot` files write is thrown away.

The system's tree, `/usr/systems/riscos`, is read-only in the image. What a
program creates, writes or renames in it is kept instead in a shadow in the
user's own storage, `/home/!Boot/Choices/emulators/RISCOS/Changes/<the path
below the tree>`, and reads, listings and file information of those names see
the shadow first (`src/shadow.c`, under the personality's file calls): a file
is copied up whole when first opened for writing, unless it is being emptied.
Deleting or renaming one of the image's own files is refused, as before; one
of the shadow's may be deleted, and the image's file, if there was one, shows
again. What is shadowed is a set in memory, read from the shadow at the first
call that names a path in the tree; a path outside the tree never consults
it. A program started later reads the set afresh; one running at the same
time sees another's changes within a second (each change touches the shadow
directory's time, looked at once a second at most while the tree is in use).
With `/home` in memory the changes last the session. `RISCOS_SHADOW_TREE`
names another tree (the build, the tests) and `RISCOS_APPVARS` another file of
variables.

Each RISC OS task is a process of its own, while RISC OS keeps its modules and
variables once for the machine. The tasks of one session share them through a
record beside their channel, `<tasks dir>/shared` (`src/shared.c`): each
appends a variable it sets to a new value or unsets, and a module it loads
from a file outside the system's or kills, and each takes the others' entries
at its start, after a Wimp_StartTask and at a Wimp_Poll (at most every 100
ms), a module so learned being loaded when first used. A module's workspace is
not shared: each process that uses the module has a copy, started there. When
a module's code asks to start the very command its process was started with
(RISC OS's idiom for a module's own task, `Desktop_X`), that process runs it
again and becomes the task. The build's runs (`-vars`, `-loaded`) and a
`riscos` with `RISCOS_TASKS_DIR` empty share nothing.

A task's memory is its own: the ROM modules it uses (about 1 to 1.7 MiB of
code, each at its ROM address), the RMA's claims, its application space, its
screen and its dynamic areas. Each is given memory as it is used, in the
interpreter's pages of 1 MiB, not whole when it is made: a dynamic area as it
grows (OS_ChangeDynamicArea), its address space held to its maximum, so the
FontManager's cache, which asks for 32 MiB, costs what it holds (tens of KiB);
the RMA as its heap grows; the screen for its area (the mode's banks, or what
OS_ChangeDynamicArea gave it); application space, the 26-bit modules' heap and
the privileged modes' stacks where they are first touched. What a program sees
is as before: the slot, the RMA and the screen have the sizes RISC OS gives
them, valid throughout, reading as zero until written; a page touched past the
slot, the RMA's heap or the screen's area is given too, as those regions were
mapped whole before, and counted. A task so takes some 18 to 27 MiB of
WebAssembly memory, where it took 63 to 69 MiB. Configure ▸ RISC OS's "Give
programs all their memory at start" (the option
`personalities.riscos.map-all`, read when a task starts), or
`RISCOS_MAP_ALL=1` for one run (`0` the other way), maps every region and every
dynamic area's maximum at the start, as before, for a program that misbehaves
otherwise. `RISCOS_STATS=1` prints, when the program ends, its speed and its
memory: each region mapped and written, each dynamic area, the pages given past
what RISC OS says is there, each module loaded with its place and length, and
the WebAssembly memory (`RISCOS_TRACE` names each such page as it is given, with
the instruction that touched it).

The desktop font is the system font, as RISC OS reports it (Wimp_ReadSysInfo 8
gives 0). A program that paints or measures on the current font (handle 0)
without ever setting one is given RISC OS 5's desktop font, Homerton.Medium at
12 point, made current in its Font Manager, as on RISC OS 5, where the current
font a task has not set is the Wimp's. Configure ▸ RISC OS's "Desktop font"
(`personalities.riscos.desktop-font`, read when a task starts; or
`RISCOS_DESKTOP_FONT=1` for one run, `0` the other way) makes Homerton.Medium
the desktop font that Wimp_ReadSysInfo 8 and CMOS's WimpFont report, and the
font the Wimp draws its own text in: icons' text (placed, aligned and cut as
before, by its width in the font), a writable icon's caret and the place a
click puts it, and Wimp_TextOp's widths and painting, all through the Font
Manager. An icon with a font handle of its own (flag bit 6) keeps the system
font. With the system font as the desktop font, all of it is as before.

**Printing.** A program prints as on RISC OS: the first PDriver call loads
PDriver and PDriverPS, and the PostScript driver is chosen and set up as
!Printers would (300 dpi, colour, A4, PostScript level 2, the standard
PostScript fonts as the printer's own: Homerton prints in Helvetica, Trinity in
Times, Corpus in Courier), with nothing for the user to run. `printer:` is a
file in /tmp; closed, it is handed to OSSys's `lpr` (titled by the job's
`%%Title`), which gives it to the browser's print dialog. lpr makes PostScript
PDF with Ghostscript, which is in the optional component ossys-agpl: without
it the program's close of `printer:` fails with "Can't print: PostScript needs
Ghostscript (gs)...". `RISCOS_PRINT_TO=<dir>` keeps each job, as PostScript, in a
directory instead (the tests' way); `RISCOS_PRINTER=0` leaves PDriver without a
driver, as RISC OS is before !Printers runs. While a driver is on, the VDU's
output (WrchV) and sprite plotting (SpriteV) go through their vectors, which
the driver claims; otherwise they do not, and cost nothing more.

**The pointer.** A task's own pointer shapes (OS_SpriteOp and Wimp_SpriteOp 36,
Wimp_SetPointerShape, OS_Word 21,0; the shape chosen by OS_Byte 106) are the
pointer over its windows, in the pointer's colours, with their hot spots; the
Wimp's `ptr_default` is the desktop's own pointer. Off its windows, and when
the task ends, the pointer is the desktop's again.

**Text files to RISC OS's editors.** While the ROM's !Edit, StrongED or Zap
runs (a table of their task names in `wimp_ossys.c`, `TEXT_EDITORS`), it
claims text files on the desktop: a text file double-clicked, or opened by
another program, is given to it as Message_DataOpen of type &FFF, and it opens
the file in a window of its own. When none is running, OSSys's Edit opens the
file, as before. Such an editor runs from a shell too (`riscos Run
'Unix:<its !Name directory, in RISC OS's form>'`): an application
run by name so is the desktop's, as one the Filer starts, so the
SharedCLibrary grows its programs' slots by Wimp_SlotSize (Zap's configuration
program, given 256K by its `!Run`, needs some 390K).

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
`OSSYS_RISCOS_MODULES=1` (the dev server's user is in every group the image
declares, so it sees `/usr/systems/riscos`).

The base's `pnpm check` runs them when this component's files have changed,
and `pnpm check:full` always, in both browsers. The base's own tests do not
assume this component. `component.json`'s `tests` lists them all.

Here: `tests/riscos.test.ts` (its manifest, the ARM interpreter's instruction
tests, the 26-bit shim, RISC OS 5's C modules and ROM applications natively,
what a session's tasks share, BASIC, C programs and the screen on the whole stack), `tests/addon.test.ts`
(the add-on built, fetched, checked and refused), `tests/riscos.spec.ts` (BBC
BASIC at the console, RISC OS files and applications in the Filer, the ROM's
!Edit, !Help and !Paint on the desktop, `!RISCOS` in Utilities, printing to the
page, text files given to the ROM's !Edit). `tests/riscos.test.ts` also reads the image as
built as a member of `riscos` and as anyone else (`!RISCOS` there and readable, or absent), with the gate's access map. `ports/riscos/tools/bench.ts` times
two builds of `riscos` against each other on BASIC workloads.

## Where it lives

Its repository is named in the base's `components.json`
(https://github.com/ossyscloud/ossys-riscos), which pins the commit the base is
built with. In a checkout of the base it sits at `components/ossys-riscos`, or
`pnpm components fetch` puts it in `.cache/components/ossys-riscos`.
