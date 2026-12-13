// The RISC OS add-on (ports/riscos/tools/addon.ts, ports/riscos/src/addon.c): the archive is built from .cache/riscos the same
// way each time; riscos, built natively with its hash, fetches it at the first start over a loopback HTTP server,
// unpacks it and runs BASIC from it, and refuses an archive that is not the one it was built for. Skipped without
// gcc, the fetched modules, or the licence texts (RISC OS Open's source tree in .cache/riscos/dl).
import { spawn, spawnSync } from "node:child_process";
import { existsSync, mkdtempSync, readdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { createServer } from "node:http";
import type { AddressInfo } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { afterAll, beforeAll, describe, expect, it } from "vitest";
import { root } from "@ossys/test-kit";
import { buildAddon } from "../ports/riscos/tools/addon.ts";

const cache = new URL(".cache/riscos/", root).pathname;
const haveGcc = spawnSync("gcc", ["--version"]).status === 0;
const haveCurl = spawnSync("curl", ["--version"]).status === 0;
const haveLicences = existsSync(join(cache, "dl/src")) || existsSync(join(cache, "dl/src-iomd-dev.tar.bz2")) || existsSync(join(cache, "dl/LICENSE-2.0.txt"));
const ready = haveGcc && haveCurl && haveLicences && existsSync(join(cache, "System/Modules/Index"));

const run = (exe: string, cwd: string, env: Record<string, string>): Promise<{ status: number | null; stdout: string; stderr: string }> =>
  new Promise((done) => {
    const p = spawn(exe, ["-root", cwd, "-quit", "p"], { cwd, env: { ...process.env, RISCOS_MODULES: "", RISCOS_SCREEN_NOWAIT: "1", ...env } });
    let stdout = "", stderr = "";
    p.stdout.on("data", (d: Buffer) => (stdout += d.toString()));
    p.stderr.on("data", (d: Buffer) => (stderr += d.toString()));
    p.stdin.end();
    p.on("close", (status) => done({ status, stdout, stderr }));
  });

describe.skipIf(!ready)("the RISC OS add-on", () => {
  let dir = "", exe = "", archive = "";
  const server = createServer((req, res) => {
    const body = readFileSync(req.url === "/bad.tar" ? join(dir, "bad.tar") : archive);
    res.writeHead(200, { "content-type": "application/x-tar" }).end(body);
  });
  let base = "";

  beforeAll(async () => {
    dir = mkdtempSync(join(tmpdir(), "riscos-addon-"));
    const a = await buildAddon(cache, join(dir, "out"));
    const again = await buildAddon(cache, join(dir, "again"));
    expect(again.sha256).toBe(a.sha256); // reproducible
    archive = a.file;
    const bad = readFileSync(archive); bad.writeUInt8(bad.readUInt8(bad.length - 2000) ^ 1, bad.length - 2000);
    writeFileSync(join(dir, "bad.tar"), bad);
    const src = new URL("../ports/riscos/src/", import.meta.url).pathname;
    const files = readdirSync(src).filter((f) => f.endsWith(".c")).map((f) => join(src, f));
    exe = join(dir, "riscos");
    const cc = spawnSync("gcc", ["-O1", `-DRISCOS_ADDON_SHA256="${a.sha256}"`, "-o", exe, ...files, "-lm"], { encoding: "utf8" });
    if (cc.status !== 0) throw new Error(cc.stderr);
    await new Promise<void>((ok) => server.listen(0, "127.0.0.1", ok));
    base = `http://127.0.0.1:${(server.address() as AddressInfo).port}`;
  }, 180_000);
  afterAll(() => {
    server.close();
    if (dir) rmSync(dir, { recursive: true, force: true });
  });

  it("is fetched at the first start, checked, unpacked, and BASIC runs from it", async () => {
    const root = mkdtempSync(join(dir, "ok-"));
    writeFileSync(join(root, "p,fff"), "PRINT 6*7\n");
    const env = { RISCOS_ADDON_DIR: join(root, "!Boot/Resources/emulators/RISCOS"), RISCOS_ADDON_URL: `${base}/addon.tar` };
    const first = await run(exe, root, env);
    expect(first.stderr).toContain("the RISC OS add-on is installed");
    expect(first.stdout).toMatch(/ 42\n$/);
    for (const f of ["LICENCE", "Licences/Apache-2.0", "Manifest.json", "System/Modules/Index", "System/Modules/BASIC,ffa"]) expect(existsSync(join(env.RISCOS_ADDON_DIR, f))).toBe(true);
    const second = await run(exe, root, env); // now installed: nothing is fetched
    expect(second.stderr).toBe("");
    expect(second.stdout).toMatch(/ 42\n$/);
  }, 120_000);

  it("refuses an archive that is not the one it was built for, and with no address fetches nothing and says why", async () => {
    const root = mkdtempSync(join(dir, "bad-"));
    writeFileSync(join(root, "p,fff"), "PRINT 6*7\n");
    const env = { RISCOS_ADDON_DIR: join(root, "addon"), RISCOS_ADDON_URL: `${base}/bad.tar` };
    const r = await run(exe, root, env);
    expect(r.stderr).toMatch(/is not the add-on this riscos expects .*: refused/);
    expect(r.status).toBe(1);
    expect(existsSync(env.RISCOS_ADDON_DIR)).toBe(false);
    expect(readdirSync(root)).toEqual(["p,fff"]); // nothing left behind
    const none = await run(exe, root, { RISCOS_ADDON_DIR: join(root, "addon") });
    // (With no address, nothing is fetched: the system files are for the group riscos, in the image.)
    expect(none.stderr).toContain("RISC OS's system files (RISC OS 5's modules and fonts) are not available to this user");
    expect(none.stderr).not.toContain("fetching");
  }, 60_000);
});
