// The RISC OS personality (ports/riscos): the ARM interpreter's instruction tests, the 26-bit shim, RISC OS 5's
// C modules (DrawFile, the Toolbox) and the ROM's !Edit under the recording Wimp, built and run natively, and RISC OS 5's BASIC, C programs on the SharedCLibrary, and the screen (plotting, sprites, outline
// text) running as `riscos` on the whole stack in Node, the screen compared by the checksum of a *ScreenSave.
// What needs the fetched modules (node components/ossys-riscos/ports/riscos/tools/fetch.ts) or the built program
// (pnpm ports riscos) is skipped without them. Moved from the base's packages/riscos/test with the component.
import { spawn, spawnSync } from "node:child_process";
import { createHash } from "node:crypto";
import { cpSync, existsSync, mkdirSync, mkdtempSync, readdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { beforeAll, describe, expect, it } from "vitest";
import { bootStack, FsOpenFlags, imageAs, img, matches, out, parseManifest, refusal, root, type FsDescriptor, type Manifest, type Stack } from "@ossys/test-kit";

const cache = new URL(".cache/riscos/", root);
const program = new URL("bin/riscos", cache);
const modules = new URL("System/Modules/", cache);
const tools = new URL("Tools/", cache);
const haveTools = existsSync(new URL("djpeg,ff8", tools));
const haveGcc = spawnSync("gcc", ["--version"]).status === 0;
const old = new URL("26bit/", tools);
const have26 = existsSync(new URL("makegen,ff8", old));
const bash = new URL("bin/bash", out);
const haveBash = existsSync(bash);
const sha256 = (b: Uint8Array): string => createHash("sha256").update(b).digest("hex");

// Pictures drawn by BASIC and saved with *ScreenSave, with the checksums of the sprite files they make. Each was looked
// at when it was made: shapes and text in MODE 12; a sprite with a mask drawn into it, plotted plain and scaled by
// SpriteExtend; a line of Trinity painted by the FontManager.
const PICTURES = {
  plot: {
    sum: "e9ee7afb2a921bbd3ac3671d529f87fd4f91ce9da82e39f4c88fd2c7c461eef6",
    text: [
      "MODE 12",
      "GCOL 1:RECTANGLE FILL 100,100,400,300",
      "GCOL 2:CIRCLE FILL 800,600,150",
      "GCOL 3:LINE 0,0,1279,1023",
      "GCOL 4:ELLIPSE 300,700,200,100",
      "GCOL 5:MOVE 900,100:MOVE 1200,100:PLOT 85,1050,400",
      "GCOL 6:FOR I%=0 TO 360 STEP 10:LINE 640,512,640+300*COS(RAD(I%)),512+300*SIN(RAD(I%)):NEXT",
      'COLOUR 7:PRINT "PLOT"',
      "*ScreenSave plot",
    ],
  },
  sprite: {
    sum: "b3a828d1238cc2833fbb923c727a316c93530dbde837898c8a9573216877615f",
    text: [
      "MODE 28",
      "DIM area% 40000",
      "!area%=40000:area%!4=0:area%!8=16:area%!12=16",
      'SYS "OS_SpriteOp",256+15,area%,"ball",0,64,64,28',
      'SYS "OS_SpriteOp",256+29,area%,"ball"',
      'SYS "OS_SpriteOp",256+61,area%,"ball",0 TO r0%,r1%,r2%,r3%',
      "GCOL 0:CLG:GCOL 1:CIRCLE FILL 63,63,50",
      'SYS "OS_SpriteOp",256+60,area%,"ball",0',
      "GCOL 128+20:CLG:GCOL 3:CIRCLE FILL 63,63,60:GCOL 15:CIRCLE FILL 40,80,16",
      'SYS "OS_SpriteOp",r0%,r1%,r2%,r3%',
      "GCOL 128+4:CLG",
      'SYS "OS_SpriteOp",256+34,area%,"ball",100,100,8',
      "DIM f% 16:f%!0=3:f%!4=2:f%!8=1:f%!12=1",
      'SYS "OS_SpriteOp",256+52,area%,"ball",300,100,8,f%,0',
      "*ScreenSave sprite",
    ],
  },
  text: {
    sum: "2eb3f8eb6fa7abfa876641159e67359f9b19eba79b69f3bddbe1f4295e7f0e23",
    text: [
      "MODE 28",
      "GCOL 128+63 TINT 255:CLG",
      'SYS "Font_FindFont",,"Trinity.Medium",24*16,24*16,0,0 TO f%',
      'SYS "ColourTrans_SetFontColours",f%,&FFFFFF00,&00000000,14',
      'SYS "Font_Paint",f%,"The quick brown fox",&10,40,300',
      'SYS "Font_LoseFont",f%',
      "*ScreenSave text",
    ],
  },
};
// SpriteExtend's test program spr37 (26-bit) on its sprite file: the palette made as RISC OS 5's SpriteExtend makes it.
const SPR37_SUM = "ac2568579cebcc2bd80005f66c67ed2f2af055460fd2bb181324484372fd60d5";

// (Moved from the base's packages/modules/test/launch.test.ts, which now reads a manifest of its own.)
describe("its manifest", () => {
  it("is read as the Personalities module reads it, recognises RISC OS's files by their type, and names its switch", () => {
    const riscos = parseManifest(readFileSync(new URL("../ports/riscos/personality.json", import.meta.url), "utf8"), "riscos.json") as Manifest;
    expect([riscos.name, riscos.kind, !!riscos.fixed]).toEqual(["riscos", "confined", false]);
    const text = new TextEncoder().encode("PRINT 1\n");
    expect(["prog,ffb", "!Run,FEB", "x,ff8"].map((n) => riscos.recognise!.some((r) => matches(r, n, text)))).toEqual([true, true, true]);
    expect(["prog,fff", "prog", "ffb"].map((n) => riscos.recognise!.some((r) => matches(r, n, text)))).toEqual([false, false, false]);
    expect(refusal(riscos)).toBe("RISC OS programs are turned off (Configure ▸ System ▸ Personalities)");
  });
});

// The application /apps/Utilities/!RISCOS, the group riscos's as /usr/systems/riscos is (component.json's image-groups):
// the image as built, read as a member and as anyone else reads it, and the gate's access map beside it. Skipped in an
// image without it (built without OSSYS_RISCOS_MODULES=1).
const builtList = existsSync(new URL("manifest.json", img)) ? JSON.parse(readFileSync(new URL("manifest.json", img), "utf8")) as { pieces?: Record<string, { hash: string; group?: string }> } : {};
const appPiece = builtList.pieces?.["apps/Utilities/!RISCOS"];
describe.skipIf(!appPiece)("the application !RISCOS", () => {
  it("is in /apps/Utilities for the group's members alone, who read and run it, and the gate gives its files to them alone", async () => {
    const list = async (r: FsDescriptor, path: string) => {
      const d = await r.openAtAsync(path, FsOpenFlags.read | FsOpenFlags.directory, 0);
      return d.ok ? ((await d.value.readDirAsync()) as { value: { name: string }[] }).value.map((e) => e.name).sort() : d.error;
    };
    const read = async (r: FsDescriptor, path: string) => {
      const o = await r.openAtAsync(path, FsOpenFlags.read, 0);
      return o.ok ? ((await o.value.readAsync(1 << 16)) as { value: Uint8Array }).value : o.error;
    };
    const member = await imageAs(img, "riscos.5000"), other = await imageAs(img, "");
    const mine = await list(member, "apps/Utilities") as string[];
    expect(mine).toContain("!RISCOS");
    expect(await list(other, "apps/Utilities")).toEqual(mine.filter((n) => n !== "!RISCOS"));
    expect(await list(member, "apps/Utilities/!RISCOS")).toEqual(["!Boot", "!Run", "!Sprites"]);
    expect(new TextDecoder().decode(await read(member, "apps/Utilities/!RISCOS/!Run") as Uint8Array)).toMatch(/\nexec \/apps\/!Filer\/!RunImage \/usr\/systems\/riscos\/riscos\n$/);
    expect(await member.statAtAsync("apps/Utilities/!RISCOS/!Run")).toMatchObject({ ok: true, value: { mode: 0o755 } });
    for (const path of ["apps/Utilities/!RISCOS", "apps/Utilities/!RISCOS/!Run"]) expect(await other.statAtAsync(path)).toEqual({ ok: false, error: "noent" });
    expect(await read(other, "apps/Utilities/!RISCOS/!Boot")).toBe("noent");
    // The gate's map: its piece of the list and each of its files are the group's alone.
    const blobs = (JSON.parse(readFileSync(new URL("../img-access.json", img), "utf8")) as { blobs: Record<string, string[]> }).blobs;
    const files = ["!Boot", "!Run", "!Sprites/!riscos.svg"];
    const hashes = [appPiece!.hash, ...await Promise.all(files.map(async (f) => sha256(await read(member, `apps/Utilities/!RISCOS/${f}`) as Uint8Array)))];
    expect(hashes.map((h) => blobs[h])).toEqual(hashes.map(() => ["riscos"]));
  });
});

describe("the ARM interpreter", () => {
  it.skipIf(!haveGcc)("passes its instruction tests (32-bit, 26-bit, FPA)", () => {
    const dir = mkdtempSync(join(tmpdir(), "armtest-"));
    try {
      const src = new URL("../ports/riscos/src/", import.meta.url);
      const exe = join(dir, "armtest");
      const cc = spawnSync("gcc", ["-O1", "-Wall", "-o", exe, new URL("armtest.c", import.meta.url).pathname, new URL("arm.c", src).pathname, new URL("fpa.c", src).pathname, new URL("jit.c", src).pathname, "-lm"], { encoding: "utf8" });
      expect(cc.stderr).toBe("");
      const run = spawnSync(exe, [], { encoding: "utf8" });
      expect(run.stdout).toMatch(/^all \d+ passed\n$/);
    } finally {
      rmSync(dir, { recursive: true, force: true });
    }
  }, 60_000);
});

const haveModules = existsSync(new URL("Index", modules));

// riscos built for the machine the tests run on, once for the blocks that use it.
let nativeExe = "";
function native(): string {
  if (nativeExe) return nativeExe;
  const dir = mkdtempSync(join(tmpdir(), "riscos-"));
  const src = new URL("../ports/riscos/src/", import.meta.url).pathname;
  const files = readdirSync(src).filter((f) => f.endsWith(".c")).map((f) => join(src, f));
  const cc = spawnSync("gcc", ["-O1", "-o", join(dir, "riscos"), ...files, "-lm"], { encoding: "utf8" });
  if (cc.status !== 0) throw new Error(cc.stderr);
  return (nativeExe = join(dir, "riscos"));
}
const runNative = (cwd: string, args: string[], env: Record<string, string> = {}) =>
  spawnSync(native(), ["-modules", modules.pathname, "-root", cwd, ...args], { cwd, encoding: "utf8", env: { ...process.env, RISCOS_SCREEN_NOWAIT: "1", RISCOS_TASKS_DIR: "", ...env }, input: "" });

describe.skipIf(!haveGcc || !haveModules || !have26)("26-bit C programs through the shim (built natively)", () => {
  let dir = "";
  const run = runNative;

  beforeAll(() => {
    dir = mkdtempSync(join(tmpdir(), "riscos26-"));
    native();
  }, 120_000);

  it("runs makegen, which lists a project's sources into a Makefile and a via file", () => {
    const root = join(dir, "mg");
    for (const [d, names] of [["src/c", ["main", "util"]], ["src/s", ["asm"]]] as const) {
      mkdirSync(join(root, d), { recursive: true });
      for (const n of names) writeFileSync(join(root, d, n), "\n");
    }
    writeFileSync(join(root, "makegen,ff8"), readFileSync(new URL("makegen,ff8", old)));
    const r = run(root, ["makegen", "-l", "link", "-m", "Makefile", "-s", "src", "-p", "demo", "-f", "via"]);
    expect(r.stderr).toBe("");
    expect(r.status).toBe(0);
    expect(r.stdout).toContain("Project name is 'demo'");
    expect(r.stdout).toContain("Added member 'asm'");
    expect(readFileSync(join(root, "via,fff"), "utf8").split("\n").filter(Boolean).sort()).toEqual(["o.asm", "o.main", "o.util"]);
    expect(readFileSync(join(root, "Makefile,fff"), "utf8")).toMatch(/demo : makefile \$\{OBJS\}/);
  }, 60_000);

  it("runs SpriteExtend's spr37, whose palette call RISC OS 5's SpriteExtend serves as ARM code, as our own does", () => {
    const sums: string[] = [];
    for (const own of ["1", "0"]) {
      const root = join(dir, `spr${own}`);
      mkdirSync(root, { recursive: true });
      writeFileSync(join(root, "spr37,ff8"), readFileSync(new URL("spr37,ff8", old)));
      writeFileSync(join(root, "sprites,ff9"), readFileSync(new URL("Sprites3,ff9", old)));
      const r = run(root, ["spr37"], { RISCOS_SPRITEEXTEND: own });
      expect(r.stderr).toBe("");
      sums.push(sha256(readFileSync(join(root, "sprites2,ff9"))));
    }
    expect(sums).toEqual([SPR37_SUM, SPR37_SUM]);
  }, 60_000);

  // The Wimp's 26-bit test application, under the recording Wimp: its event handlers, called back by RISC_OSLib in
  // the library, run in the 26-bit mode, so a test made before a call is still there after it (Norcroft's APCS-R
  // code counts on MOVS pc, lr giving back the flags) and a select click on its bar icon opens its window. In the
  // 32-bit mode, the click was dropped: so were the ROL !Draw's and !Paint's of RISC OS 4.
  it("leaves a 26-bit program to RISC OS 5's C library, which refuses it, with RISCOS$26Bit set to Off", () => {
    const root = join(dir, "off");
    mkdirSync(root, { recursive: true });
    writeFileSync(join(root, "makegen,ff8"), readFileSync(new URL("makegen,ff8", old)));
    writeFileSync(join(root, "o,feb"), "Set RISCOS$26Bit Off\nmakegen\n");
    const r = run(root, ["Obey", "o"]);
    expect(r.stdout + r.stderr).toContain("Application is not 32-bit compatible");
  }, 60_000);

  it.skipIf(!existsSync(new URL("!WTest/!Run,feb", old)))("runs the Wimp's 26-bit test application: a click on its bar icon opens its window, and Quit ends it", () => {
    const root = join(dir, "wt");
    cpSync(new URL("!WTest", old).pathname, join(root, "!WTest"), { recursive: true });
    writeFileSync(join(root, "s"), "iconbar 4\nnull\niconbar 2\nmenu 1\n");
    const log = join(root, "log");
    const r = run(root, ["-run", join(root, "!WTest/!Run,feb")], { RISCOS_WIMP: "record", RISCOS_WIMP_LOG: log, RISCOS_WIMP_SCRIPT: join(root, "s") });
    expect(r.status).toBe(0);
    const after = readFileSync(log, "latin1").split("script: iconbar 4\n")[1] ?? "";
    expect(after).toMatch(/^Wimp_Poll -> Mouse_Click 200,50 buttons 4 window &FFFFFFFE icon 0\nWimp_GetWindowState &F00001\nWimp_OpenWindow &F00001 /);
    expect(after).toMatch(/0 "Info" warning\n {4}1 "Quit"\nscript: menu 1\nWimp_Poll -> Menu_Selection 1\nWimp_CloseDown\n/);
  }, 60_000);
});

// A 26-bit module, assembled here (no flags word, so not 32-bit): its initialisation, a *command, its SWIs and its
// finalisation run in the 26-bit SVC mode and return with MOVS/ORRS pc, lr. Test26_Add gives R0 + 1, the mode
// bits of its PC in R1 (3: SVC26) and C set; Test26_Fail returns error &1234 with V set.
const TEST26 =
  "AAAAADQAAABIAAAAAAAAAKwAAACzAAAA3gAAAMCgBQBcAAAAzQAAAAAAAAAAAAAAAAAAAAEAAO9Jbml0MjYAAAMAAO8O8LDhAQAA" +
  "70ZpbmFsMjYAAwAA7w7wsOEBAFvjAwAACgEAgOIPEKDhAxAB4gLynuMAAI/iAfKe4zQSAABGYWlsZWQgaW4gMjYgYml0cwAAAAEA" +
  "AO9Db21tYW5kMjYAAAADAADvDvCw4VRlc3QyNgBUZXN0MjYJMS4wMCAoMTIgRGVjIDIwMjYpAFRlc3QyNgBBZGQARmFpbAAAVGVz" +
  "dDI2AAAAoJQAAAAAAAAAAAAAAAAAAAAAAACg";
describe.skipIf(!haveGcc || !haveModules)("26-bit modules (built natively)", () => {
  it("loads, starts, runs the *commands and SWIs of, and kills a 26-bit module", () => {
    const dir = mkdtempSync(join(tmpdir(), "riscos-m26-"));
    try {
      writeFileSync(join(dir, "Test26,ffa"), Buffer.from(TEST26, "base64"));
      writeFileSync(join(dir, "t,feb"), "RMLoad Test26\nTest26\nBASIC -quit $.b\nRMKill Test26\n");
      writeFileSync(join(dir, "b,ffb"), 'SYS "Test26_Add",41 TO a%,m%;f%\nPRINT a%;" ";m%;" ";(f% AND 2)<>0\nSYS "XTest26_Fail" TO e%;f%\nPRINT (f% AND 1)<>0;" ";!e%\n');
      const r = runNative(dir, ["Obey", "t"]);
      expect(r.stderr).toBe("");
      expect(r.stdout.replace(/Program renumbered\n/, "")).toMatch(/^Init26\nCommand26\n +42 3 -1\n +-1 4660\nFinal26\n$/);
      // With RISCOS$26Bit Off, refused as RISC OS 5 refuses it, for an emulator the user has loaded.
      writeFileSync(join(dir, "off,feb"), "Set RISCOS$26Bit Off\nRMLoad Test26\n");
      const off = runNative(dir, ["Obey", "off"]);
      expect(off.stdout + off.stderr).toContain("Module 'Test26' is not 32-bit compatible");
    } finally {
      rmSync(dir, { recursive: true, force: true });
    }
  }, 60_000);

  // As RISC OS does: *RMLoad of a module loaded already replaces it (finalised, then the file's started); *RMEnsure reads
  // the version from column 16 of the help string, reached here by spaces with no tab; null: takes what is written and
  // reads as empty; a shadow mode (MODE 128+n) puts the VDU drivers in bank 2, so with bank 1 shown the driver's address
  // is a bank past the display's. A 26-bit module another task loaded is started in the 26-bit modules' heap.
  it("replaces a module loaded again, reads a version after spaces, and has null: and shadow modes", () => {
    const dir = mkdtempSync(join(tmpdir(), "riscos-rml-"));
    try {
      const mod = Buffer.from(TEST26, "base64"), help = mod.indexOf("Test26\t1.00 (12 Dec 2026)");
      Buffer.from("Test26          1.00\0\0\0\0\0").copy(mod, help);
      writeFileSync(join(dir, "Test26,ffa"), mod);
      writeFileSync(join(dir, "t,feb"), "RMLoad Test26\nRMLoad Test26\nRMEnsure Test26 1.00 Echo too old\nBASIC -quit $.b\nBASIC -quit $.s\n");
      writeFileSync(join(dir, "b,ffb"), 'F%=OPENOUT("null:Log"):BPUT#F%,65:e%=EXT#F%:CLOSE#F%:G%=OPENIN("null:"):PRINT e%;" ";EOF#G%:CLOSE#G%\n');
      writeFileSync(join(dir, "s,ffb"), 'MODE 140:PLOT 69,0,0:SYS "OS_Byte",113,1:DIM v% 12:v%!0=148:v%!4=149:v%!8=-1:SYS "OS_ReadVduVariables",v%,v%:PRINT v%!0-v%!4\n');
      const r = runNative(dir, ["Obey", "t"]);
      expect(r.stderr).toBe("");
      expect(r.stdout.replace(/Program renumbered\n/g, "")).toMatch(/^Init26\nFinal26\nInit26\n +0 -1\n[^]* 81920\n$/);
      // Known only from the session's record (another task loaded it), it is started here in the 26-bit modules' heap.
      const tasks = { RISCOS_TASKS_DIR: join(dir, "tasks") };
      writeFileSync(join(dir, "m,ffb"), 'SYS "OS_Module",18,"Test26" TO ,,,b%:PRINT b%<&4000000\n');
      expect(runNative(dir, ["RMLoad", "Test26"], tasks).stdout).toBe("Init26\n");
      expect(runNative(dir, ["BASIC", "-quit", "$.m"], tasks).stdout.replace(/Program renumbered\n/, "")).toBe("Init26\n        -1\n");
    } finally {
      rmSync(dir, { recursive: true, force: true });
    }
  }, 60_000);

  it("stands in for GameModes, lists modes, has VIDC20, the ticker and events, 26-bit handlers, and names outside $", () => {
    const dir = mkdtempSync(join(tmpdir(), "riscos-gm-"));
    try {
      writeFileSync(join(dir, "t,feb"), "RMEnsure GameModes 1.00 Echo absent\nRMKill GameModes\nBASIC -quit $.b\n");
      // OS_ScreenMode 2 one entry at a time, as a game looks for its mode, until R2 comes back 0; then counted.
      // VIDC20 where OS_Memory 9 says: its palette pointer, then an entry (green), read back as VDU 19 sets it.
      // A counter on TickerV and on EventV with the vertical sync enabled, for a fifth of a second; the pointer from
      // the graphics origin (OS_Word 21 6).
      writeFileSync(join(dir, "b,ffb"), [
        "DIM b% 256:f%=0:i%=0",
        'REPEAT:SYS "OS_ScreenMode",2,,i%,,,,b%,256 TO ,,r%:IF r% THEN IF b%!8=800 AND b%!12=600 AND b%!16=5 AND b%!4=1 THEN f%+=1',
        "i%+=1:UNTIL r%=0",
        'SYS "OS_ScreenMode",2,,0,,,,0,0 TO ,,c%,,,,,s%',
        'PRINT f%;" ";c%=i%-1;" ";s%=-28*c%',
        "DIM h% 64,n% 8:n%!0=0:n%!4=0:P%=h%",
        "[OPT 0:STMFD r13!,{r0}:LDR r0,[r12]:ADD r0,r0,#1:STR r0,[r12]:LDMFD r13!,{r0}:MOV pc,r14:]",
        'SYS "OS_Claim",&1C,h%,n%:SYS "OS_Claim",&10,h%,n%+4:SYS "OS_Byte",14,4:T%=TIME:REPEAT:UNTIL TIME>T%+20',
        'SYS "OS_Byte",13,4:SYS "OS_Release",&1C,h%,n%:SYS "OS_Release",&10,h%,n%+4',
        'VDU 29,100;50;:?b%=6:SYS "OS_Word",21,b%:PRINT n%!0>10;" ";n%!4>5;" ";b%!1',
        'MODE 28:SYS "OS_Memory",9,&300 TO ,a%:!a%=&10000005:!a%=&FF00:SYS "OS_ReadPalette",5,16 TO ,,p%:PRINT ~a%;" ";~p%',
      ].join("\n") + "\n");
      const r = runNative(dir, ["Obey", "t"]);
      expect(r.stderr).toBe("");
      expect(r.stdout.replace(/Program renumbered\n/g, "")).toMatch(/ +1 +-1 +-1\n +-1 +-1 +-3211364\n[^]*3400000 FF0010\n$/);
      // A 26-bit program's UserV claimant, called by OS_CallAVector, reads the mode from R15: SVC26 (3), as RISC OS 3
      // entered it, not the 32-bit SVC mode (whose R15 has no mode bits).
      writeFileSync(join(dir, "a,ffb"), [
        "DIM c% 256:FOR p%=4 TO 6 STEP 2:P%=&8000:O%=c%",
        '[OPT p%:MOV r0,#0:ADR r1,h:MOV r2,#0:SWI "OS_Claim":MOV r9,#0:SWI "OS_CallAVector"',
        'MOV r0,#0:ADR r1,h:MOV r2,#0:SWI "OS_Release":LDR r0,m:ADD r0,r0,#48:SWI "OS_WriteC":SWI "OS_NewLine":SWI "OS_Exit"',
        ".m:EQUD 7:.h:MOV r10,pc:AND r10,r10,#3:STR r10,m:MOV pc,r14:]:NEXT",
        'SYS "OS_File",10,"$.p",&FF8,,c%,O%',
      ].join("\n") + "\n");
      expect(runNative(dir, ["BASIC", "-quit", "$.a"]).stderr).toBe("");
      expect(runNative(dir, ["Run", "$.p"], { RISCOS_26BIT: "1" }).stdout).toBe("3\n");
      // Outside $, an application's Obey$Dir is RISC OS components after "Unix:/", a '.' before its leaf.
      const out = mkdtempSync(join(tmpdir(), "riscos-gmo-"));
      try {
        mkdirSync(join(out, "!Ap"));
        writeFileSync(join(out, "!Ap", "!Run,feb"), "Echo <Obey$Dir>\n");
        const ro = `Unix:/${join(out, "!Ap").slice(1).split("/").join(".")}\n`;
        expect(runNative(dir, ["-run", join(out, "!Ap", "!Run,feb")]).stdout).toBe(ro);
        // Run with the host's slashes (Unix:/a/b/!Ap) canonicalises it so too, as OS_FSControl 37 does.
        expect(runNative(dir, ["Run", `Unix:${join(out, "!Ap")}`]).stdout).toBe(ro);
      } finally {
        rmSync(out, { recursive: true, force: true });
      }
    } finally {
      rmSync(dir, { recursive: true, force: true });
    }
  }, 60_000);
});

// A Draw file made here: a red triangle outlined in black, a blue shape of Bézier curves, a thick green line.
function drawFile(): Uint8Array {
  const O = 256; // Draw units an OS unit
  const path = (fill: number, outline: number, width: number, els: number[][]): number[] => {
    const xs = els.flatMap(([, ...p]) => p.filter((_, i) => i % 2 === 0)), ys = els.flatMap(([, ...p]) => p.filter((_, i) => i % 2 === 1));
    const body = [fill, outline, width * O, 0, ...els.flatMap(([tag = 0, ...p]) => [tag, ...p.map((v) => v * O)]), 0];
    return [2, 24 + body.length * 4, Math.min(...xs) * O, Math.min(...ys) * O, Math.max(...xs) * O, Math.max(...ys) * O, ...body];
  };
  const words = [
    ...path(0x0000ff00, 0x00000000, 4, [[2, 200, 200], [8, 600, 200], [8, 400, 600], [5]]),
    ...path(0xff000000, -1, 0, [[2, 700, 300], [6, 700, 500, 1100, 500, 1100, 300], [6, 1100, 100, 700, 100, 700, 300], [5]]),
    ...path(-1, 0x00ff0000, 16, [[2, 150, 750], [8, 1150, 850]]),
  ];
  const b = Buffer.alloc(40 + words.length * 4);
  b.write("Draw", 0, "latin1"); b.writeInt32LE(201, 4); b.write("OSSys test  ", 12, "latin1");
  [150, 100, 1150, 850].forEach((v, i) => b.writeInt32LE(v * O, 24 + 4 * i));
  words.forEach((w, i) => b.writeInt32LE(w | 0, 40 + 4 * i));
  return b;
}
// The Draw file drawn by RISC OS 5's DrawFile (a C module, on the ROM's SharedCLibrary) in MODE 28, as looked at.
const DRAWFILE_SUM = "6a2a2bda300275227f34f4c4b0360f2d9ddc4134bf9ca12e89db16e2d45f84e6";

describe.skipIf(!haveGcc || !haveModules)("RISC OS 5's C modules and the Wimp's edge (built natively)", () => {
  let dir = "";
  beforeAll(() => {
    dir = mkdtempSync(join(tmpdir(), "riscos-r3-"));
    native();
  }, 120_000);

  // A window of no background that its task fills (an organiser's): the icons drawn over what the task drew, as RISC
  // OS's Wimp draws them, in a redraw and then in an update that fills it again (the Toolbox shows a display field's new
  // text by an update that draws nothing itself), the task's graphics window not left at an icon's, and
  // Wimp_ReadPixTrans of the Wimp's area 1.
  it("draws a window's icons over its task's drawing, in a redraw and in an update, and keeps the task's graphics window", () => {
    writeFileSync(join(dir, "ic,fff"), [
      "DIM w% 200,b% 300,f% 16,t% 16:FOR i%=0 TO 124 STEP 4:w%!i%=0:NEXT",
      'SYS "XWimp_ReadPixTrans",&100,1,"directory",,,,f%,t% TO ;fl%:PRINT "pixtrans ";fl% AND 1',
      'SYS "Wimp_Initialise",310,&4B534154,"T"',
      "w%!0=200:w%!4=200:w%!8=1000:w%!12=800:w%!24=-1:w%!28=&FF000002:w%!32=&FF070207:w%!36=&000C0103",
      'w%!44=-1000:w%!48=1200:w%!56=&19:w%!64=1:$(w%+72)="T":w%!84=1',
      'w%!88=20:w%!92=-120:w%!96=120:w%!100=-20:w%!104=&17000002:$(w%+108)="directory"',
      'SYS "Wimp_CreateWindow",,w% TO h%:!b%=h%:SYS "Wimp_GetWindowState",,b%:SYS "Wimp_OpenWindow",,b%',
      'REPEAT:SYS "Wimp_Poll",0,b% TO r%:IF r%=1 THEN PROCr', "UNTIL r%=0", 'SYS "Wimp_CloseDown":END',
      'DEF PROCr:SYS "Wimp_RedrawWindow",,b% TO m%:WHILE m%:SYS "ColourTrans_SetGCOL",&0000FF00,,,0,0',
      'RECTANGLE FILL 200,200,800,600:SYS "Wimp_GetRectangle",,b% TO m%:ENDWHILE',
      'b%!4=0:b%!8=-600:b%!12=800:b%!16=0:SYS "Wimp_UpdateWindow",,b% TO m%:WHILE m%:SYS "ColourTrans_SetGCOL",&0000FF00,,,0,0',
      'RECTANGLE FILL 200,200,800,600:SYS "Wimp_GetRectangle",,b% TO m%:ENDWHILE:ENDPROC', "",
    ].join("\n"));
    writeFileSync(join(dir, "ic.script"), "null\nnull\nnull\n");
    const r = runNative(dir, ["BASIC", "-quit", "$.ic"], { RISCOS_WIMP: "screen", RISCOS_SCREEN_NOWAIT: "1",
      RISCOS_WIMP_SCRIPT: join(dir, "ic.script"), RISCOS_SCREENSAVE: "$.icscreen" });
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("pixtrans 0\n");
    const px = readFileSync(join(dir, "icscreen,ff9"));
    const red = (x: number, y: number) => { const o = 56 + ((767 - (y >> 1)) * 1024 + (x >> 1)) * 4; return px[o] === 255 && px[o + 1] === 0 && px[o + 2] === 0; };
    expect(red(600, 500)).toBe(true);                                 // the task's fill, in the window
    expect(red(980, 220)).toBe(true);                                 // and to its far corner, not clipped to the icon
    let icon = 0;
    for (let y = 682; y < 780; y += 4) for (let x = 222; x < 320; x += 4) if (!red(x, y)) icon++;
    expect(icon).toBeGreaterThan(20);                                 // the icon's sprite, over the update's fill
  }, 60_000);

  // The work area's colours left set for each rectangle, as RISC OS's Wimp leaves them: a task drawing without choosing
  // a colour draws in the work area's foreground, and a CLG in an update clears to its background (white for none).
  it("sets the work area's colours for each rectangle of a redraw and an update", () => {
    writeFileSync(join(dir, "wc,fff"), [
      "DIM w% 100,b% 300:FOR i%=0 TO 96 STEP 4:w%!i%=0:NEXT", 'SYS "Wimp_Initialise",310,&4B534154,"T"',
      "w%!0=200:w%!4=200:w%!8=1000:w%!12=800:w%!24=-1:w%!28=&FF000002:w%!32=&FF0B0207:w%!44=-1000:w%!48=1200",
      'SYS "Wimp_CreateWindow",,w% TO h%:!b%=h%:SYS "Wimp_GetWindowState",,b%:SYS "Wimp_OpenWindow",,b%',
      'REPEAT:SYS "Wimp_Poll",0,b% TO r%:IF r%=1 THEN PROCr', "UNTIL r%=0", 'SYS "Wimp_CloseDown":END',
      'DEF PROCr:SYS "ColourTrans_SetGCOL",&00FF0000,,,0,0:SYS "Wimp_RedrawWindow",,b% TO m%',
      'WHILE m%:RECTANGLE FILL 200,200,800,600:SYS "Wimp_GetRectangle",,b% TO m%:ENDWHILE',
      'SYS "ColourTrans_SetGCOL",&00FF0000,,,&80,0:b%!4=0:b%!8=-300:b%!12=200:b%!16=0:SYS "Wimp_UpdateWindow",,b% TO m%',
      'WHILE m%:CLG:SYS "Wimp_GetRectangle",,b% TO m%:ENDWHILE:ENDPROC', "",
    ].join("\n"));
    writeFileSync(join(dir, "wc.script"), "null\nnull\nnull\n");
    const r = runNative(dir, ["BASIC", "-quit", "$.wc"], { RISCOS_WIMP: "screen", RISCOS_SCREEN_NOWAIT: "1",
      RISCOS_WIMP_SCRIPT: join(dir, "wc.script"), RISCOS_SCREENSAVE: "$.wcscreen" });
    expect(r.stderr).toBe("");
    const px = readFileSync(join(dir, "wcscreen,ff9"));
    const at = (x: number, y: number) => { const o = 56 + ((767 - (y >> 1)) * 1024 + (x >> 1)) * 4; return [px[o], px[o + 1], px[o + 2]].join(","); };
    expect(at(800, 500)).toBe("221,0,0");                            // the redraw's fill in the work area's foreground
    expect(at(300, 600)).toBe("255,255,255");                        // the update's CLG in white, not the task's green
  }, 60_000);

  // What a 26-bit emulator asks of the OS: a processor vector claimed and a data abort taken into it
  // (the fault address in CP15), the HAL through OS_Hardware, the processor's features, the application space limit.
  it("takes a data abort into a claimed processor vector, and answers OS_Hardware, OS_PlatformFeatures and OS_DynamicArea 26", () => {
    writeFileSync(join(dir, "pv,fff"), [
      "DIM c% 256", "FOR pass%=0 TO 2 STEP 2", "P%=c%", "[OPT pass%",
      ".h STMFD r13!,{r0,r1}", "MRC CP15,0,R0,C6,C0,0", "ADR r1,far", "STR r0,[r1]", "LDMFD r13!,{r0,r1}", "SUBS pc,r14,#4",
      ".far EQUD 0", ".t MOV r1,#&F0000000", "LDR r0,[r1]", "MOV r0,#7", "MOV pc,r14", "]", "NEXT",
      'SYS "OS_ClaimProcessorVector",&104,h TO ,old%', "r%=USR(t)", 'SYS "OS_ClaimProcessorVector",4,old%,h',
      'PRINT "abort at &";~!far;" then ";r%',
      'SYS "OS_PlatformFeatures",0 TO f%', 'SYS "OS_Hardware",,,,,,,,,0,12 TO n%',
      'SYS "OS_DynamicArea",26,0 TO ,lim%', 'SYS "OS_DynamicArea",26,&1C00000', 'SYS "OS_ReadDynamicArea",-1 TO ,,max%',
      'PRINT "features &";~f%;" timers ";n%;" limit &";~lim%;" max &";~max%', "",
    ].join("\n"));
    const r = runNative(dir, ["-quit", "pv"]);
    expect(r.stderr).toBe("");
    expect(r.stdout).toBe("Program renumbered\nabort at &F0000000 then 7\nfeatures &8002017B timers 2 limit &20000000 max &1BF8000\n");
  }, 60_000);

  // What a 26-bit emulator reads as RISC OS lays it out: OS_GBPB 12's entries (the file type at 20, the name at 24), OS_Find
  // through a path variable named in R2, a name that a space ends, and the length word before a ROM module.
  it("answers OS_GBPB 12, OS_Find with a path variable, and a ROM module's length word as RISC OS does", () => {
    mkdirSync(join(dir, "gb"), { recursive: true });
    writeFileSync(join(dir, "gb", "one,ffb"), "");
    writeFileSync(join(dir, "gbpb,fff"), [
      "DIM b% 256", 'SYS "OS_GBPB",12,"$.gb",b%,1,0,256,"*" TO ,,,n%',
      's$="":j%=b%+24:WHILE ?j%>31:s$+=CHR$(?j%):j%+=1:ENDWHILE', 'PRINT n%;" &";~b%!20;" ";s$',
      'OSCLI "Set Gb$Path $.gb."', 'SYS "OS_Find",&42,"one ","Gb$Path" TO h%', 'IF h% THEN PRINT "found":SYS "OS_Find",0,h% ELSE PRINT "not found"',
      'SYS "OS_Module",18,"BASIC" TO ,,,m%', "PRINT m%!-4 > 10000", "",
    ].join("\n"));
    const r = runNative(dir, ["-quit", "gbpb"]);
    expect(r.stderr).toBe("");
    expect(r.stdout).toBe("Program renumbered\n         1 &FFB one\nfound\n        -1\n");
  }, 60_000);

  // What old games and their run files met: the sound system (SoundChannels works in its fixed workspace, over our
  // level 0), "*FX200,1" with no space, "If ... Then Else ...", an Absolute that ends with MOV pc, lr, a directory
  // copied with *Copy's R, and the end of an enumeration of variables with R3 0.
  it("runs SoundChannels over our SoundDMA, and the commands, exits and calls old programs make", () => {
    mkdirSync(join(dir, "sd", "from", "in"), { recursive: true });
    writeFileSync(join(dir, "sd", "from", "in", "f,ffd"), "x");
    writeFileSync(join(dir, "sd", "ret,ff8"), Buffer.from([0x0e, 0xf0, 0xa0, 0xe1]));   // MOV pc, lr
    writeFileSync(join(dir, "sd", "snd,fff"), [
      'OSCLI "FX200,0"', 'OSCLI "If 1 Then Else Echo wrong"', 'OSCLI "Copy $.sd.from $.sd.to ~CR~V"',
      'SYS "XOS_ReadVarVal","NoSuchVar*",0,-1,0,0 TO ,,,c%', 'PRINT "context ";c%',
      "VOICES 2", "SOUND 1,-15,53,2", 'SYS "Sound_Configure",0,0,0,0,0 TO ch%', 'SYS "Sound_Enable",0 TO en%',
      'PRINT "channels ";ch%;" enabled ";en%', "",
    ].join("\n"));
    writeFileSync(join(dir, "sd", "t,feb"), "BASIC -quit $.sd.snd\n$.sd.ret\nEcho after\n");
    const r = runNative(dir, ["Obey", "$.sd.t"]);
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("context 0\nchannels 2 enabled 2\nafter\n");
    expect(readFileSync(join(dir, "sd", "to", "in", "f,ffd"), "utf8")).toBe("x");
  }, 60_000);

  // Sound made: SoundChannels and WaveSynth fill the 8-bit buffer when our level 0 asks (as SoundDMA's interrupt did),
  // and it is turned into 16-bit stereo by each channel's position. What would go to the Audio module is kept in a WAV
  // file: A (pitch 89) hard left and C above it (101) hard right, half a second each, at 20833 Hz (48 microseconds).
  // Meanwhile an assembler loop checks its registers and flags on every turn: the sound's interrupts, taken while it
  // runs (the channel's duration counts down), change nothing of it.
  it("plays SOUND at its pitch and stereo position, and the interrupted program's registers are kept", () => {
    mkdirSync(join(dir, "snd"), { recursive: true });
    const wav = join(dir, "snd", "out.wav");
    writeFileSync(join(dir, "snd", "p,fff"), [
      "DIM c% 400", "FOR p%=0 TO 2 STEP 2", "P%=c%", "[OPT p%", " STMFD r13!,{r14}",
      " MOV r0,#1:MOV r1,#2:MOV r2,#3:MOV r3,#4:MOV r4,#5:MOV r5,#6:MOV r6,#7:MOV r7,#8:MOV r8,#9:MOV r9,#10:MOV r10,#11:MOV r11,#12",
      " MOV r12,#&200000", ".loop",
      " TEQ r0,#1:TEQEQ r1,#2:TEQEQ r2,#3:TEQEQ r3,#4:TEQEQ r4,#5:TEQEQ r5,#6",
      " TEQEQ r6,#7:TEQEQ r7,#8:TEQEQ r8,#9:TEQEQ r9,#10:TEQEQ r10,#11:TEQEQ r11,#12",
      " BNE fail", " SUBS r12,r12,#1", " BGT loop", " MOV r0,r12", " LDMFD r13!,{pc}", ".fail", " MVN r0,#0", " LDMFD r13!,{pc}", "]", "NEXT",
      "VOICES 2", "*ChannelVoice 2 1", "STEREO 1,-127", "STEREO 2,127", "SOUND 1,-15,89,10", "SOUND 2,-15,101,10",
      'SYS "Sound_ReadControlBlock",1,12 TO ,,a%', "r%=USR(c%)", 'SYS "Sound_ReadControlBlock",1,12 TO ,,b%',
      'PRINT "loop ";r%;" interrupted ";a%<>b%', "",
    ].join("\n"));
    const r = runNative(dir, ["-quit", "$.snd.p"], { RISCOS_SOUND_WAV: wav });
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("loop 0 interrupted -1\n");
    const d = readFileSync(wav);
    expect(d.readUInt32LE(24)).toBe(20833);
    const frames = (d.length - 44) / 4, s = new Int16Array(d.buffer, d.byteOffset + 44, frames * 2);
    const side = (c: number) => Array.from({ length: frames }, (_, i) => s[2 * i + c]!);
    const [left, right] = [side(0), side(1)];
    const loud = (x: number[]) => { const on = x.flatMap((v, i) => (v ? [i] : [])); return (on.at(-1)! - on[0]!) / 20833; };
    // The strongest frequency in the first quarter second (a sum over 1 Hz steps).
    const pitch = (x: number[]) => {
      let best = 0, at = 0;
      for (let f = 300; f <= 700; f++) {
        let c = 0, q = 0;
        for (let i = 0; i < 5208; i++) { const w = (2 * Math.PI * f * i) / 20833; c += x[i]! * Math.cos(w); q += x[i]! * Math.sin(w); }
        if (c * c + q * q > best) { best = c * c + q * q; at = f; }
      }
      return at;
    };
    expect(Math.abs(pitch(left) - 440)).toBeLessThanOrEqual(2);
    expect(Math.abs(pitch(right) - 523)).toBeLessThanOrEqual(2);
    expect(loud(left)).toBeGreaterThan(0.45);
    expect(loud(left)).toBeLessThan(0.6);
    // Hard left and hard right: each channel is heard on its own side alone (so the two sides differ in pitch).
    expect(Math.max(...left.map(Math.abs))).toBeGreaterThan(10000);
  }, 60_000);

  // What older applications ask (an organiser, a database, a BASIC program of the 1990s): the state of an icon the
  // window does not have (-1), pages found and protected where they are, a shrink of a dynamic area by less than its
  // pages, *ADFS, *RMEnsure ADFS and a command's name run into a variable.
  it("answers an icon a window lacks, the memory map, a dynamic area's shrink and its memory given as it grows, *ADFS and RUN<var>", () => {
    mkdirSync(join(dir, "old"), { recursive: true });
    writeFileSync(join(dir, "old", "p,fff"), [
      'SYS "Wimp_Initialise",200,&4B534154,"T"', "DIM w% 100,b% 40:FOR i%=0 TO 96 STEP 4:w%!i%=0:NEXT",
      "w%!8=200:w%!12=200:w%!20=-1:w%!44=-200:w%!48=200", 'SYS "Wimp_CreateWindow",,w% TO h%',
      '!b%=h%:b%!4=-1:SYS "Wimp_GetIconState",,b%:PRINT "icon &";~b%!24;" ";b%!28', 'SYS "Wimp_CloseDown"',
      "DIM t% 40:t%!0=0:t%!4=&9000:t%!12=0:t%!16=&7FFF0000:t%!24=-1", 'SYS "OS_FindMemMapEntries",t%',
      'PRINT "pages ";t%!0;" ";t%!8;" ";t%!12;" ";t%!20', "t%!8=1:t%!12=-1", 'SYS "OS_SetMemMapEntries",t%',
      't%!0=0:t%!8=0:SYS "OS_FindMemMapEntries",t%:PRINT "protected ";t%!8',
      't%!4=&A000:SYS "XOS_SetMemMapEntries",t% TO e%;f%:PRINT "moved ";f% AND 1',
      'SYS "OS_DynamicArea",0,-1,&3000,-1,&80,&10000,0,0,"Old" TO ,a%',
      'SYS "OS_ChangeDynamicArea",a%,-&1800:SYS "OS_ChangeDynamicArea",a%,-&800:SYS "OS_ReadDynamicArea",a% TO ,s%',
      'PRINT "area &";~s%', 'SYS "OS_DynamicArea",1,a%',
      'SYS "OS_DynamicArea",0,-1,&1000,-1,&80,&1000000,0,0,"Big" TO ,a%,,d%',
      'SYS "OS_ValidateAddress",d%+&200000,d%+&200004 TO ;f%:PRINT "beyond its size ";f% AND 2',
      'SYS "OS_ChangeDynamicArea",a%,&300000:SYS "OS_ValidateAddress",d%+&200000,d%+&200004 TO ;f%:PRINT "grown ";f% AND 2',
      'SYS "OS_DynamicArea",1,a%',
      'OSCLI "ADFS"', 'OSCLI "RMEnsure ADFS 3.00 Error no ADFS"', 'OSCLI "Set Old$Dir $.old"', 'OSCLI "ECHO<Old$Dir>"', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.old.p"], { RISCOS_WIMP: "record", RISCOS_WIMP_LOG: join(dir, "old", "log") });
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("icon &800000 13\npages 9 0 -1 3\nprotected 1\nmoved 1\narea &2000\nbeyond its size 2\ngrown 0\n$.old\n");
  }, 60_000);

  // A tool bar's icons made empty and placed afterwards, as some programs lay theirs out.
  it("moves an icon with Wimp_ResizeIcon", () => {
    writeFileSync(join(dir, "resize,fff"), [
      'SYS "Wimp_Initialise",200,&4B534154,"T"', "DIM w% 100,b% 40:FOR i%=0 TO 96 STEP 4:w%!i%=0:NEXT",
      "w%!8=200:w%!12=200:w%!20=-1:w%!44=-200:w%!48=200", 'SYS "Wimp_CreateWindow",,w% TO h%',
      '!b%=h%:FOR i%=4 TO 16 STEP 4:b%!i%=0:NEXT:b%!20=&17000011:$(b%+24)="Go"', 'SYS "Wimp_CreateIcon",,b% TO i%',
      'SYS "Wimp_ResizeIcon",h%,i%,10,-50,90,-10', '!b%=h%:b%!4=i%:SYS "Wimp_GetIconState",,b%',
      'PRINT ;b%!8;" ";b%!12;" ";b%!16;" ";b%!20', 'SYS "XWimp_ResizeIcon",h%,i%+1,0,0,1,1 TO ;f%:PRINT "other ";f% AND 1',
      'SYS "Wimp_CloseDown"', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.resize"], { RISCOS_WIMP: "record" });
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("10 -50 90 -10\nother 1\n");
  }, 60_000);

  // A nested window (Wimp_OpenWindow with "TASK", its parent and how it is linked): stacked with its parent, which is
  // still at the top of the stack with it above, and moved with it by the edges it is linked to.
  it("keeps a nested window with its parent, in the stack and where it goes", () => {
    writeFileSync(join(dir, "nest,fff"), [
      'SYS "Wimp_Initialise",310,&4B534154,"T"', "DIM w% 100,b% 40:FOR i%=0 TO 96 STEP 4:w%!i%=0:NEXT",
      "w%!0=100:w%!4=100:w%!8=300:w%!12=300:w%!24=-1:w%!28=&80000002:w%!44=-200:w%!48=200", 'SYS "Wimp_CreateWindow",,w% TO p%',
      "w%!4=60:w%!8=140:w%!12=100:w%!28=&80800040:w%!44=-40:w%!48=40", 'SYS "Wimp_CreateWindow",,w% TO c%', 'SYS "Wimp_CreateWindow",,w% TO d%',
      "w%!0=500:w%!4=100:w%!8=700:w%!12=300:w%!28=&80000002:w%!44=-200:w%!48=200", 'SYS "Wimp_CreateWindow",,w% TO o%',
      '!b%=p%:SYS "Wimp_GetWindowState",,b%:SYS "Wimp_OpenWindow",,b%',
      '!b%=c%:SYS "Wimp_GetWindowState",,b%:SYS "Wimp_OpenWindow",,b%,&4B534154,p%,&5550000',
      '!b%=o%:SYS "Wimp_GetWindowState",,b%:SYS "Wimp_OpenWindow",,b%',
      '!b%=p%:SYS "Wimp_GetWindowState",,b%:b%!4+=100:b%!8+=40:b%!12+=100:b%!16+=40:b%!28=-1:SYS "Wimp_OpenWindow",,b%',
      '!b%=c%:SYS "Wimp_GetWindowState",,b%,&4B534154 TO ,,,q%,f%:PRINT ;b%!4;" ";b%!8;" ";q%=p%;" ";~f%;" ";b%!28',
      '!b%=p%:SYS "Wimp_GetWindowState",,b%:PRINT ;b%!28', '!b%=o%:SYS "Wimp_GetWindowState",,b%:PRINT ;b%!28=p%',
      // Closing the parent: its children stay open within it, unseen, and come back with it in their order; one its
      // task closed leaves it and stays closed.
      '!b%=d%:SYS "Wimp_GetWindowState",,b%:SYS "Wimp_OpenWindow",,b%,&4B534154,p%,&5550000',
      '!b%=c%:SYS "Wimp_GetWindowState",,b%:b%!28=-1:SYS "Wimp_OpenWindow",,b%,&4B534154,p%,&5550000',
      '!b%=p%:SYS "Wimp_CloseWindow",,b%:!b%=c%:SYS "Wimp_GetWindowState",,b%,&4B534154 TO ,,,q%:PRINT ;b%!32>>16 AND 1;" ";q%=p%',
      '!b%=p%:SYS "Wimp_GetWindowState",,b%:SYS "Wimp_OpenWindow",,b%:!b%=d%:SYS "Wimp_GetWindowState",,b%:PRINT ;b%!28=c%',
      '!b%=c%:SYS "Wimp_CloseWindow",,b%:!b%=p%:SYS "Wimp_CloseWindow",,b%:SYS "Wimp_GetWindowState",,b%:SYS "Wimp_OpenWindow",,b%',
      '!b%=c%:SYS "Wimp_GetWindowState",,b%:PRINT ;b%!32>>16 AND 1;" ";:!b%=d%:SYS "Wimp_GetWindowState",,b%:PRINT ;b%!32>>16 AND 1',
      'SYS "Wimp_CloseDown"', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.nest"], { RISCOS_WIMP: "record" });
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("200 100 -1 5550000 -1\n-1\n-1\n1 -1\n-1\n0 1\n");
  }, 60_000);

  // The Internet module's sockets and the Resolver are the process's own: a listening socket on the loopback found
  // by Socket_Getsockname (Internet 4's SWI: a BSD 4.3 address, a 16-bit family) and its _1 (Internet 5's: 4.4's,
  // length and family), connected to and accepted, a word sent across, a name looked up, and a socket that is not one
  // refused with the Internet module's error for EBADF.
  it("connects, accepts and carries data with Socket_*, looks up a name with the Resolver, and reports a bad socket", () => {
    writeFileSync(join(dir, "sock,fff"), [
      "DIM a% 16,b% 64,h% 4:FOR i%=0 TO 12 STEP 4:a%!i%=0:NEXT", "a%?0=16:a%?1=2:a%!4=&0100007F",
      'SYS "Socket_Creat",2,1,0 TO l%:SYS "Socket_Bind",l%,a%,16:SYS "Socket_Listen",l%,1',
      '!h%=16:SYS "Socket_Getsockname",l%,a%,h%:PRINT "port ";(a%?2*256+a%?3)>0;" ";a%?0;" ";a%?1;:!h%=16:SYS "Socket_Getsockname_1",l%,a%,h%:PRINT " ";a%?0;" ";a%?1',
      'SYS "Socket_Creat",2,1,0 TO c%:SYS "Socket_Connect",c%,a%,16',
      '!h%=16:SYS "Socket_Accept",l%,b%,h% TO s%', 'SYS "Socket_Write",c%,"ping",4 TO n%',
      'SYS "Socket_Read",s%,b%,64 TO n%:b%?n%=13:PRINT $b%',
      'SYS "Resolver_GetHost","localhost" TO ,e%:PRINT "host ";e%!8;" ";e%!12;" ";~!(!(e%!16))',
      'SYS "XSocket_Close",200 TO e%;f%:PRINT "bad ";f% AND 1;" &";~!e%',
      'SYS "Socket_Close",s%:SYS "Socket_Close",c%:SYS "Socket_Close",l%', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.sock"]);
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("port -1 2 0 16 2\nping\nhost 2 4 100007F\nbad 1 &20E09\n");
  }, 60_000);

  // *TaskWindow with a parent: the program is a task of its own that says so (Message_TaskWindow_Ego with the -txt
  // handle), takes its keys from Message_TaskWindow_Input, sends what it writes as Message_TaskWindow_Output (control
  // codes left out without -ctrl), knows it is in a task window (TaskWindow_TaskInfo), and with -quit ends with
  // Message_TaskWindow_Morio.
  it("runs a program in a task window: its output and keys by messages to and from the task that started it", () => {
    writeFileSync(join(dir, "twc,fff"), 'SYS "TaskWindow_TaskInfo",0 TO w%:A$=GET$:SYS "OS_GetEnv" TO c$:PRINT ;w%;" got ";A$;MID$(c$,INSTR(c$,"twc")+3);:VDU 17,1\n');
    writeFileSync(join(dir, "tw,fff"), [
      'DIM b% 256:SYS "Wimp_Initialise",310,&4B534154,"P",0 TO ,t%:o$=""',
      'SYS "Wimp_StartTask","TaskWindow ""BASIC -quit $.twc  two"" -name C -task &"+STR$~t%+" -txt &1234 -quit"',
      'REPEAT:SYS "Wimp_Poll",1,b% TO r%:a%=b%!16', 'IF r%=17 AND a%=&808C2 THEN e%=b%!20:b%!0=28:b%!12=0:b%!16=&808C0:b%!20=1:b%?24=ASC"q":SYS "Wimp_SendMessage",17,b%,b%!4',
      'IF r%=17 AND a%=&808C1 THEN FOR i%=0 TO b%!20-1:o$+=CHR$(b%?(24+i%)):NEXT', "UNTIL r%=17 AND a%=&808C3",
      'PRINT ;~e%;" ";o$:SYS "Wimp_CloseDown"', "",
    ].join("\n"));
    writeFileSync(join(dir, "tw.script"), "wait 0x808C3 20\n");
    const r = runNative(dir, ["BASIC", "-quit", "$.tw"], { RISCOS_WIMP: "record", RISCOS_WIMP_SCRIPT: join(dir, "tw.script"), RISCOS_TASKS_DIR: join(dir, "tw-tasks") });
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/g, "")).toBe("1234 1 got q  two\n");
  }, 60_000);

  // The desktop font: a Font_ call on the current font (handle 0) when none was ever set is given RISC OS 5's desktop
  // font, Homerton.Medium at 12 point, made current, where it would fail with "Undefined font handle"; the Wimp reports
  // the system font (0) unless Configure (here RISCOS_DESKTOP_FONT) chose Homerton.Medium, which CMOS's WimpFont then says.
  it("makes the desktop font current for a Font_ call on handle 0 with none set; reports it as the desktop font when chosen", () => {
    writeFileSync(join(dir, "dfont,fff"), [
      "DIM b% 64",
      'SYS "Wimp_ReadSysInfo",8 TO d%:SYS "OS_Byte",161,&8C TO ,,c%:PRINT "desk ";d%>0;" ";(c%>>1) AND 15',
      'SYS "XFont_ScanString",99,"Hello",&100,&7FFFFFFF,&7FFFFFFF TO ,,,x%;f%:PRINT "lost ";f% AND 1',
      'SYS "XFont_ScanString",0,"Hello",&100,&7FFFFFFF,&7FFFFFFF TO ,,,x%;f%:PRINT "scan ";f% AND 1;" ";x%>0',
      'SYS "Font_CurrentFont" TO h%:SYS "Font_ReadDefn",h%,b% TO ,,x%,y%:i%=0:WHILE b%?i%>31:i%+=1:ENDWHILE:b%?i%=13',
      'PRINT $b%;" ";x%;" ";y%;" ";d%=0 OR d%=h%', "",
    ].join("\n"));
    for (const [chosen, desk] of [["", "0 0"], ["1", "-1 8"]] as const) {
      const r = runNative(dir, ["BASIC", "-quit", "$.dfont"], { RISCOS_DESKTOP_FONT: chosen });
      expect(r.stderr).toBe("");
      expect(r.stdout.replace(/Program renumbered\n/, "")).toBe(`desk ${desk}\nlost 1\nscan 0 -1\nHomerton.Medium 192 192 -1\n`);
    }
  }, 60_000);

  // The pointer's bounding box: OS_Word 21,1 keeps the pointer within it (a position given beyond is brought to its
  // edge, as OS_Mouse then reads), and a drag of a box keeps it where the box stays within the drag's parent, until the
  // drag is cancelled.
  it("keeps the pointer within its bounding box, and within a drag's parent", () => {
    writeFileSync(join(dir, "bound,fff"), [
      "DIM b% 20,d% 40",
      "PROCw(1,100,100,300,200):PROCat(500,50):PROCat(150,150)",
      "PROCw(1,-10000,-10000,10000,10000):PROCat(500,50)",
      'SYS "Wimp_Initialise",200,&4B534154,"T"', "PROCat(500,450)",
      "!d%=-1:d%!4=5:d%!8=480:d%!12=430:d%!16=520:d%!20=470:d%!24=400:d%!28=400:d%!32=600:d%!36=500",
      'SYS "Wimp_DragBox",,d%:PROCat(0,0):PROCat(900,900)', 'SYS "Wimp_DragBox",,-1:PROCat(0,0)',
      'SYS "Wimp_CloseDown":END',
      'DEF PROCw(r%,x%,y%,z%,t%):?b%=r%:b%?1=x%:b%?2=x%>>8:b%?3=y%:b%?4=y%>>8:b%?5=z%:b%?6=z%>>8:b%?7=t%:b%?8=t%>>8:SYS "OS_Word",21,b%:ENDPROC',
      'DEF PROCat(x%,y%):PROCw(3,x%,y%,0,0):SYS "OS_Mouse" TO x%,y%:PRINT ;x%;" ";y%:ENDPROC', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.bound"], { RISCOS_WIMP: "record" });
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("300 100\n150 150\n500 50\n500 450\n420 420\n579 479\n0 0\n");
  }, 60_000);

  // OS_FSControl 18, a file type's name in eight characters (a variable's, else "&xyz" and spaces); OS_Heap 5 asked to
  // shrink a heap past what it uses shrinks it that far and fails, R3 the bytes it did shrink by.
  it("names a file type with OS_FSControl 18, and refuses a heap's shrink past its use", () => {
    writeFileSync(join(dir, "ft,fff"), [
      'OSCLI "Set File$Type_123 Tune"', 'SYS "OS_FSControl",18,,&123 TO ,,a%,b%:PRINT "[";FNs(a%);FNs(b%);"]"',
      'SYS "OS_FSControl",18,,&456 TO ,,a%,b%:PRINT "[";FNs(a%);FNs(b%);"]"',
      'DIM h% &2000:SYS "OS_Heap",0,h%,,&2000:SYS "OS_Heap",2,h%,,&100',
      'SYS "XOS_Heap",5,h%,,-&1000 TO ;f%:PRINT "shrunk ";f% AND 1', 'SYS "XOS_Heap",5,h%,,-&1000 TO ,,,r%;f%:PRINT "refused ";f% AND 1;" ";SGN r%',
      "END", "DEFFNs(w%):=CHR$(w% AND 255)+CHR$(w%>>8 AND 255)+CHR$(w%>>16 AND 255)+CHR$(w%>>>24)", "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.ft"]);
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("[Tune    ]\n[&456    ]\nshrunk 0\nrefused 1 1\n");
  });

  // A canonical name's R5 counts the terminator among the spare bytes: a first call with no buffer gives minus the
  // name's length, and a program ends the text it read at the buffer's size less R5, on the null (OS_Args 7 alike).
  it("gives the spare bytes of a canonical name as RISC OS does, OS_FSControl 37 and OS_Args 7", () => {
    writeFileSync(join(dir, "cn,fff"), [
      'DIM b% 100:SYS "OS_FSControl",37,"$.cn",0,0,0,0 TO ,,,,,s%:PRINT STR$-s%', 'SYS "OS_FSControl",37,"$.cn",b%,0,0,100 TO ,,,,,s%',
      'b%?(100-s%)=13:PRINT STR$LEN$b%;" ";$b%', 'f%=OPENIN"$.cn":SYS "OS_Args",7,f%,b%,,,100 TO ,,,,,s%:CLOSE#f%:b%?(100-s%)=13:PRINT STR$LEN$b%', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.cn"]);
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("17\n17 HostFS::Home.$.cn\n17\n");
  });

  // OS_Byte 129 with R2 &FF: R1 0 is the OS's identifier, which a program may check before anything else; R1 1 to &7F
  // a scan of the keys (none down: &FF, C set).
  it("reads the OS's identifier and scans the keys with OS_Byte 129", () => {
    writeFileSync(join(dir, "ob,fff"), [
      'SYS "OS_Byte",129,0,255 TO ,x%,y%:PRINT STR$~x%;" ";y%', 'SYS "OS_Byte",129,&7F,255 TO ,x%;f%:PRINT STR$~x%;" ";f% AND 2', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.ob"]);
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("AA 0\nFF 2\n");
  });

  // Wimp_Extend 11 fills the whole furniture block RISC OS 5's Wimp fills, not only the borders: a program sizes its
  // own panes from the later words (here the adjust-size icon's height, +72, which was left as the stack held it).
  it("gives the whole furniture block with Wimp_Extend 11", () => {
    writeFileSync(join(dir, "fx,fff"), [
      'DIM b% 96:FOR i%=0 TO 92 STEP 4:b%!i%=-1:NEXT:b%!0=0:SYS "Wimp_Extend",11,b%',
      'FOR i%=4 TO 92 STEP 4:PRINT ;b%!i%;" ";:NEXT:PRINT', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.fx"]);
    expect(r.stderr).toBe("");
    const w = r.stdout.replace(/Program renumbered\n/, "").trim().split(" ").map(Number);
    expect(w).toHaveLength(23);
    expect(w.slice(0, 4)).toEqual([2, 42, 42, 42]);
    expect(w[17]).toBe(40);
    expect(w.every((x) => x >= 0)).toBe(true);
  });

  // Wimp_LoadTemplate with a wildcarded name gives the found name back (its 12 bytes from the index, a control
  // character ending it) in the call asking the sizes too: !MemNow keeps that name, then finds its window by it.
  it("names the template found by a wildcard in the call asking its sizes", () => {
    const t = Buffer.alloc(16 + 24 + 4 + 88);
    t.writeInt32LE(-1, 0);
    t.writeInt32LE(44, 16); t.writeInt32LE(88, 20); t.writeInt32LE(1, 24); t.write("dialog\r", 28, "latin1");
    writeFileSync(join(dir, "tp,fec"), t);
    writeFileSync(join(dir, "lt,fff"), [
      'DIM q% 16:$q%="*":SYS "Wimp_OpenTemplate",,"$.tp"',
      'SYS "Wimp_LoadTemplate",,0,,,-1,q%,0 TO ,a%,,,,,n%:PRINT $q%;" ";a%;" ";n%:SYS "Wimp_CloseTemplate"', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.lt"]);
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("dialog 88 1\n");
  });

  // Wimp_AutoScroll: the pointer held in the bottom pause zone of a window with work area below what shows. Its state
  // says so; then (no pause) an Open_Window_Request scrolls it down, behind itself so that it stays under the window
  // above it; with Scroll_Requests asked for, one of no direction as scrolling starts and then -3 down; none with the
  // pointer back in the centre; turned off, the state is 0. With the Wimp's pointer routine (1) the pointer is its
  // vertical autoscroll pointer while it scrolls, and the task's own again when it stops.
  it("scrolls a window while the pointer is held near its edge, Wimp_AutoScroll", () => {
    writeFileSync(join(dir, "auto,fff"), [
      'SYS "Wimp_Initialise",310,&4B534154,"T"', "DIM w% 100,b% 256,a% 32,p% 12:FOR i%=0 TO 96 STEP 4:w%!i%=0:NEXT",
      "w%!0=100:w%!4=100:w%!8=500:w%!12=500:w%!24=-1:w%!28=&80000002:w%!44=-2000:w%!48=400", 'SYS "Wimp_CreateWindow",,w% TO h%',
      "w%!0=600:w%!8=700", 'SYS "Wimp_CreateWindow",,w% TO o%',
      '!b%=h%:SYS "Wimp_GetWindowState",,b%:SYS "Wimp_OpenWindow",,b%:!b%=o%:SYS "Wimp_GetWindowState",,b%:SYS "Wimp_OpenWindow",,b%',
      "PROCat(300,110):!a%=h%:a%!4=40:a%!8=40:a%!12=40:a%!16=40:a%!20=0:a%!24=1:a%!28=0",
      'SYS "Wimp_AutoScroll",2,a% TO s%:PRINT ;~s%', "PROCpoll(2):PRINT ;b%!24<0;\" \";b%!28=h%",
      'SYS "Wimp_OpenWindow",,b%:!b%=h%:SYS "Wimp_GetWindowState",,b%:PRINT ;b%!28=o%',
      'SYS "Wimp_AutoScroll",6,a%:PROCpoll(10):PRINT ;b%!32;" ";b%!36;:PROCpoll(10):PRINT " ";b%!32;" ";b%!36',
      'PROCat(300,300):SYS "Wimp_AutoScroll",128,a% TO s%:PRINT ;~s%:T%=TIME:n%=0',
      'REPEAT:SYS "Wimp_Poll",2,b% TO r%:IF r%=10 THEN n%+=1', "UNTIL TIME-T%>30:PRINT ;n%",
      'SYS "Wimp_AutoScroll",0 TO s%:PRINT ;s%:SYS "Wimp_CloseDown":END',
      'DEF PROCat(x%,y%):?p%=3:p%?1=x%:p%?2=x%>>8:p%?3=y%:p%?4=y%>>8:SYS "OS_Word",21,p%:ENDPROC',
      'DEF PROCpoll(e%):REPEAT:SYS "Wimp_Poll",2,b% TO r%:UNTIL r%=e%:ENDPROC', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.auto"], { RISCOS_WIMP: "record", RISCOS_WIMP_LOG: join(dir, "auto.log") });
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("22402\n-1 -1\n-1\n0 0 0 -3\nA0806\n0\n0\n");
    const on = "(the pointer: ptr_autoscrv, 9 x 31, hot spot 4,15)", off = "(the pointer: the desktop's own)";
    expect(readFileSync(join(dir, "auto.log"), "utf8").split("\n").filter((l) => l.includes("(the pointer")).map((l) => l.trim())).toEqual([on, off, on, off]);
  }, 60_000);

  // A task's own pointer shapes: a sprite of its own made shape 2 by OS_SpriteOp 36 with its hot spot, shape 1 (the
  // Wimp's ptr_default, the desktop's own pointer) chosen again by OS_Byte 106, which gives the old number, shape 3 by
  // Wimp_SetPointerShape from two bits a pixel, and none.
  it("takes a task's pointer shapes: OS_SpriteOp 36 with its hot spot, OS_Byte 106 and Wimp_SetPointerShape", () => {
    writeFileSync(join(dir, "ptr,fff"), [
      'SYS "Wimp_Initialise",310,&4B534154,"T"', "DIM a% 2000,d% 8:!a%=2000:a%!8=16", 'SYS "OS_SpriteOp",256+9,a%',
      'SYS "OS_SpriteOp",256+15,a%,"hand",0,10,6,(2<<27)+(90<<14)+(90<<1)+1',
      'SYS "OS_SpriteOp",256+60,a%,"hand",0 TO r0%,r1%,r2%,r3%:GCOL 3:RECTANGLE FILL 4,4,8,8:SYS "OS_SpriteOp",r0%,r1%,r2%,r3%',
      'SYS "OS_SpriteOp",256+36,a%,"hand",2,3,5,0,0', 'SYS "OS_Byte",106,1 TO ,old%:PRINT ;old%',
      "d%?0=&1B:d%?1=&E4", 'SYS "Wimp_SetPointerShape",3,d%,1,2,1,0', 'SYS "OS_Byte",106,0', 'SYS "Wimp_CloseDown":END', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.ptr"], { RISCOS_WIMP: "record", RISCOS_WIMP_LOG: join(dir, "ptr.log") });
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("2\n");
    expect(readFileSync(join(dir, "ptr.log"), "utf8").split("\n").filter((l) => l.includes("(the pointer")).map((l) => l.trim())).toEqual([
      "(the pointer: shape 2, hand, 10 x 6, hot spot 3,5)", "(the pointer: the desktop's own)",
      "(the pointer: shape 3, the task's, 4 x 2, hot spot 1,0)", "(the pointer: none)"]);
  }, 60_000);

  // A file found by a path string (OS_File 12, OS_Find with bits 0 and 1 set to 1), as an overlay manager loads its
  // segments: each element tried in turn.
  it("loads and opens a file found by a path string", () => {
    mkdirSync(join(dir, "pseg"), { recursive: true });
    writeFileSync(join(dir, "pseg", "s1,ffd"), "SEG1");
    writeFileSync(join(dir, "ps,fff"), [
      'DIM b% 16:b%!4=0:SYS "OS_File",12,"s1",b%,0,"$.none.,$.pseg." TO t%:PRINT ;t%;" ";CHR$b%?0;CHR$b%?3',
      'SYS "OS_Find",&4D,"s1","$.none.,$.pseg." TO h%:PRINT CHR$BGET#h%:CLOSE#h%', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.ps"]);
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("1 S1\nS\n");
  });

  // A Utility file (&FFC) run by a name that is no host path, as an application's !Run runs one of its own outside $:
  // loaded by the name it was found by. (STMFD sp!,{lr}; MOV r0,#'U'; SWI OS_WriteC; LDMFD sp!,{pc}.)
  it("runs a Utility file named outside $, and evaluates a variable named like an operator, RIGHT and LEFT", () => {
    const outside = mkdtempSync(join(tmpdir(), "riscos-util-"));
    const code = Buffer.alloc(16);
    [0xe92d4000, 0xe3a00055, 0xef000000, 0xe8bd8000].forEach((w, i) => code.writeUInt32LE(w, i * 4));
    writeFileSync(join(outside, "u,ffc"), code);
    const r = runNative(dir, ["Run", `Unix:${outside}.u`]);
    expect(r.stderr).toBe("");
    expect(r.stdout).toBe("U");
    // And a variable whose name starts with an operator's word (STR, LEN, NOT, VAL) read in an expression as itself,
    // RIGHT and LEFT, a string compared with a number as a number, a <variable> outside quotes and inside them expanded in an expression, an Obey file's own Obey$Dir kept for its next line, and Obey with no file, which ends the file.
    writeFileSync(join(dir, "ev,feb"), 'SetEval StrX$Vsn 104\nIf StrX$Vsn < 103 Then Echo old Else Echo new\nIf LEN "abc" = 3 AND NOT 0 Then Echo ops\n' +
      'Set X$P a.b.App.\nIf (X$P RIGHT 5)=".App." AND ("abc" LEFT 2)="ab" Then Echo ends\nSetEval X$N 0\nIf X$N = "0" Then Echo as number\nSetEval X$V <StrX$Vsn>+1\nIf "<X$V>" = "105" AND <X$V> > 104 Then Echo expanded\nSet Obey$Dir $.elsewhere\nEcho <Obey$Dir>\nIf 1 Then Obey\nEcho not reached\n');
    const e = runNative(dir, ["Obey", "$.ev"]);
    expect(e.stderr).toBe("");
    expect(e.stdout).toBe("new\nops\nends\nas number\nexpanded\n$.elsewhere\n");
  });

  // The system's tree is read-only: what a program writes there is kept in a shadow beside the choices, and read back
  // through the tree's names; the image's own files are unchanged, and one of them cannot be deleted.
  it("keeps changes to the read-only tree in a shadow, seen through the tree", () => {
    const sd = mkdtempSync(join(tmpdir(), "riscos-shadow-"));
    mkdirSync(join(sd, "tree", "sub"), { recursive: true });
    writeFileSync(join(sd, "tree", "a,fff"), "image\n");
    writeFileSync(join(sd, "tree", "b,fff"), "image\n");
    writeFileSync(join(sd, "p,fff"), [
      '10 F%=OPENUP("$.tree.a"):PTR#F%=EXT#F%:BPUT#F%,"more":CLOSE#F%',
      '20 SYS "OS_File",8,"$.tree.d":F%=OPENOUT("$.tree.d.x"):BPUT#F%,"x":CLOSE#F%',
      '30 OSCLI "Rename $.tree.d.x $.tree.sub.y"',
      '40 F%=OPENIN("$.tree.a"):WHILE NOT EOF#F%:PRINT GET$#F%;" ";:ENDWHILE:CLOSE#F%:PRINT',
      '60 OSCLI "Cat $.tree":OSCLI "Cat $.tree.sub"',
      '70 SYS "XOS_File",6,"$.tree.b" TO r%;f%:PRINT "kept: ";(f% AND 1)',
      "",
    ].join("\n"));
    const r = runNative(sd, ["BASIC", "-quit", "$.p"], { RISCOS_SHADOW_TREE: join(sd, "tree"), RISCOS_CHOICES: join(sd, "choices") });
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/ +/g, " ")).toBe("image more \na Text\nb Text\nd Directory\nsub Directory\ny Data\nkept: 1\n");
    expect(readFileSync(join(sd, "tree", "a,fff"), "utf8")).toBe("image\n");
    expect(readdirSync(join(sd, "tree")).sort()).toEqual(["a,fff", "b,fff", "sub"]);
    expect(readdirSync(join(sd, "choices", "Changes", "sub"))).toEqual(["y"]);
  });

  // In the desktop RISC OS's Task Manager is always running: a module that an application's !Run loads may list the
  // tasks before the application is a task, and *Desktop there starts what is not running yet and ends. At the command
  // line the TaskManager module, not active, refuses the list, and *Desktop is refused.
  it("lists the tasks and takes *Desktop in the desktop before the program is a task, and refuses both outside it", () => {
    mkdirSync(join(dir, "!Tk"), { recursive: true });
    writeFileSync(join(dir, "!Tk", "!Boot,feb"), "Set Tk$Dir <Obey$Dir>\n");
    writeFileSync(join(dir, "!Tk", "!Run,feb"), "BASIC -quit <Tk$Dir>.p\n");
    writeFileSync(join(dir, "!Tk", "p,fff"), [
      '10 DIM b% 64:SYS "XTaskManager_EnumerateTasks",0,b%,64 TO ,e%;f%',
      '20 IF f% AND 1 THEN PRINT "tasks refused" ELSE PRINT "tasks ";(e%-b%) DIV 16',
      '30 SYS "XOS_CLI","Desktop" TO ;f%:PRINT "desktop ";f% AND 1',
      "",
    ].join("\n"));
    const r = runNative(dir, ["-run", join(dir, "!Tk", "!Run,feb")]);
    expect(r.stderr).toBe("");
    expect(r.stdout).toBe("tasks 0\ndesktop 0\n");
    expect(runNative(dir, ["BASIC", "-quit", "$.!Tk.p"]).stdout).toBe("tasks refused\ndesktop 1\n");
  });

  // An application's variables, as its !Boot set them when the image was built: taken when first asked for, by name, by
  // *Show, or not at all once the program has unset one.
  it("takes the applications' variables from their file when first asked for", () => {
    writeFileSync(join(dir, "appvars"), "0 Ab$Path Unix:/x.\n2 Ab$Mac <Ab$Path>y\n0 Alias$Abcmd Echo ab %*0\n0 Ab$Gone 1\n");
    writeFileSync(join(dir, "av,feb"), "Echo <Ab$Mac>\nAbcmd hello\nUnset Ab$Gone\nEcho [<Ab$Gone>]\nShow Ab$P*\n");
    const r = runNative(dir, ["Obey", "$.av"], { RISCOS_APPVARS: join(dir, "appvars") });
    expect(r.stderr).toBe("");
    expect(r.stdout).toBe("Unix:/x.y\nab hello\n[]\nAb$Path : Unix:/x.\n");
    // With the build's filter of the names it holds (in the variables read at every start), the same.
    writeFileSync(join(dir, "avfilter"), spawnSync(native(), ["--lazy-filter", join(dir, "appvars")], { encoding: "utf8" }).stdout);
    expect(readFileSync(join(dir, "avfilter"), "utf8")).toMatch(/^#lazy [0-9a-f]{1024}\n$/);
    const f = runNative(dir, ["-vars", join(dir, "avfilter"), "Obey", "$.av"], { RISCOS_APPVARS: join(dir, "appvars") });
    expect(f.stdout).toBe(r.stdout);
  });

  // What old games and applications of the 1990s ask: the numbered dynamic areas and a change that cannot all be made,
  // a second screen bank, new areas and heap blocks in RISC OS's units, the country, no I/O controller, FileV, a file
  // name ended by a space, a wildcarded *Info, Obey named through Obey$Dir, Boot$OSVersion, SoundChannels there for a
  // voice that asks first, and an untyped file run at the addresses its name carries.
  it("answers the system's dynamic areas, screen banks and old programs' other habits", () => {
    const d = join(dir, "r3b");
    mkdirSync(join(d, "!Ob"), { recursive: true });
    mkdirSync(join(d, "w"), { recursive: true });
    writeFileSync(join(d, "w", "a,ffd"), "a");
    writeFileSync(join(d, "w", "b,ffd"), "b");
    writeFileSync(join(d, "!Ob", "!Run,feb"), "Obey <Obey$Dir>.!Boot\n");
    writeFileSync(join(d, "!Ob", "!Boot,feb"), "Echo <Obey$Dir>\n");
    // SWI OS_WriteS "hi", SWI OS_Exit, at &9000.
    const u = Buffer.alloc(12);
    u.writeUInt32LE(0xef000001, 0); u.writeUInt32LE(0x00006968, 4); u.writeUInt32LE(0xef000011, 8);
    writeFileSync(join(d, "u,00009000-00009000"), u);
    writeFileSync(join(d, "p,fff"), [
      'SYS "Sound_Configure",0,0,0,0,0 TO ,,,l1%:PRINT "channels ";-(l1%<>0)',
      "DIM v% 32,r% 32,b% 32,h% 256,cnt% 4,c% 64",
      'SYS "XOS_ChangeDynamicArea",1,-&4000000 TO e%,m%;f%:PRINT "rma ";f% AND 1;" ";m%;" &";~!e%',
      'SYS "OS_ReadModeVariable",-1,7 TO ,,bank%:SYS "XOS_ChangeDynamicArea",2,bank%',
      'SYS "OS_Byte",112,2 TO ,o%:v%!0=148:v%!4=149:v%!8=-1:SYS "OS_ReadVduVariables",v%,r%',
      'PRINT "bank ";o%;" ";-(r%!0-r%!4=bank%):SYS "OS_Byte",112,1',
      'SYS "OS_DynamicArea",0,-1,&18,-1,&80,&10000,0,0,"R3" TO ,n%:SYS "OS_ReadDynamicArea",n% TO ,z%:SYS "OS_DynamicArea",1,n%',
      '!h%=0:SYS "OS_Heap",0,h%,,256:SYS "OS_Heap",2,h%,,8 TO ,,a%:SYS "OS_Heap",2,h%,,8 TO ,,a2%:PRINT "area &";~z%;" blocks ";a2%-a%',
      'SYS "OS_Byte",70,127 TO ,cn%:SYS "OS_ServiceCall",,&43,2,1,b%,16 TO ,cl%,,,,l%:b%?l%=13:PRINT "country ";cn%;" ";$b%;" ";cl%',
      'SYS "OS_Memory",9,&400 TO ,io%:PRINT "io ";io%',
      "P%=c%:[OPT 0:.fv STMFD r13!,{r0}:LDR r0,[r12]:ADD r0,r0,#1:STR r0,[r12]:LDMFD r13!,{r0}:MOV pc,r14:]",
      '!cnt%=0:SYS "OS_Claim",8,fv,cnt%:SYS "OS_File",17,"$.r3b.p and a tail" TO t%:SYS "OS_Release",8,fv,cnt%',
      'PRINT "file ";t%;" filev ";!cnt%',
      'OSCLI "Info $.r3b.w.*"', 'OSCLI "Run $.r3b.!Ob"', 'OSCLI "Echo <Boot$OSVersion>"', 'OSCLI "Run $.r3b.u"', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.r3b.p"]);
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "").replace(/ +WR\/R FFD .*\n/g, "\n")).toBe(
      "channels 1\nrma 1 0 &1C1\nbank 1 1\narea &1000 blocks 12\ncountry 1 UK 0\nio 0\nfile 1 filev 1\n" +
      "a\nb\n$.r3b.!Ob\n530\nhi");
  }, 60_000);

  // Memory given as it is used: an address deep in the slot, at the end of a large RMA claim and past the screen's area
  // is valid, reads as zero and keeps what is written, as when each region was mapped whole (an instruction that aborts
  // there is done again once its page is given); RISCOS_STATS says what was mapped (and what was touched past the area),
  // and RISCOS_MAP_ALL=1 maps every region whole at the start.
  it("gives application space, the RMA and the screen memory as they are used, or all of it at the start", () => {
    writeFileSync(join(dir, "lazy,fff"), [
      'SYS "OS_ValidateAddress",&C00000,&C00004 TO ;f%:PRINT "valid ";f% AND 2',
      'PRINT ?&C00000;:?&C00000=7:PRINT " ";?&C00000',
      'SYS "OS_Module",6,,,&180000 TO ,,b%:PRINT b%?&17FFF0;:b%?&17FFF0=9:PRINT " ";b%?&17FFF0',
      // (An STM of the user bank's registers, from SVC mode, into a page not yet touched: done again in SVC mode.)
      'DIM c% 64:P%=c%:[OPT 0:MOV r3,r14:SWI "OS_EnterOS":MOV r1,#&D00000:MOV r0,#42:STMIA r1,{r0,r3}^:MRS r2,CPSR:MSR CPSR_c,#&10:AND r0,r2,#&1F:MOV pc,r3:]',
      'PRINT "mode ";USR c%;" ";?&D00000',
      'MODE 28:SYS "OS_ReadDynamicArea",2 TO s%,z%:PRINT s%?(z%+&100000);:s%?(z%+&100000)=5:PRINT " ";s%?(z%+&100000)', "",
    ].join("\n"));
    const mapped = (err: string, region: string) => Number(new RegExp(`\\] +${region} +(\\d+)`).exec(err)?.[1]);
    for (const all of ["", "1"]) {
      const r = runNative(dir, ["BASIC", "-quit", "$.lazy"], { RISCOS_STATS: "1", RISCOS_MAP_ALL: all });
      // eslint-disable-next-line no-control-regex
      expect(r.stdout.replace(/\x1b\[[0-9;]*[A-Za-z]/g, "").replace(/ +/g, " ")).toBe("Program renumbered\nvalid 0\n 0 7\n 0 9\nmode 19 42\n 0 5\n");
      const got = [mapped(r.stderr, "application space"), mapped(r.stderr, "RMA"), mapped(r.stderr, "screen")];
      if (all) expect(got).toEqual([16384, 12288, 15360]);
      else got.forEach((kib) => expect(kib).toBeLessThanOrEqual(6144));
      expect(r.stderr).toContain(all ? "(all mapped at the start)" : "the screen's area 1\n");
    }
  }, 60_000);

  // OS_SpriteOp 17, which the ROM's !Paint calls on every sprite file it loads: RISC OS 5's SpriteExtend answers it
  // (as ARM code, from the sources), and gives an error, "Unrecognised sprite data", for a bad one: a count that is wrong, a free
  // pointer past the end, a first sprite not at a word, a sprite that runs on past the used part.
  it("checks a sprite area, OS_SpriteOp 17: a good one passes, and each kind of bad one is refused", () => {
    writeFileSync(join(dir, "chk17,fff"), [
      "DIM a% 4000:!a%=4000:a%!4=0:a%!8=16:a%!12=16",
      'SYS "OS_SpriteOp",256+15,a%,"one",0,16,16,28',
      'SYS "OS_SpriteOp",256+15,a%,"two",1,9,5,&181680B5',
      "n%=a%!12",
      'DEF FNchk:LOCAL e%:SYS "XOS_SpriteOp",256+17,a% TO e%:=e%>1000',
      'PRINT "good ";FNchk;" system ";',
      'SYS "XOS_SpriteOp",17 TO e%:PRINT e%>1000',
      "a%!4=5:PRINT \"count \";FNchk;:a%!4=2",
      "a%!12=4004:PRINT \" free \";FNchk;:a%!12=n%",
      "a%!8=18:PRINT \" first \";FNchk;:a%!8=16",
      "o%=a%!16:a%!16=n%:PRINT \" next \";FNchk;:a%!16=o%",
      "PRINT \" again \";FNchk",
      'a%!4=3:SYS "XOS_SpriteOp",256+17,a% TO e%:PRINT $(e%+4)', "",
    ].join("\n"));
    const r = runNative(dir, ["-quit", "chk17"]);
    expect(r.stderr).toBe("");
    expect(r.stdout).toMatch(/^Program renumbered\ngood 0 system\s+0\ncount -1 free -1 first -1 next -1 again 0\nUnrecognised sprite data/);
  }, 60_000);

  // ColourTrans works out a destination's colours again only when its palette changes: the screen and a sprite without
  // a palette both have none, so output switched to such a sprite must tell it (Service_SwitchingOutputToSprite).
  it("gives a sprite of 256 colours its own colour numbers once output is switched to it from the screen", () => {
    writeFileSync(join(dir, "ct8,fff"), [
      'F%=OPENOUT("$.ct8res"):DIM a% 20000',
      "!a%=20000:a%!8=16:SYS \"OS_SpriteOp\",&109,a%:SYS \"OS_SpriteOp\",&10F,a%,\"s\",0,16,16,28",
      'SYS "Wimp_Initialise",310,&4B534154,"T"',
      'SYS "ColourTrans_ReturnColourNumber",&BAEDED00 TO s%',
      'SYS "ColourTrans_ReturnColourNumberForMode",&BAEDED00,28 TO m%',
      'SYS "OS_SpriteOp",&13C,a%,"s",0 TO r0%,r1%,r2%,r3%',
      'SYS "ColourTrans_ReturnColourNumber",&BAEDED00 TO c%',
      'SYS "ColourTrans_SetGCOL",&BAEDED00,,,&180:RECTANGLE FILL 0,0,31,31',
      'SYS "OS_SpriteOp",r0%,r1%,r2%,r3%',
      'SYS "ColourTrans_ReturnColourNumber",&BAEDED00 TO b%',
      'SYS "OS_SpriteOp",&129,a%,"s",4,4 TO ,,,,,p%',
      'BPUT#F%,STR$(s%>255)+" "+STR$(c%=m%)+" "+STR$(b%=s%)+" "+STR$(p%<256)',
      'SYS "Wimp_CloseDown":CLOSE#F%', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.ct8"], { RISCOS_WIMP: "screen" });
    expect(r.stderr).toBe("");
    // the screen's of 16 million colours; the sprite's mode's own; the screen's again after; the fill in the sprite
    expect(readFileSync(join(dir, "ct8res"), "utf8").trim()).toBe("-1 -1 -1 -1");
  }, 60_000);

  // A translation table of bytes is read in the colours of the destination it was made for: one made while output went
  // to a sprite of 256 colours holds that mode's colour numbers, one made for the screen of 16 million ColourTrans's
  // %BBGGRRTT. A sprite of 16 colours without a palette, plotted on the screen through either, takes the palette given.
  it("reads a translation table as made: for a sprite of 256 colours, or for the screen of 16 million", () => {
    writeFileSync(join(dir, "tab,fff"), [
      'F%=OPENOUT("$.tabres"):DIM a% 20000,pal% 64,t% 16,u% 16,f% 16',
      "!a%=20000:a%!8=16:SYS \"OS_SpriteOp\",&109,a%",
      'SYS "OS_SpriteOp",&10F,a%,"s",0,16,16,28:SYS "OS_SpriteOp",&10F,a%,"p",0,4,4,12',
      "FOR i%=0 TO 15:pal%!(4*i%)=&0000FF00:NEXT:!f%=1:f%!4=1:f%!8=1:f%!12=1",
      'SYS "Wimp_Initialise",310,&4B534154,"T"',
      'SYS "OS_SpriteOp",&13C,a%,"s",0 TO r0%,r1%,r2%,r3%',
      'SYS "ColourTrans_SelectTable",12,pal%,-1,-1,t%',
      'SYS "OS_SpriteOp",r0%,r1%,r2%,r3%',
      'SYS "ColourTrans_SelectTable",12,pal%,-1,-1,u%',
      'SYS "OS_SpriteOp",&134,a%,"p",100,100,0,f%,t%:SYS "OS_ReadPoint",102,102 TO ,,c%',
      'SYS "OS_SpriteOp",&134,a%,"p",200,100,0,f%,u%:SYS "OS_ReadPoint",202,102 TO ,,d%',
      'BPUT#F%,STR$~(t%?0)+" "+STR$~c%+" "+STR$~(u%?0)+" "+STR$~d%',
      'SYS "Wimp_CloseDown":CLOSE#F%', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.tab"], { RISCOS_WIMP: "screen" });
    expect(r.stderr).toBe("");
    const [t, c, u, d] = readFileSync(join(dir, "tabres"), "utf8").trim().split(" ").map((h) => parseInt(h, 16));
    // The two tables differ, and each plots red (&BBGGRR): read the other way, the first gave an olive.
    expect(t).not.toBe(u);
    for (const colour of [c!, d!]) {
      expect(colour & 255).toBeGreaterThanOrEqual(0xCC);
      expect([colour >> 8 & 255, colour >> 16 & 255].every((v) => v <= 0x33)).toBe(true);
    }
  }, 60_000);

  // Output switched to a sprite's mask with no save area starts from the defaults, so a mask plotted in the foreground
  // is solid whatever colour was set before; one with a save area keeps its state from one switch to the next. OS_ChangedBox
  // grows with what is plotted into a sprite, and a mask's pixels are read and written only within the sprite.
  it("starts a sprite's output from the defaults or its save area, grows OS_ChangedBox, and keeps mask pixels within the sprite", () => {
    writeFileSync(join(dir, "out,fff"), [
      'SYS "Wimp_Initialise",310,&4B534154,"T"',
      'F%=OPENOUT("$.outres"):DIM a% 40000,sv% 1024',
      "!a%=40000:a%!8=16:SYS \"OS_SpriteOp\",&109,a%",
      'SYS "OS_SpriteOp",&10F,a%,"d",0,16,16,&301680B5:SYS "OS_SpriteOp",&10F,a%,"b",0,8,8,25',
      'SYS "OS_SpriteOp",&11D,a%,"d":SYS "OS_SpriteOp",&11D,a%,"b"',
      'SYS "OS_SpriteOp",&13C,a%,"b",0 TO r0%,r1%,r2%,r3%:GCOL 1:RECTANGLE FILL 0,0,100,100:SYS "OS_SpriteOp",r0%,r1%,r2%,r3%',
      'SYS "OS_SpriteOp",&13D,a%,"d",0 TO r0%,r1%,r2%,r3%:SYS "OS_SetColour",16,0:CLG:GCOL 0:SYS "OS_SpriteOp",r0%,r1%,r2%,r3%',
      'SYS "OS_SpriteOp",&13D,a%,"d",0 TO r0%,r1%,r2%,r3%',
      'SYS "OS_ChangedBox",2:SYS "OS_ChangedBox",1',
      'SYS "OS_SpriteOp",&132,a%,"b",4,4:SYS "OS_ChangedBox",-1 TO ,cb%',
      'B$="box "+STR$(cb%!4)+","+STR$(cb%!8)+","+STR$(cb%!12)+","+STR$(cb%!16)',
      'SYS "OS_SpriteOp",r0%,r1%,r2%,r3%',
      'SYS "OS_SpriteOp",&12B,a%,"d",4,4 TO ,,,,,m%',
      '!sv%=0:SYS "OS_SpriteOp",&13C,a%,"d",sv% TO r0%,r1%,r2%,r3%:VDU 29,10;10;:SYS "OS_SetColour",0,&123456:SYS "OS_SpriteOp",r0%,r1%,r2%,r3%',
      'SYS "OS_SpriteOp",&13C,a%,"d",sv% TO r0%,r1%,r2%,r3%:PLOT 69,0,0:SYS "OS_SpriteOp",r0%,r1%,r2%,r3%',
      'SYS "OS_SpriteOp",&129,a%,"d",5,5 TO ,,,,,p%',
      'SYS "XOS_SpriteOp",&12C,a%,"d",-1,4,1 TO e%;f%',
      'BPUT#F%,"mask "+STR$m%+" "+B$+" pixel "+STR$~p%+" outside "+STR$(f% AND 1)',
      'SYS "Wimp_CloseDown":CLOSE#F%', "",
    ].join("\n"));
    const r = runNative(dir, ["BASIC", "-quit", "$.out"], { RISCOS_WIMP: "screen" });
    expect(r.stderr).toBe("");
    expect(readFileSync(join(dir, "outres"), "utf8").trim()).toBe("mask 1 box 2,2,10,10 pixel 123456 outside 1");
  }, 60_000);

  // Rows and columns: RISC OS 5's kernel gives 31, 32, 45 and 46 to SpriteExtend's 57 and 58 with a count of one, so ours does.
  it("inserts and deletes a sprite's rows and columns, OS_SpriteOp 31, 32, 45, 46, 57 and 58", () => {
    writeFileSync(join(dir, "rows,fff"), [
      "DIM a% 20000:!a%=20000:a%!4=0:a%!8=16:a%!12=16",
      'SYS "OS_SpriteOp",256+15,a%,"s",1,16,10,28',
      'DEF FNsz:SYS "OS_SpriteOp",256+40,a%,"s" TO ,,,w%,h%:=STR$(w%)+"x"+STR$(h%)',
      'DEF FNpx(x%,y%):SYS "OS_SpriteOp",256+41,a%,"s",x%,y% TO ,,,,,c%:=c%',
      'SYS "OS_SpriteOp",256+42,a%,"s",3,2,77:SYS "OS_SpriteOp",256+42,a%,"s",3,3,88',
      'SYS "OS_SpriteOp",256+31,a%,"s",3:PRINT "row+ ";FNsz;" ";FNpx(3,2);" ";FNpx(3,3);" ";FNpx(3,4)',
      'SYS "OS_SpriteOp",256+32,a%,"s",3:PRINT "row- ";FNsz;" ";FNpx(3,3)',
      'SYS "OS_SpriteOp",256+45,a%,"s",2:PRINT "col+ ";FNsz;" ";FNpx(3,2);" ";FNpx(4,2)',
      'SYS "OS_SpriteOp",256+46,a%,"s",0:PRINT "col- ";FNsz;" ";FNpx(3,2)',
      'SYS "OS_SpriteOp",256+57,a%,"s",1,2:SYS "OS_SpriteOp",256+58,a%,"s",1,-2:PRINT "57, 58 ";FNsz', "",
    ].join("\n"));
    const r = runNative(dir, ["-quit", "rows"]);
    expect(r.stderr).toBe("");
    // (Rows count from the bottom; a pixel's colour reads back as the mode's own number for it.)
    expect(r.stdout).toBe("Program renumbered\nrow+ 16x11 13 0 24\nrow- 16x10 24\ncol+ 17x10 0 13\ncol- 16x10 13\n57, 58 14x12\n");
  }, 60_000);

  it("draws a Draw file with DrawFile_Render, and DrawFile_BBox answers", () => {
    writeFileSync(join(dir, "pic,aff"), drawFile());
    writeFileSync(join(dir, "dfpic,fff"), [
      "MODE 28", "GCOL 128+63 TINT 255:CLG",
      'SYS "OS_File",5,"pic" TO ,,,,len%', "DIM d% len%,b% 16", 'SYS "OS_File",16,"pic",d%,0',
      'SYS "DrawFile_Render",0,d%,len%,0,0', 'SYS "DrawFile_BBox",0,d%,len%,0,b%',
      "*ScreenSave dfscreen", 'PRINT b%!0;" ";b%!4;" ";b%!8;" ";b%!12', "",
    ].join("\n"));
    const r = runNative(dir, ["-quit", "dfpic"]);
    expect(r.stderr).toBe("");
    expect(r.stdout).toMatch(/ 38400 25600 294400 217600\n$/);
    expect(sha256(readFileSync(join(dir, "dfscreen,ff9")))).toBe(DRAWFILE_SUM);
  }, 60_000);

  // With Homerton.Medium as the desktop font, the Wimp's own text is in it: Wimp_TextOp 1 measures as the Font Manager
  // does (Font_ScanString at 12 point), and an icon's text is painted by the Font Manager, anti-aliased, as wide as
  // Wimp_TextOp says, right-aligned to the same width; with the system font, 16 OS units a character as before.
  it("draws icon text in the outline desktop font, as wide as Wimp_TextOp measures it", () => {
    writeFileSync(join(dir, "df,fff"), [
      "DIM w% 300,b% 300:FOR i%=0 TO 296 STEP 4:w%!i%=0:NEXT",
      'SYS "Wimp_TextOp",1,"Homerton text",0 TO tw%', 'SYS "Font_FindFont",,"Homerton.Medium",192,192,0,0 TO f%',
      'SYS "Font_ScanString",f%,"Homerton text",&100,&7FFFFFFF,&7FFFFFFF TO ,,,x%:PRINT tw%;" ";(x%+200) DIV 400',
      'SYS "Wimp_Initialise",310,&4B534154,"T"',
      "w%!0=200:w%!4=200:w%!8=1000:w%!12=800:w%!24=-1:w%!28=&FF000002:w%!32=&00070207:w%!44=-1000:w%!48=1200:w%!84=2",
      'w%!88=20:w%!92=-120:w%!96=780:w%!100=-20:w%!104=&07000021:$(w%+108)="Homerton text"',
      'w%!120=20:w%!124=-320:w%!128=780:w%!132=-220:w%!136=&07000221:$(w%+140)="Homerton text"',
      'SYS "Wimp_CreateWindow",,w% TO h%:!b%=h%:SYS "Wimp_GetWindowState",,b%:SYS "Wimp_OpenWindow",,b%',
      'REPEAT:SYS "Wimp_Poll",0,b% TO r%:IF r%=1 THEN SYS "Wimp_RedrawWindow",,b% TO m%:WHILE m%:SYS "Wimp_GetRectangle",,b% TO m%:ENDWHILE',
      "UNTIL r%=0", 'SYS "Wimp_CloseDown":END', "",
    ].join("\n"));
    writeFileSync(join(dir, "df.script"), "null\nnull\nnull\n");
    const run = (font: string) => runNative(dir, ["BASIC", "-quit", "$.df"], { RISCOS_WIMP: "screen", RISCOS_DESKTOP_FONT: font,
      RISCOS_WIMP_SCRIPT: join(dir, "df.script"), RISCOS_SCREENSAVE: "$.dfscreen" });
    // The columns (OS units) of a row band holding anything but the white background, and how many grey (anti-aliased) pixels.
    const ink = (y0: number, y1: number) => {
      const px = readFileSync(join(dir, "dfscreen,ff9"));
      let first = 9999, last = -1, grey = 0;
      for (let y = y0; y < y1; y += 2) for (let x = 200; x < 1000; x += 2) {
        const o = 56 + ((767 - (y >> 1)) * 1024 + (x >> 1)) * 4, v = px[o]!;
        if (v === 255 && px[o + 1] === 255) continue;
        first = Math.min(first, x); last = Math.max(last, x + 2);
        if (v > 0 && v < 255) grey++;
      }
      return { first, last, grey };
    };
    let r = run("1");
    expect(r.stderr).toBe("");
    const [tw, scan] = r.stdout.replace(/Program renumbered\n/, "").trim().split(" ").map(Number);
    expect(tw).toBe(scan);
    expect(tw).toBeGreaterThan(120);
    expect(tw).toBeLessThan(16 * 13);
    const left = ink(680, 780), right = ink(480, 580);
    expect(left.grey).toBeGreaterThan(20);                            // the Font Manager's anti-aliasing
    expect(left.first).toBeGreaterThanOrEqual(224);                   // from the icon's left, 4 in
    // (The ink is the advance width less the side bearings: a few OS units less.)
    expect(left.last - left.first).toBeLessThanOrEqual(tw!);
    expect(left.last - left.first).toBeGreaterThan(tw! - 16);
    expect(left.first - 224).toBeLessThan(8);
    expect(right.last).toBeLessThanOrEqual(980 - 12);                 // right-aligned, ending 12 in
    expect(right.last).toBeGreaterThan(980 - 12 - 8);
    expect(right.last - right.first).toBe(left.last - left.first);
    r = run("0");
    expect(r.stdout).toMatch(/^\s*208 /m);                               // the system font: 16 a character
    expect(ink(680, 780).grey).toBe(0);
  }, 60_000);

  // Printing as !Draw prints: to printer:, through PDriver and RISC OS 5's own PostScript driver, PDriverPS, chosen and
  // set up at PDriver's first use without !Printers; the job, closed, goes to OSSys's lpr (here kept, RISCOS_PRINT_TO).
  // What draws reaches the driver through its vectors: the Draw module's paths (DrawV), the VDU's (WrchV, OS_Plot as
  // VDU 25) and the FontManager's text, Homerton printed in the printer's Helvetica.
  it.skipIf(!existsSync(new URL("PDriverPS,ffa", modules)))("prints a Draw file, a line and text through PDriverPS, a PostScript job for lpr", () => {
    writeFileSync(join(dir, "pic,aff"), drawFile());
    mkdirSync(join(dir, "jobs"), { recursive: true });
    writeFileSync(join(dir, "prpic,fff"), [
      'SYS "OS_File",5,"pic" TO ,,,,len%', "DIM d% len%,r% 16,m% 16,p% 8", 'SYS "OS_File",16,"pic",d%,0',
      'f%=OPENOUT("printer:"):SYS "PDriver_SelectJob",f%,"Picture"',
      "r%!0=0:r%!4=0:r%!8=1300:r%!12=900:m%!0=&10000:m%!4=0:m%!8=0:m%!12=&10000:p%!0=36000:p%!4=72000",
      'SYS "PDriver_GiveRectangle",1,r%,m%,p%,&FFFFFF00:SYS "PDriver_DrawPage",1,r%,0,0 TO more%',
      'SYS "Font_FindFont",,"Homerton.Medium",24*16,24*16,0,0 TO fh%',
      'WHILE more%:SYS "DrawFile_Render",0,d%,len%,0,0',
      'SYS "ColourTrans_SetGCOL",&FF000000,,,0,0:MOVE 100,50:DRAW 1200,50',
      'SYS "Font_Paint",fh%,"OSSys prints",&10,200,880:SYS "PDriver_GetRectangle",,r% TO more%:ENDWHILE',
      'SYS "PDriver_EndJob",f%:CLOSE#f%:PRINT "printed"', "",
    ].join("\n"));
    const r = runNative(dir, ["-quit", "prpic"], { RISCOS_PRINT_TO: join(dir, "jobs") });
    expect(r.stderr).toBe("");
    expect(r.stdout).toMatch(/printed\n$/);
    const ps = readFileSync(join(dir, "jobs", "Picture"), "latin1");
    expect(ps.startsWith("%!PS-Adobe-")).toBe(true);
    expect(ps).toMatch(/^%%Title: Picture$/m);
    expect(ps).toMatch(/^%%Pages: 1$/m);
    const page = ps.slice(ps.indexOf("%%Page: "));
    expect(page).toMatch(/^255 0 0 C GS\n.*\n51200 51200 M\n/m);    // the Draw file's red triangle, from DrawV
    expect(page).toMatch(/^38400 192000 M\n294400 217600 L\n/m);    // and its line
    expect(page).toMatch(/^0 0 255 C 1200 50 100 50 Li$/m);          // the blue from ColourV, drawn as VDU 25 by WrchV
    expect(page).toMatch(/^\/Helvetica 384 384 Fn\n\(OSSys prints\)/m); // the text, in the printer's font
    expect(ps).toMatch(/^%%DocumentFonts: Helvetica$/m);
  }, 60_000);

  it("starts the Toolbox and its object modules, which answer for a window, a menu and an icon-bar icon", () => {
    mkdirSync(join(dir, "tb"), { recursive: true });
    writeFileSync(join(dir, "tb", "Messages"), "_TaskName:Toolbox test\n");
    writeFileSync(join(dir, "tbox,fff"), readFileSync(new URL("tbox.bas", import.meta.url)));
    const r = runNative(dir, ["-quit", "tbox"], { RISCOS_WIMP_LOG: join(dir, "tbox.log") });
    expect(r.stderr).toBe("");
    // (The object's number is its block in the Toolbox's heap: where that falls is the heap's business.)
    expect(r.stdout.replace(/Window object &400A[0-9A-F]{3}:/, "Window object &400Axxx:")).toBe([
      "Program renumbered", "Toolbox_Initialise: task &10001", "GetSysInfo 0: Toolbox test",
      "Window object &400Axxx: Wimp handle &F00001", "Window_GetTitle: Hello", "Menu_GetEntryText 1: Pear", "Menu_GetTick 1: 1",
      "Iconbar_GetIconHandle: 0", "Iconbar_GetMenu is the menu: -1", "done", "",
    ].join("\n"));
    expect(readFileSync(join(dir, "tbox.log"), "utf8")).toContain('Wimp_CreateIcon on the icon bar (right, priority &0): 0,0,68,68 flags &0000311A sprite "!edit" -> 0');
  }, 60_000);

  it.skipIf(!existsSync(new URL("!Edit,ffa", modules)))("runs the ROM's !Edit to its first Wimp_Poll and on, under the recording Wimp, and saves", () => {
    const script = ["null", "iconbar 4", "click 200 200 4", 'text "Hello, RISC OS"', "key 13", 'text "Line two"',
      "click 200 200 2", "menu 0", "key 0x183", 'settext 4 2 "$.EditOut"', "key 13", "quit", ""];
    writeFileSync(join(dir, "edit.script"), script.join("\n"));
    const log = join(dir, "edit.log");
    const r = runNative(dir, ["Run", "Resources:$.Apps.!Edit"], { RISCOS_WIMP_LOG: log, RISCOS_WIMP_SCRIPT: join(dir, "edit.script") });
    expect(r.status).toBe(0);
    const lines = readFileSync(log, "utf8").split("\n");
    // To the first poll: the calls, without their arguments (but the reason codes) and with repeats folded.
    const calls = lines.slice(0, lines.findIndex((l) => l.startsWith("Wimp_Poll")) + 1).filter((l) => l.startsWith("Wimp_"))
      .map((l) => /^Wimp_(ReadSysInfo|SpriteOp) \d+/.exec(l)?.[0] ?? l.split(" ")[0]).filter((c, i, a) => c !== a[i - 1]);
    expect(calls).toEqual(["Wimp_ReadSysInfo 0", "Wimp_Initialise", "Wimp_SlotSize", "Wimp_OpenTemplate", "Wimp_LoadTemplate", "Wimp_CloseTemplate",
      "Wimp_CreateWindow", "Wimp_ReadSysInfo 7", "Wimp_SpriteOp 40", "Wimp_CreateIcon", "Wimp_Poll"]);
    expect(lines.filter((l) => /^Wimp_LoadTemplate "\*" from Edit:Templates/.test(l))).toHaveLength(14);
    expect(lines).toContain('Wimp_CreateIcon on the icon bar (right, priority &D): 0,0,68,68 flags &0000310A sprite "!edit" -> 0');
    expect(lines).toContain('Wimp_CreateWindow &F00301: title "Save as", visible 224,560,498,748, extent 0,-188,274,0, flags &84000012, colours 7/1, 7 icons');
    expect(lines.at(-2)).toBe("Wimp_CloseDown");
    expect(readFileSync(join(dir, "EditOut,fff"), "utf8")).toBe("Hello, RISC OS\nLine two");
  }, 60_000);

  // What the Filer reads of a RISC OS application (riscos --boot, outside the machine): its sprites converted
  // (a 1 by 2 sprite of 32 bits a pixel, at 90 by 45 dots an inch: square pixels make it 1 by 4) and the type its !Boot
  // claims; then a file of that type opened through it (riscos -open), which runs its !Boot and its !Run,feb.
  it("reads a RISC OS application's !Boot,feb and !Sprites,ff9 for the Filer, and opens a file of its type", () => {
    const app = join(dir, "!R4c");
    mkdirSync(app, { recursive: true });
    const sprite = (name: string, mode: number, px: number[]) => {
      const b = Buffer.alloc(44 + 4 * px.length);
      b.writeUInt32LE(b.length, 0); b.write(name, 4, "latin1");
      [0, px.length - 1, 0, 31, 44, 44, mode >>> 0].forEach((v, i) => b.writeUInt32LE(v, 16 + 4 * i));
      px.forEach((p, i) => b.writeUInt32LE(p, 44 + 4 * i));
      return b;
    };
    // (A '/' in a sprite's name stands for a dot: "!r4c/htm" is the sprite of an application !R4c.htm.)
    const area = Buffer.concat([sprite("!r4c", (6 << 27) | (45 << 14) | (90 << 1) | 1, [0xff, 0xff00]), sprite("file_123", (6 << 27) | (90 << 14) | (90 << 1) | 1, [0xff0000]), sprite("!r4c/htm", (6 << 27) | (90 << 14) | (90 << 1) | 1, [0xff])]);
    const head = Buffer.alloc(12); head.writeUInt32LE(3, 0); head.writeUInt32LE(16, 4); head.writeUInt32LE(16 + area.length, 8);
    writeFileSync(join(app, "!Sprites,ff9"), Buffer.concat([head, area]));
    writeFileSync(join(app, "!Boot,feb"), "| R4c\nIf \"<R4c$Dir>\"=\"\" Then Set R4c$Dir <Obey$Dir>\nIconSprites <R4c$Dir>.!Sprites\nSet Alias$@RunType_123 Run <R4c$Dir>.!Run %%*0\nSet Alias$@RunType_FFF Ignored\n");
    writeFileSync(join(app, "!Run,feb"), "Set R4c$Dir <Obey$Dir>\nRun <R4c$Dir>.!RunImage %*0\n");
    writeFileSync(join(app, "!RunImage,ffb"), 'SYS "OS_GetEnv" TO a$\nF%=OPENOUT("$.r4c-ran"):BPUT#F%,a$:CLOSE#F%\n');
    const r = spawnSync(native(), ["--boot", app, join(dir, "r4c.boot")], { encoding: "utf8" });
    expect(r.status).toBe(0);
    const lines = readFileSync(join(dir, "r4c.boot"), "utf8").split("\n");
    expect(lines[1]).toBe('filer type 123 /usr/bin/riscos -open "$APP"');
    expect(lines).toHaveLength(3);
    const icons = /^filer sprites (\/tmp\/riscos-icons\/\S+)$/.exec(lines[0]!)![1]!;
    // (Under the prefix of RISC OS's sprites in the desktop's pool, never OSSys's own names.)
    expect(readdirSync(icons).sort()).toEqual(["riscos_!r4c.htm.png", "riscos_!r4c.png", "riscos_file_123.png"]);
    const png = readFileSync(join(icons, "riscos_!r4c.png"));
    expect([png.readUInt32BE(16), png.readUInt32BE(20)]).toEqual([1, 4]);
    // The same for the image's own applications (the recipe): the sprites converted into a directory named, no cache.
    const into = join(dir, "r4c-into");
    expect(spawnSync(native(), ["--boot", app, join(dir, "r4c.into"), "--into", into]).status).toBe(0);
    expect(readFileSync(join(dir, "r4c.into"), "utf8").split("\n")[0]).toBe(`filer sprites ${into}/1`);
    expect(readdirSync(join(into, "1")).sort()).toEqual(["riscos_!r4c.htm.png", "riscos_!r4c.png", "riscos_file_123.png"]);
    // With the variables a run of the !Boot set (the recipe's), the types are theirs in place of those its Set lines give:
    // a run type alone claims (not a type's name, nor a type OSSys shows as its own).
    writeFileSync(join(dir, "r4c.vars"), "0 Alias$@RunType_456 Run x %*0\n0 File$Type_789 Thing\n0 Alias$@RunType_FAF Run y %*0\n0 R4c$Dir x\n");
    expect(spawnSync(native(), ["--boot", app, join(dir, "r4c.run"), "--into", join(dir, "r4c-run"), "--types", join(dir, "r4c.vars")]).status).toBe(0);
    expect(readFileSync(join(dir, "r4c.run"), "utf8").split("\n").filter((l) => l.startsWith("filer type"))).toEqual(['filer type 456 /usr/bin/riscos -open "$APP"']);
    writeFileSync(join(dir, "doc,123"), "a document\n");
    expect(runNative(dir, ["-open", app, join(dir, "doc,123")]).stderr).toBe("");
    expect(readFileSync(join(dir, "r4c-ran"), "latin1")).toMatch(/^BASIC -quit ".*!RunImage" \$\.doc\n$/);
    // The recipe's run of a !Boot in the machine (-sprites): whatever the Wimp's pool then holds, here a file named by a
    // path variable in a variable chosen by the OS version, a sprite of it renamed by a program.
    writeFileSync(join(app, "!Boot,feb"), "Set R4c$Path <Obey$Dir>.\nSet R4c$Which R4c:Old\nIf \"<Boot$OSVersion>\" >= \"500\" Then Set R4c$Which R4c:!Sprites\nIconSprites <R4c$Which>\nRun R4c:Ren\n");
    writeFileSync(join(app, "Ren,ffb"), 'SYS "Wimp_SpriteOp",26,,"file_123","file_124"\n');
    const pool = join(dir, "r4c-pool");
    expect(runNative(dir, ["-sprites", pool, "-run", join(app, "!Boot,feb")]).status).toBe(0);
    expect(readdirSync(pool).sort()).toEqual(["riscos_!r4c.htm.png", "riscos_!r4c.png", "riscos_file_124.png"]);
    // An archiver's Archive type (&DDC): its zips are OSSys's own archives' (archivefs) unless RISCOS_ARCHIVES=1.
    writeFileSync(join(app, "!Boot,feb"), "Set Alias$@RunType_DDC Run <Obey$Dir>.!Run %%*0\n");
    const claims = (archives: string) => {
      spawnSync(native(), ["--boot", app, join(dir, "arc.boot")], { env: { ...process.env, RISCOS_ARCHIVES: archives } });
      return readFileSync(join(dir, "arc.boot"), "utf8").split("\n").filter((l) => l.startsWith("filer type"));
    };
    expect(claims("")).toEqual(['filer type ddc /usr/bin/riscos -open "$APP"']);
    expect(claims("1")).toEqual(['filer type ddc /usr/bin/riscos -open "$APP"', 'filer type zip /usr/bin/riscos -open "$APP"']);
  }, 60_000);

  // A Toolbox application, the ROM's !Help (Sources/Apps/Help2, Apache-2.0), under the recording Wimp: the
  // Toolbox makes its icon-bar icon, its windows and its menu from its Res file; Quit on the menu ends it.
  it.skipIf(!existsSync(new URL("!Help,ffa", modules)))("runs the ROM's !Help, a Toolbox application, under the recording Wimp", () => {
    writeFileSync(join(dir, "help.script"), ["null", "iconbar 2", "menu 2", "null", ""].join("\n"));
    const log = join(dir, "help.log");
    const r = runNative(dir, ["Run", "Resources:$.Apps.!Help"], { RISCOS_WIMP: "record", RISCOS_WIMP_LOG: log, RISCOS_WIMP_SCRIPT: join(dir, "help.script") });
    expect(r.status).toBe(0);
    const text = readFileSync(log, "latin1");
    expect(text).toContain('Wimp_Initialise version 310, "Help"');
    expect(text).toMatch(/Wimp_CreateIcon on the icon bar \(by priority, priority &40000000\): 0,0,68,68 flags &0000311A sprite "!help"/);
    expect(text).toMatch(/Wimp_CreateWindow &[0-9A-F]+: title "About this program"/);
    expect(text).toMatch(/menu "Help" width \d+\n {4}0 "Info" warning\n {4}1 "Suspend"\n {4}2 "Quit"\n/);
    // (Quit is a Toolbox event, sent to the task itself; the task ends at it, with no script left to run.)
    expect(text).toMatch(/Wimp_PollIdle -> Menu_Selection 2\n(.*\n)*Wimp_PollIdle -> User_Message action &44EC0\n$/);
  }, 60_000);

  it("makes the choices and scrap directories at the first write, not at the start", () => {
    const choices = join(dir, "home", "!Boot", "Choices", "emulators", "RISCOS"), scrap = join(dir, "scrap");
    const env = { RISCOS_CHOICES: choices, RISCOS_SCRAP: scrap };
    writeFileSync(join(dir, "nowrite,fff"), 'PRINT "-"\n');
    expect(runNative(dir, ["-quit", "nowrite"], env).status).toBe(0);
    expect([existsSync(choices), existsSync(scrap)]).toEqual([false, false]);
    writeFileSync(join(dir, "choose,fff"), ['F%=OPENOUT("<Choices$Write>.MyApp.Opts"):BPUT#F%,"on":CLOSE#F%',
      'F%=OPENOUT("<Wimp$Scrap>"):BPUT#F%,"scrap":CLOSE#F%', ""].join("\n"));
    const r = runNative(dir, ["-quit", "choose"], env);
    expect(r.stderr).toBe("");
    expect(readdirSync(join(choices, "MyApp")).map((f) => readFileSync(join(choices, "MyApp", f), "utf8"))).toEqual(["on\n"]);
    expect(readdirSync(scrap).map((f) => readFileSync(join(scrap, f), "utf8"))).toEqual(["scrap\n"]);
  }, 60_000);

  // The single-screen Wimp: everything through the back end as a person would do it (the pointer in OS units on the
  // 1024 by 768 screen): Edit's icon on the icon bar, typing, the scroll bar's arrow, F3's save box and Return.
  it.skipIf(!existsSync(new URL("!Edit,ffa", modules)))("runs the ROM's !Edit on the single-screen Wimp: types, scrolls, saves", () => {
    const lines = Array.from({ length: 20 }, (_, i) => `text "Line ${i + 1}"\nkey 13`);
    writeFileSync(join(dir, "screen.script"), ["null", "raw 1980 66 4", "raw 600 800 4", ...lines, "raw 1060 836 4", "null",
      "key 0x183", "key 0x15", 'text "$.ScreenOut"', "key 13", "null", ""].join("\n"));
    const log = join(dir, "screen.log");
    const r = runNative(dir, ["Run", "Resources:$.Apps.!Edit"], { RISCOS_WIMP: "screen", RISCOS_WIMP_LOG: log,
      RISCOS_WIMP_SCRIPT: join(dir, "screen.script"), RISCOS_SCREENSAVE: "$.edscreen" });
    expect(r.status).toBe(0);
    const text = readFileSync(log, "utf8");
    expect(text).toContain("Wimp_Poll -> Mouse_Click 1980,66 buttons 4 window &FFFFFFFE icon 0");
    expect(text).toMatch(/Wimp_Poll -> Scroll_Request window &F00201\n(.*\n){0,2}Wimp_BlockCopy &F00201 .* by 0,-32\n/);
    expect(readFileSync(join(dir, "ScreenOut,fff"), "utf8")).toBe(Array.from({ length: 20 }, (_, i) => `Line ${i + 1}\n`).join(""));
    expect(readFileSync(join(dir, "edscreen,ff9")).length).toBe(1024 * 768 * 4 + 56);
  }, 60_000);

  // Two tasks, two processes (one process a task), talking through a tasks directory: the first's save box's file icon is
  // dragged to the second's window, and the text goes across by the RAM transfer protocol (DataSave, RAMFetch,
  // RAMTransmit with Wimp_TransferBlock: twice, as the first fills the receiver's buffer); the second then saves it.
  it.skipIf(!existsSync(new URL("!Edit,ffa", modules)))("drags a save from one Edit task to another's window, in two processes", async () => {
    const tasks = join(dir, "tasks");
    rmSync(tasks, { recursive: true, force: true });
    writeFileSync(join(dir, "a.script"), ["null", "iconbar 4", "click 200 200 4", 'text "From task one"', "key 0x183", "waittask 2",
      "click 110 55 64 4", "dragend 2 200 100", "wait 6", "wait 6", "quit", ""].join("\n"));
    writeFileSync(join(dir, "b.script"), ["null", "iconbar 4", "click 200 200 4", "wait 7", "wait 7", "key 0x183", "key 0x15",
      'text "$.Received"', "key 13", "quit", ""].join("\n"));
    const start = (who: string) => new Promise<number | null>((done) => {
      const p = spawn(native(), ["-modules", modules.pathname, "-root", dir, "Run", "Resources:$.Apps.!Edit"], { cwd: dir, stdio: "ignore",
        env: { ...process.env, RISCOS_SCREEN_NOWAIT: "1", RISCOS_WIMP: "record", RISCOS_TASKS_DIR: tasks, RISCOS_SCRAP: join(dir, "scrap"),
          RISCOS_WIMP_LOG: join(dir, `${who}.log`), RISCOS_WIMP_SCRIPT: join(dir, `${who}.script`) } });
      p.on("exit", done);
    });
    const a = start("a");
    await new Promise((r) => setTimeout(r, 300));
    expect(await Promise.all([a, start("b")])).toEqual([0, 0]);
    const la = readFileSync(join(dir, "a.log"), "utf8"), lb = readFileSync(join(dir, "b.log"), "utf8");
    expect(la).toContain("Wimp_SendMessage User_Message action &1 to &200201");
    expect(lb).toContain("Wimp_Poll -> User_Message action &1");
    expect(la).toMatch(/Wimp_TransferBlock &1010001 &[0-9A-F]+ -> &2010001 &[0-9A-F]+, 13 bytes/);
    expect(la + lb).not.toContain("came back");
    expect(readFileSync(join(dir, "Received,fff"), "utf8")).toBe("From task one");
    // (Each task's socket gone with it; the session's record of what its tasks set stays, as the session's.)
    expect(readdirSync(tasks).filter((n) => n !== "shared")).toEqual([]);
  }, 60_000);

  // Variables and modules are the machine's on RISC OS; here each task is a process. Two modules assembled by BASIC: a
  // task starts an Obey file as a task that sets a variable and loads one (the starter then has both), and a module's
  // command that starts its own task as RISC OS's idiom has it (its code becomes a task for a moment to start the command
  // again in a new task, then ends): the new process is that task, not one more. And an application's !Run is the
  // desktop's, so the C library may grow its slot (Wimp_ReadSysInfo 0).
  it("shares variables and modules between a session's tasks, and runs a module's own task", () => {
    const d = join(dir, "shared");
    rmSync(d, { recursive: true, force: true });
    mkdirSync(join(d, "!T"), { recursive: true });
    writeFileSync(join(d, "p,ffb"), [
      "DIM c% 2048,b% 256", 'PROCmod("Hello","HelloShared",0):PROCmod("SharedT","Desktop_SharedT",1)', 'OSCLI "RMLoad $.SharedT"',
      'SYS "Wimp_Initialise",310,&4B534154,"Parent",0 TO ,t%', 'SYS "Wimp_StartTask","Run $.c" TO h%',
      'PRINT "child ";STR$h%;" ";FNv("Child$Var")', 'OSCLI "HelloShared"',
      'SYS "Wimp_StartTask","Desktop_SharedT" TO h%', 'PRINT "module task ";STR$(h%<>0);" ";FNv("SharedT$Ran")',
      'SYS "Wimp_CloseDown",t%,&4B534154', "END",
      'DEF FNv(n$):SYS "XOS_ReadVarVal",n$,b%,255,0,3 TO ,,l%;f%:IF f% AND 1 THEN ="unset" ELSE b%?l%=13:=$b%',
      "DEF PROCmod(t$,n$,k%):FOR s%=0 TO 2 STEP 2:P%=0:O%=c%:[OPT s%+4",
      "EQUD -k% AND start:EQUD 0:EQUD 0:EQUD 0:EQUD title:EQUD title:EQUD cmds:EQUD 0:EQUD 0:EQUD 0:EQUD 0:EQUD 0:EQUD flags",
      ".title EQUS t$+CHR$0:ALIGN:.flags EQUD 1", ".cmds EQUS n$+CHR$0:ALIGN:EQUD command:EQUD 0:EQUD 0:EQUD 0:EQUD 0",
      '.command LDR r3,kind:CMP r3,#0:MOVNE r0,#2:ADRNE r1,title:MOVNE r2,#0:SWINE "OS_Module"',
      'SWI "OS_WriteS":EQUS "hello from "+t$+CHR$10+CHR$13+CHR$0:ALIGN:MOV pc,r14',
      '.start LDR r0,[r12]:CMP r0,#0:BNE real:MVN r0,#0:STR r0,[r12]',
      'MOV r0,#300:ADD r0,r0,#10:LDR r1,task:ADR r2,title:MOV r3,#0:SWI "Wimp_Initialise":MOV r4,r1',
      'ADR r0,cmds:SWI "Wimp_StartTask":MOV r0,r4:LDR r1,task:SWI "Wimp_CloseDown":SWI "OS_Exit"',
      '.real MOV r0,#300:ADD r0,r0,#10:LDR r1,task:ADR r2,title:MOV r3,#0:SWI "Wimp_Initialise"',
      'ADR r0,var:ADR r1,yes:MOV r2,#3:MOV r3,#0:MOV r4,#0:SWI "OS_SetVarVal"',
      'MOV r0,#1:ADR r1,blk:SWI "Wimp_Poll":SWI "OS_Exit"',
      '.kind EQUD k%:.task EQUS "TASK":.var EQUS "SharedT$Ran"+CHR$0:.yes EQUS "yes"+CHR$0:ALIGN',
      '.blk EQUS STRING$(255,"x"):EQUS "xxxx"', "]:NEXT",
      'SYS "OS_File",10,"$."+t$,&FFA,,c%,c%+P%', "ENDPROC", "",
    ].join("\n"));
    writeFileSync(join(d, "c,feb"), "Set Child$Var set by the child\nRMLoad $.Hello\n");
    writeFileSync(join(d, "!T", "!Run,feb"), "BASIC -quit <Obey$Dir>.r\n");
    writeFileSync(join(d, "!T", "r,ffb"), '10 SYS "Wimp_ReadSysInfo",0 TO n%:PRINT "desktop ";STR$n%\n');
    const r = runNative(d, ["BASIC", "-quit", "$.p"], { RISCOS_WIMP: "record", RISCOS_TASKS_DIR: join(d, "tasks") });
    expect(r.stderr).toBe("");
    expect(r.stdout.replace(/Program renumbered\n/, "")).toBe("child 0 set by the child\nhello from Hello\nmodule task -1 yes\n");
    expect(runNative(d, ["-run", join(d, "!T", "!Run,feb")]).stdout).toBe("desktop 1\n");
    expect(runNative(d, ["BASIC", "-quit", "$.!T.r"]).stdout).toBe("desktop 0\n");
  }, 60_000);

  // The run action of the image's !Boot for Draw files: a ROM application named as the application, its !Boot run first.
  it.skipIf(!existsSync(new URL("!Draw,ffa", modules)))("opens a Draw file with the ROM's !Draw, named as the application", () => {
    writeFileSync(join(dir, "pic,aff"), "Draw not really a drawing");
    writeFileSync(join(dir, "open.script"), ["null", "null", "quit", ""].join("\n"));
    const log = join(dir, "open.log");
    const r = runNative(dir, ["-open", "Resources:Apps.!Draw", join(dir, "pic,aff")], { RISCOS_WIMP: "screen", RISCOS_WIMP_LOG: log, RISCOS_WIMP_SCRIPT: join(dir, "open.script") });
    expect(r.status).toBe(0);
    expect(readFileSync(log, "utf8")).toContain('Wimp_Initialise version 300, "Draw"');
  }, 60_000);

  // RISC OS 5's !Draw and !Paint on the single-screen Wimp: a line drawn and saved; a new sprite made and painted.
  it.skipIf(!existsSync(new URL("!Draw,ffa", modules)) || !existsSync(new URL("!Paint,ffa", modules)))("runs the ROM's !Draw and !Paint to their basic use", () => {
    writeFileSync(join(dir, "draw.script"), ["null", "raw 1980 66 4", "null", "raw 66 870 4", "raw 300 800 4", "raw 600 600 4", "raw 800 750 4",
      "raw 800 750 4", "null", "key 0x183", "key 0x15", 'text "$.DrawOut"', "key 13", "null", ""].join("\n"));
    // (Then a stroke with the button held: Paint follows the pointer on null events and sets a pixel at each place.)
    writeFileSync(join(dir, "paint.script"), ["null", "raw 1980 66 4", "null", "raw 1112 344 4", "null", "raw 200 300 4", "raw 210 300 4", "null",
      "down 200 600 4", "null", "null", "move 260 600 4", "null", "null", "move 330 620 4", "null", "null", "up 330 620 4", "null", ""].join("\n"));
    const run = (app: string) => runNative(dir, ["Run", `Resources:$.Apps.!${app}`], { RISCOS_WIMP: "screen",
      RISCOS_WIMP_LOG: join(dir, `${app}.log`), RISCOS_WIMP_SCRIPT: join(dir, `${app.toLowerCase()}.script`) });
    expect(run("Draw").status).toBe(0);
    const draw = readFileSync(join(dir, "DrawOut,aff"));
    expect(draw.subarray(0, 4).toString()).toBe("Draw");
    expect(draw.length).toBeGreaterThan(100);
    expect(run("Paint").status).toBe(0);
    const paint = readFileSync(join(dir, "Paint.log"), "utf8");
    expect(paint).toContain('Wimp_CreateWindow &F00501: title ""newsprite" Colours"');
    expect(paint.match(/Wimp_Poll -> Mouse_Click 2[01]0,300 buttons 4 window &F00401 icon -1/g)).toHaveLength(2);
    expect(paint).toContain("Wimp_Poll -> Mouse_Click 200,600 buttons 64 window &F00401 icon -1");
    expect(paint).toMatch(/Wimp_ForceRedraw &F00401 200,-80,202,-78\n[^]*Wimp_ForceRedraw &F00401 270,-60,272,-58\n/);
    // (Wimp_Extend 11 answered: Paint puts its colour panel where the sprite window's bottom left furniture is.)
    expect(paint).toContain('Wimp_CreateWindow &F00701: title "colpnl", visible 58,124,134,162');
  }, 60_000);
});

const ready = existsSync(program) && existsSync(new URL("Index", modules));
describe.skipIf(!ready)("riscos on the whole stack", () => {
  let s: Stack;

  async function put(path: string, text: string | Uint8Array, mode = 0o644): Promise<void> {
    const f = await s.root.openAtAsync(path, FsOpenFlags.write | FsOpenFlags.create | FsOpenFlags.truncate, mode);
    if (!f.ok) throw new Error(f.error);
    await f.value.writeAsync(typeof text === "string" ? new TextEncoder().encode(text) : text);
    await f.value.dropAsync();
  }
  async function get(path: string): Promise<Uint8Array> {
    const f = await s.root.openAtAsync(path, FsOpenFlags.read, 0);
    if (!f.ok) throw new Error(`${path}: ${f.error}`);
    const r = await f.value.readAsync(65536);
    await f.value.dropAsync();
    if (!r.ok) throw new Error(`${path}: ${r.error}`);
    return r.value;
  }
  async function getAll(path: string): Promise<Uint8Array> {
    const f = await s.root.openAtAsync(path, FsOpenFlags.read, 0);
    if (!f.ok) throw new Error(`${path}: ${f.error}`);
    const parts: Uint8Array[] = [];
    for (;;) {
      const r = await f.value.readAsync(65536);
      if (!r.ok) throw new Error(`${path}: ${r.error}`);
      if (!r.value.length) break;
      parts.push(r.value);
    }
    await f.value.dropAsync();
    return new Uint8Array(Buffer.concat(parts));
  }

  beforeAll(async () => {
    // (Its manifest, as the image carries it beside the program: the personalities' table; turned off, what
    // the table starts is /bin/sh saying so. bash and sh, if the ports are built.)
    const files: Record<string, URL> = { "usr/bin/riscos": program, "usr/lib/personalities/riscos.json": new URL("../ports/riscos/personality.json", import.meta.url) };
    if (haveBash) Object.assign(files, { "bin/bash": bash, "bin/sh": new URL("sh", bash) });
    for (const name of readdirSync(modules)) files[`usr/systems/riscos/system/System/Modules/${name}`] = new URL(name, modules);
    if (haveTools) for (const name of ["md5,ff8", "cjpeg,ff8", "djpeg,ff8"]) files[`home/${name}`] = new URL(name, tools);
    s = await bootStack(files);
    // A program's screen otherwise stays up when it ends, until a key or its window's closing.
    await s.run("set RISCOS_SCREEN_NOWAIT 1", 30_000);
  }, 120_000);

  it("runs a BASIC program that evaluates, prints, and writes and reads a typed file", async () => {
    await put("home/prog,fff", [
      "REM evaluates, prints, writes a file and reads it back",
      "PRINT 6*7; \" \"; 2^10; \" \"; LEFT$(\"RISC OS\", 4); \" \"; INT(PI*1000)",
      "f%=OPENOUT(\"result\")",
      "PRINT#f%,\"squares\":FOR i%=1 TO 5:PRINT#f%,i%*i%:NEXT:CLOSE#f%",
      "f%=OPENIN(\"result\"):INPUT#f%,a$:PRINT a$;",
      "WHILE NOT EOF#f%:INPUT#f%,n%:PRINT \" \";n%;:ENDWHILE:PRINT:CLOSE#f%",
      "SYS \"OS_File\",18,\"result\",&FFF",
      "SYS \"OS_File\",23,\"result\" TO t%,,,,len%,,type%",
      "PRINT \"type &\";~type%;\", \";len%;\" bytes\"",
      // (The C library's exit reads the return code's limit so, as text: a number's four bytes failed every code.)
      "DIM b% 8:SYS \"OS_ReadVarVal\",\"Sys$RCLimit\",b%,8,0,0 TO ,,l%:b%?l%=13:PRINT \"limit \";$b%",
      "",
    ].join("\n"));
    const out = await s.run("/usr/bin/riscos -quit prog", 60_000);
    expect(out).toBe("Program renumbered\n        42 1024 RISC 3141\nsquares 1 4 9 16 25\ntype &FFF, 34 bytes\nlimit 256\n");
    // BASIC's OPENOUT made it as data; set to Text, its type is kept as the ,xxx suffix.
    expect(await get("home/result,fff")).toHaveLength(34);
  }, 90_000);

  it("runs BASIC VI's floating point on the interpreter's FPA", async () => {
    await put("home/fp,fff", "PRINT PI; \" \"; SQR(2); \" \"; INT(-2.5); \" \"; EXP(1); \" \"; VAL(\"1.5E3\")+1\n");
    expect(await s.run("/usr/bin/riscos BASIC64 -quit fp", 60_000)).toBe("Program renumbered\n3.14159265 1.41421356 -3 2.71828183 1501\n");
  }, 90_000);

  it.skipIf(!haveTools)("runs C programs on the SharedCLibrary: MD5, and cjpeg and djpeg there and back", async () => {
    const text = "Hello from OSSys\n".repeat(20);
    await put("home/a.txt", text);
    expect(await s.run("/usr/bin/riscos md5 a/txt", 60_000)).toBe(`MD5 (a/txt) = ${createHash("md5").update(text).digest("hex")}\n`);
    // A 16 by 8 grey ramp as a PPM, to JPEG and back.
    const ppm = new Uint8Array([...new TextEncoder().encode("P6 16 8 255\n"), ...Array.from({ length: 16 * 8 * 3 }, (_, i) => (Math.floor(i / 3) % 16) * 16)]);
    await put("home/ramp.ppm", ppm);
    expect(await s.run("/usr/bin/riscos cjpeg -quality 90 -outfile ramp/jpg ramp/ppm", 60_000)).toBe("");
    expect(await s.run("/usr/bin/riscos djpeg -outfile back/ppm ramp/jpg", 60_000)).toBe("");
    const back = await get("home/back.ppm");
    expect(new TextDecoder().decode(back.subarray(0, 12))).toBe("P6\n16 8\n255\n");
    expect(back.length).toBe(12 + 16 * 8 * 3);
  }, 90_000);

  for (const [name, { sum, text }] of Object.entries(PICTURES)) {
    it(`draws a picture into the screen's framebuffer: ${name}`, async () => {
      // (It ends with a line printed: the console waits for its prompt on a line of its own.)
      await put(`home/${name}pic,fff`, [...text, 'PRINT "drawn"'].join("\n") + "\n");
      expect(await s.run(`/usr/bin/riscos -quit ${name}pic`, 90_000)).toMatch(/drawn\n$/);
      expect(sha256(await getAll(`home/${name},ff9`))).toBe(sum);
    }, 120_000);
  }

  // The ARM translator (src/jit.c): the same pictures with it turned off, and translating each block of the ROM's
  // range the first time it is entered rather than once hot.
  it("draws the same pictures with the ARM translator off, and translating every block at once", async () => {
    for (const env of [["RISCOS_JIT", "0"], ["RISCOS_JIT_HOT", "1"]]) {
      await s.run(`set ${env[0]} ${env[1]}`, 30_000);
      try {
        for (const [name, { sum, text }] of Object.entries(PICTURES)) {
          await put(`home/${name}pic,fff`, [...text, 'PRINT "drawn"'].join("\n") + "\n");
          expect(await s.run(`/usr/bin/riscos -quit ${name}pic`, 90_000)).toMatch(/drawn\n$/);
          expect([env.join("="), name, sha256(await getAll(`home/${name},ff9`))]).toEqual([env.join("="), name, sum]);
        }
      } finally {
        await s.run(`set ${env[0]} ""`, 30_000);
      }
    }
  }, 240_000);

  // OS_BGet's read-ahead (files.c): bytes read ahead are not used once the file changes, through either handle; the
  // pointer moved either way; the extent cut; the end of the file with the carry set, as before.
  it("reads a file byte by byte through a buffer that follows writes, pointers, extents and the end", async () => {
    await put("home/rb,fff", [
      'f%=OPENOUT("rbfile"):FOR i%=0 TO 70099:BPUT#f%,i% AND 255:NEXT:CLOSE#f%',
      'f%=OPENUP("rbfile"):g%=OPENIN("rbfile")',
      "a%=BGET#g%:PTR#f%=1:BPUT#f%,200:b%=BGET#g%",
      "PTR#g%=70000:c%=BGET#g%:PTR#f%=70001:BPUT#f%,7:d%=BGET#g%",
      "PTR#f%=10:BPUT#f%,9:PTR#f%=10:x%=BGET#f%:PTR#g%=5:y%=BGET#g%",
      "EXT#f%=50000:PTR#g%=49999:e%=BGET#g%",
      'SYS "OS_BGet",,g% TO r%;fl%',
      'PRINT a%;" ";b%;" ";c%;" ";d%;" ";x%;" ";y%;" ";e%;" ";r%;" ";fl% AND 2;" ";EOF#g%',
      "CLOSE#f%:CLOSE#g%",
      "",
    ].join("\n"));
    expect(await s.run("/usr/bin/riscos -quit rb", 60_000)).toMatch(/0 200 112 7 9 5 79 -1 2 -1\n$/);
  }, 90_000);

  // Applications' own code translated (stage 2): code BASIC's assembler writes again and again over code already
  // translated, and code that stores over its own next instruction, which must run what it wrote; translated at once,
  // and at the usual threshold.
  it("runs code assembled again over translated code, and code that writes its own next instruction", async () => {
    await put("home/asm,fff", [
      "DIM code% 512:bad%=0",
      "FOR pass%=1 TO 60",
      "  FOR opt%=0 TO 2 STEP 2",
      "    P%=code%",
      "    [OPT opt%",
      "    MOV R1,#0",
      "    .loop ADD R1,R1,#(pass% AND 255)",
      "    SUBS R0,R0,#1",
      "    BNE loop",
      "    MOV R0,R1",
      "    MOV PC,R14",
      "    .sm ADR R2,patch",
      "    LDR R3,newins",
      "    STR R3,[R2]",
      "    .patch MOV R0,#1",
      "    MOV PC,R14",
      "    .newins MOV R0,#2",
      "    ]",
      "  NEXT",
      "  A%=1000:r%=USR(code%):IF r%<>1000*pass% THEN bad%+=1",
      "  FOR i%=1 TO 20:patch!0=&E3A00001:r%=USR(sm):IF r%<>2 THEN bad%+=1",
      "  NEXT",
      "NEXT",
      'PRINT "asm done ";bad%',
      "",
    ].join("\n"));
    for (const hot of ["1", ""]) {
      await s.run(`set RISCOS_JIT_HOT ${hot || '""'}`, 30_000);
      expect(await s.run("/usr/bin/riscos -quit asm", 90_000)).toMatch(/asm done 0\n$/);
    }
  }, 200_000);

  // The interpreter's instruction tests built for OSSys with every block translated at once wherever it is, and each
  // block run both ways, the translator's and the interpreter's, and compared (-DJIT_CHECK); then random short blocks,
  // in the 32-bit user mode and in the 26-bit user and SVC modes (with R15 read with the PSR, MOVS pc, LDM ^, TEQP).
  const cc = new URL("toolchains/musl/ossys-cc", root);
  it.skipIf(!existsSync(new URL(".cache/sysroot", root)))("runs the instruction tests and random blocks translated, each block compared with the interpreter", async () => {
    const dir = mkdtempSync(join(tmpdir(), "armtest-jit-"));
    try {
      const src = new URL("../ports/riscos/src/", import.meta.url);
      const exe = join(dir, "armtest.wasm");
      const r = spawnSync(cc.pathname, ["-O1", "-ossys-sjlj", "-ossys-jit", "-Wall", "-DARMTEST_JIT", "-DJIT_CHECK", `-I${new URL("packages/c/include", root).pathname}`, "-o", exe,
        new URL("armtest.c", import.meta.url).pathname, ...["arm.c", "fpa.c", "jit.c"].map((f) => new URL(f, src).pathname), "-lm"], { encoding: "utf8" });
      expect(r.stderr).toBe("");
      await put("home/armtest", readFileSync(exe), 0o755);
      expect(await s.run("/home/armtest random 3000", 120_000)).toMatch(/^translator: \d+ blocks run both ways \(\d+ wrote their own code\)\nall 50 passed\n$/);
    } finally {
      rmSync(dir, { recursive: true, force: true });
    }
  }, 180_000);

  it("starts a file the personalities' table recognises, from the prompt and from bash; not while RISC OS is turned off", async () => {
    await put("home/hi,ffb", 'PRINT "hi from the table"\n', 0o755);
    expect(await s.run("/home/hi,ffb", 60_000)).toMatch(/hi from the table\n$/);
    if (haveBash) expect(await s.run("/bin/bash -c /home/hi,ffb", 60_000)).toMatch(/hi from the table\n$/);
    if (!haveBash) return;
    const off = "RISC OS programs are turned off (Configure ▸ System ▸ Personalities)";
    s.host.display.options = [["personalities.off", "riscos"]];
    try {
      expect(await s.run("/home/hi,ffb", 30_000)).toBe(`/home/hi,ffb: ${off}\nReturn code 126\n`);
      expect(await s.run("/bin/bash -c /home/hi,ffb", 30_000)).toBe(`/home/hi,ffb: ${off}\nReturn code 126\n`);
      // And named: an application's run action starts riscos so.
      expect(await s.run("/usr/bin/riscos -quit prog", 30_000)).toBe(`riscos: ${off}\nReturn code 126\n`);
    } finally { s.host.display.options = []; }
  }, 90_000);

  it("runs held to its manifest's reach: /home and its own files, not the rest", async () => {
    await put("home/mine", "x");
    await put("home/reach,fff", [
      'f%=OPENIN("$.mine"):PRINT "home ";(f%<>0):CLOSE#f%',
      // (Its manifest is there, outside the reach, neither read nor written; its modules are there to read. What it
      // writes in its own tree is kept in a shadow beside its choices.)
      'f%=OPENIN("Unix:/usr/lib/personalities/riscos.json"):PRINT "elsewhere ";f%',
      'f%=OPENIN("Unix:/usr/systems/riscos/system/System/Modules/Index"):PRINT "modules ";(f%<>0):CLOSE#f%',
      'ON ERROR PRINT "refused: ";REPORT$:END',
      'f%=OPENOUT("Unix:/usr/lib/personalities/new"):PRINT "wrote ";f%',
      "",
    ].join("\n"));
    const out = await s.run("/usr/bin/riscos -quit reach", 60_000);
    expect(out).toMatch(/home -1\nelsewhere 0\nmodules -1\nrefused: /);
    expect(out).not.toContain("wrote");
  }, 90_000);

  it("does without /usr/systems/riscos it cannot read, as without modules: its own *commands, and says why", async () => {
    // (To one outside the group riscos the directory is not there at all; one it cannot read is the same to riscos.)
    expect(await s.root.setModeAtAsync("usr/systems/riscos", 0)).toMatchObject({ ok: true });
    try {
      expect(await s.run("/usr/bin/riscos Echo still here", 30_000)).toMatch(/(?:system files .* are not available to this user|modules and fonts are not installed)[^]*still here\n$/);
    } finally {
      await s.root.setModeAtAsync("usr/systems/riscos", 0o755);
    }
  }, 60_000);

  it("reports a RISC OS error and its return code", async () => {
    expect(await s.run("/usr/bin/riscos Error 123 Something went wrong", 30_000)).toBe("Something went wrong\nReturn code 1\n");
  }, 60_000);

  it.skipIf(!existsSync(new URL("!Edit,ffa", modules)))("runs the ROM's !Edit on the single-screen Wimp, and saves", async () => {
    await put("home/ed.script", ["null", "raw 1980 66 4", "raw 600 800 4", 'text "Typed on the stack"', "key 0x183", "key 0x15",
      'text "@.EditOut"', "key 13", "null", ""].join("\n"));
    const env = { RISCOS_WIMP: "screen", RISCOS_WIMP_SCRIPT: "/home/ed.script", RISCOS_WIMP_LOG: "/home/ed.log" };
    for (const [k, v] of Object.entries(env)) await s.run(`set ${k} ${v}`, 30_000);
    try {
      await s.run("/usr/bin/riscos Run Resources:$.Apps.!Edit", 60_000);
    } finally {
      for (const k of Object.keys(env)) await s.run(`set ${k} ""`, 30_000);
    }
    expect(new TextDecoder().decode(await getAll("home/ed.log"))).toContain("(the single-screen Wimp: 1024x768, on)");
    expect(new TextDecoder().decode(await get("home/EditOut,fff"))).toBe("Typed on the stack");
  }, 90_000);
});
