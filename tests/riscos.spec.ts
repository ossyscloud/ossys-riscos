import { expect, test, type Page } from "@playwright/test";
import { boot, item, openTerminal, sh, typeCommand, viewer as viewerOf } from "@ossys/test-kit/e2e";

// The RISC OS personality (ports/riscos): RISC OS 5's BBC BASIC at the console, typed to as in a Terminal, and the
// interpreter's speed on a BASIC loop (RISCOS_STATS prints the instructions run). Needs an image built with the
// modules (node components/ossys-riscos/ports/riscos/tools/fetch.ts, then OSSYS_RISCOS_MODULES=1 pnpm image); skipped
// without them. Moved from the base's tests/e2e with the component.

const consoleText = (page: Page) => page.locator("#console-text");

async function waitFor(page: Page, before: number, ending: RegExp, timeout = 60_000): Promise<string> {
  let shown = "";
  await expect(async () => {
    shown = ((await consoleText(page).textContent()) ?? "").slice(before);
    expect(shown).toMatch(ending);
  }).toPass({ timeout });
  return shown;
}

async function type(page: Page, line: string, ending: RegExp, timeout?: number): Promise<string> {
  const before = ((await consoleText(page).textContent()) ?? "").length;
  await page.keyboard.type(line);
  await page.keyboard.press("Enter");
  return waitFor(page, before, ending, timeout);
}

test("BBC BASIC runs at the console, and how fast", async ({ page, browserName }) => {
  await page.goto("/?safe");
  await expect(page.locator("body")).toHaveAttribute("data-boot", "ok", { timeout: 30_000 });
  await expect(consoleText(page)).toHaveText(/\*$/);
  await page.locator("#console").click();
  const probe = await type(page, "/usr/bin/riscos Echo ready <Sys$Year>", /\n\*$/);
  test.skip(!/ready \d{4}/.test(probe), `riscos is not in this image: ${probe}`);

  await type(page, "set RISCOS_STATS 1", /\n\*$/);
  const banner = await type(page, "/usr/bin/riscos BASIC", /\n>$|\n\*$/);
  test.skip(!banner.includes("BBC BASIC"), "the RISC OS modules are not in this image");
  expect(banner).toMatch(/ARM BBC BASIC V .*\n\nStarting with \d+ bytes free\n\n>$/);
  expect(await type(page, "PRINT 6*7;\" \";PI", />$/)).toMatch(/^PRINT 6\*7;" ";PI\n {8}42 3\.14159265\n>$/);
  // Line editing: Delete takes back what was typed.
  await page.keyboard.type("PRINT 1+1X");
  await page.keyboard.press("Backspace");
  await page.keyboard.press("Enter");
  await waitFor(page, 0, /PRINT 1\+1\n {9}2\n>$/);
  const bench = await type(page, "T%=TIME:S%=0:FOR I%=1 TO 300000:S%=S%+I% MOD 7:NEXT:X=0:FOR I%=1 TO 50000:X=X+SQR(I%):NEXT:PRINT S%;\" \";(TIME-T%)/100", /\n>$/, 120_000);
  expect(bench).toMatch(/\n +899998 [\d.]+\n>$/);
  const stats = await type(page, "QUIT", /\n\*$/);
  const m = /\[riscos\] (\d+) instructions in ([\d.]+) s: ([\d.]+) million a second/.exec(stats);
  expect(m).not.toBeNull();
  console.log(`riscos in ${browserName}: BASIC loop ${bench.trim().split("\n").at(-2)} s; whole session ${m![1]} instructions, ${m![2]} s, ${m![3]} million a second`);
});

// Sound: BASIC's SOUND, filled by SoundChannels at our level 0's interrupts and played through OSSys's Audio module as
// a stream at 20833 Hz (48 microseconds), measured by the page's tap on its output (window.__ossysAudio). A browser
// that cannot run an audio context headlessly (Firefox here: no sound server) is skipped, as the base's audio test is.
test("BASIC's SOUND is played through the Audio module at its pitch", async ({ page }, info) => {
  await page.goto("/?safe");
  await expect(page.locator("body")).toHaveAttribute("data-boot", "ok", { timeout: 30_000 });
  await expect(consoleText(page)).toHaveText(/\*$/);
  await page.locator("#console").click();
  const banner = await type(page, "/usr/bin/riscos BASIC", /\n>$|\n\*$/);
  test.skip(!banner.includes("BBC BASIC"), "riscos or the RISC OS modules are not in this image");
  await page.keyboard.type("VOICES 1:SOUND 1,-15,89,60");
  await page.keyboard.press("Enter");
  type Probe = { state(): string; streams(): { rate: number; framesTaken: number }[]; measure(): { peak: number; hz: number } };
  const probe = <T>(fn: (a: Probe) => T): Promise<T> => page.evaluate(`(${fn.toString()})(window.__ossysAudio)`) as Promise<T>;
  await expect.poll(() => probe((a) => a.streams().length), { timeout: 20_000 }).toBeGreaterThan(0);
  const state = await probe((a) => a.state());
  test.skip(state !== "running", `${info.project.name} did not start an AudioContext headlessly (state "${state}")`);
  expect((await probe((a) => a.streams()))[0]!.rate).toBe(20833);
  let best = { peak: 0, hz: 0 };
  for (const until = Date.now() + 2000; Date.now() < until; await page.waitForTimeout(100)) {
    const m = await probe((a) => a.measure());
    if (m.peak > best.peak) best = m;
  }
  expect(best.peak).toBeGreaterThan(0.1);
  expect(Math.abs(best.hz - 440)).toBeLessThan(25);
  await type(page, "QUIT", /\n\*$/);
});

// A drawing program's screen is a window of its own on the desktop: BASIC fills it, and it stays up when the program
// ends, until a key is pressed in it. The program, gfx,ffb, is run from a viewer by its RISC OS type.
test("a BASIC program's screen is a window on the desktop", async ({ page }) => {
  test.setTimeout(120_000);
  await page.goto("/");
  await expect(page.locator("body")).toHaveAttribute("data-view", "desktop", { timeout: 30_000 });
  const windows = page.locator(".window");
  const before = await windows.count();
  await page.locator('#iconbar .icon[data-icon-name="Terminal"]').click();
  const term = windows.nth(before);
  const text = term.locator(".window-text");
  await expect(text).toHaveText(/\$ $/, { timeout: 20_000 });
  const probe = await typeCommand(page, text, "test -f /usr/systems/riscos/system/System/Modules/Index && echo modules-yes || echo modules-no");
  test.skip(!/odules-yes\s*$/.test(probe), "the RISC OS modules are not in this image");
  // (A BASIC program, gfx,ffb, run from a viewer by its RISC OS type: the Filer has riscos run it.)
  await typeCommand(page, text, "mkdir -p /home/r4b && printf 'MODE 28\\nGCOL 128+3:CLG\\nGCOL 15:CIRCLE FILL 640,480,200\\n' > /home/r4b/gfx,ffb && filer open /home/r4b");
  const viewer = page.locator('.window[data-kind="icons"][data-help="/home/r4b"]');
  // (A viewer shows the name without its ",ffb": the sprite shows the type.)
  await viewer.getByRole("button", { name: "gfx", exact: true }).dblclick({ timeout: 20_000 });
  const screen = page.locator('.window[data-kind="canvas"]');
  await expect(screen).toBeVisible({ timeout: 60_000 });
  const canvas = screen.locator("canvas");
  const pixel = (x: number, y: number) => canvas.evaluate((c, at) => [...(c as HTMLCanvasElement).getContext("2d")!.getImageData(at.x, at.y, 1, 1).data.slice(0, 3)].join(","), { x, y });
  // MODE 28 is 640 by 480 pixels, shown at that size: red all round (GCOL 3, the background's tint 0), the yellow
  // circle in the middle (GCOL 15 with the foreground's tint, 3 after MODE, as on RISC OS).
  await expect.poll(() => canvas.evaluate((c) => `${(c as HTMLCanvasElement).width}x${(c as HTMLCanvasElement).height}`)).toBe("640x480");
  await expect.poll(() => pixel(5, 5), { timeout: 30_000 }).toBe("204,0,0");
  expect(await pixel(320, 240)).toBe("255,255,51");
  await expect(screen.locator(".title")).toContainText("finished");
  await canvas.click();
  await page.keyboard.press("Space");
  await expect(screen).toHaveCount(0, { timeout: 20_000 });
});

// A RISC OS application in a viewer, made here: its !Boot,feb and !Sprites,ff9 read for the Filer by the
// personality, so it shows its own sprite (a 2 by 2 PNG converted from the sprite file) and a file of the type its
// !Boot claims shows that type's sprite, under its name without ",123"; a double-click on the file runs the
// application's !Run,feb with it (riscos -open), and one on the application runs its !Run,feb alone. It is
// called !Help, and OSSys's own !Help keeps its icon (RISC OS's sprites are pooled under their own prefix, riscos_).
test("a RISC OS application in a viewer: its own sprites, its file type, and its !Run,feb", async ({ page }) => {
  test.setTimeout(120_000);
  await page.goto("/");
  await expect(page.locator("body")).toHaveAttribute("data-view", "desktop", { timeout: 30_000 });
  const windows = page.locator(".window");
  const before = await windows.count();
  await page.locator('#iconbar .icon[data-icon-name="Terminal"]').click();
  const term = windows.nth(before);
  const text = term.locator(".window-text");
  await expect(text).toHaveText(/\$ $/, { timeout: 20_000 });
  const probe = await typeCommand(page, text, "test -f /usr/systems/riscos/system/System/Modules/Index && echo modules-yes || echo modules-no");
  test.skip(!/odules-yes\s*$/.test(probe), "the RISC OS modules are not in this image");
  const make = [
    "import struct,os", "a='/home/r4c/!Help/'", "os.makedirs(a,exist_ok=True)",
    "s=lambda n,w,px:struct.pack('<I',44+4*len(px))+n.ljust(12,b'\\0')+struct.pack('<7I',w-1,len(px)//w-1,0,31,44,44,(6<<27)|(90<<14)|(90<<1)|1)+struct.pack('<%dI'%len(px),*px)",
    "b=s(b'!help',2,[255,255,255,255])+s(b'file_123',1,[0xff0000])",
    "open(a+'!Sprites,ff9','wb').write(struct.pack('<3I',2,16,16+len(b))+b)",
    "open(a+'!Boot,feb','w').write('Set R4c$Dir <Obey$Dir>\\nIconSprites <R4c$Dir>.!Sprites\\nSet Alias$@RunType_123 Run <R4c$Dir>.!Run %%*0\\n')",
    "open(a+'!Run,feb','w').write('Set R4c$Dir <Obey$Dir>\\nRun <R4c$Dir>.!RunImage %*0\\n')",
    "open(a+'!RunImage,ffb','w').write('10 SYS \"OS_GetEnv\" TO a$\\n20 F%=OPENOUT(\"$.r4c-ran\"):BPUT#F%,a$:CLOSE#F%\\n')",
    "open('/home/r4c/doc,123','w').write('a document')",
  ].join(";");
  // (In the shell's double quotes: \" and \$ as themselves, and ! written as Python's \x21, past bash's history.)
  await typeCommand(page, text, `rm -rf /home/r4c /home/r4c-ran; python -c "${make.replace(/"/g, '\\"').replace(/\$/g, "\\$").replace(/!/g, "\\x21")}" && filer open /home/r4c`);
  const viewer = page.locator('.window[data-kind="icons"][data-help="/home/r4c"]');
  const app = viewer.locator(".item", { hasText: "!Help" }), doc = viewer.getByRole("button", { name: "doc", exact: true });
  const width = (item: typeof app) => item.locator("img").evaluate((img) => (img as HTMLImageElement).naturalWidth);
  await expect.poll(() => width(app), { timeout: 30_000 }).toBe(2);
  await expect.poll(() => width(doc), { timeout: 10_000 }).toBe(1);
  // OSSys's own !Help, beside it, keeps its own icon.
  await term.locator(".title").click();
  await typeCommand(page, text, "filer open /apps");
  const apps = page.locator('.window[data-kind="icons"][data-help="/apps"]');
  const ours = apps.locator(".item", { hasText: "!Help" });
  await expect.poll(() => width(ours), { timeout: 20_000 }).toBeGreaterThan(2);
  expect(await ours.locator("img").getAttribute("src")).not.toBe(await app.locator("img").getAttribute("src"));
  await apps.locator(".close").click();
  await term.locator(".titlebar .back").click();
  await doc.dblclick();
  await term.locator(".title").click();
  await expect.poll(() => typeCommand(page, text, "cat /home/r4c-ran 2>&1; echo"), { timeout: 60_000 }).toMatch(/^BASIC -quit ".*!RunImage" \$\.r4c\.doc\n/);
  await typeCommand(page, text, "rm /home/r4c-ran");
  await term.locator(".titlebar .back").click();
  await app.dblclick();
  await term.locator(".title").click();
  await expect.poll(() => typeCommand(page, text, "cat /home/r4c-ran 2>&1; echo"), { timeout: 60_000 }).toMatch(/^BASIC -quit ".*!RunImage"\s*\n/);
});

// The Filer runs the personality's start-up at the desktop's start (the manifest's `start`: /usr/systems/riscos/riscos/!Boot):
// a name typed ,ae9 shows RISC OS 5's icon for the type with no application having supplied one, and the run action of
// the ROM's !Draw is there. A sprite applied after it, as a user's !Boot does, replaces it.
test("RISC OS 5's file-type sprites are there at the start, and a later sprite replaces one", async ({ page }) => {
  test.setTimeout(120_000);
  await page.goto("/");
  await expect(page.locator("body")).toHaveAttribute("data-view", "desktop", { timeout: 30_000 });
  const windows = page.locator(".window");
  const before = await windows.count();
  await page.locator('#iconbar .icon[data-icon-name="Terminal"]').click();
  const term = windows.nth(before);
  const text = term.locator(".window-text");
  await expect(text).toHaveText(/\$ $/, { timeout: 20_000 });
  const probe = await typeCommand(page, text, "test -f /usr/systems/riscos/riscos/!Boot/Sprites/riscos_file_ae9.png && echo start-yes || echo start-no");
  test.skip(!/start-yes\s*$/.test(probe), "the RISC OS modules are not in this image");
  await typeCommand(page, text, "rm -rf /home/r5s /tmp/r5s; mkdir -p /home/r5s /tmp/r5s; echo x >/home/r5s/a,ae9; echo x >/home/r5s/b,123; filer open /home/r5s");
  const viewer = page.locator('.window[data-kind="icons"][data-help="/home/r5s"]');
  const known = viewer.getByRole("button", { name: "a", exact: true }), unknown = viewer.getByRole("button", { name: "b", exact: true });
  const src = (item: typeof known) => item.locator("img").getAttribute("src");
  await expect.poll(async () => (await src(known)) !== (await src(unknown)), { timeout: 30_000 }).toBe(true);
  await term.locator(".title").click();
  expect(await typeCommand(page, text, "filer types | grep -c 'riscos -open Resources:Apps'")).toMatch(/^2\s*$/);
  // (What a user's !Boot does, after the start: `filer sprites` of a directory with a sprite of the same name.)
  const was = await src(known);
  await typeCommand(page, text, "cp /usr/systems/riscos/riscos/!Boot/Sprites/riscos_file_bd9.png /tmp/r5s/riscos_file_ae9.png && filer sprites /tmp/r5s");
  await expect.poll(() => src(known), { timeout: 20_000 }).not.toBe(was);
});

// A double-click on a sprite file starts the ROM's !Paint on it (the type ff9 line of the start-up), which checks the area
// (OS_SpriteOp 17) and shows the file's sprites: three, in the new format's modes (8, 16 and 32 bits to a pixel).
test("a double-clicked sprite file shows its sprites in the ROM's !Paint", async ({ page }) => {
  test.setTimeout(180_000);
  await page.goto("/");
  await expect(page.locator("body")).toHaveAttribute("data-view", "desktop", { timeout: 30_000 });
  const windows = page.locator(".window");
  const before = await windows.count();
  await page.locator('#iconbar .icon[data-icon-name="Terminal"]').click();
  const term = windows.nth(before);
  const text = term.locator(".window-text");
  await expect(text).toHaveText(/\$ $/, { timeout: 20_000 });
  const probe = await typeCommand(page, text, "test -f /usr/systems/riscos/system/System/Modules/Index && echo modules-yes || echo modules-no");
  test.skip(!/odules-yes\s*$/.test(probe), "the RISC OS modules are not in this image");
  const make = [
    "import struct,os", "os.makedirs('/home/r6p',exist_ok=True)",
    "s=lambda n,t,px:struct.pack('<I',44+4*len(px))+n.ljust(12,b'\\0')+struct.pack('<7I',len(px)//8-1,7,0,31,44,44,(t<<27)|(90<<14)|(90<<1)|1)+struct.pack('<%dI'%len(px),*px)",
    "b=s(b'eight',4,[0x1c1c1c1c]*16)+s(b'sixteen',5,[0x7fff7fff]*32)+s(b'thirtytwo',6,[0xff8800]*64)",
    "open('/home/r6p/sprites,ff9','wb').write(struct.pack('<3I',3,16,16+len(b))+b)",
  ].join(";");
  await typeCommand(page, text, `rm -rf /home/r6p; python -c "${make.replace(/"/g, '\\"').replace(/\$/g, "\\$").replace(/!/g, "\\x21")}" && filer open /home/r6p`);
  const viewer = page.locator('.window[data-kind="icons"][data-help="/home/r6p"]');
  await viewer.getByRole("button", { name: "sprites", exact: true }).dblclick();
  // (Paint's sprite file window: its three names and their pictures on a light ground, no error box.)
  const file = page.locator('.window[data-kind="canvas"]').filter({ has: page.locator(".title", { hasText: /sprites$/ }) });
  await expect(file).toHaveCount(1, { timeout: 90_000 });
  const lit = () => file.locator("canvas").evaluate((c) => {
    const d = (c as HTMLCanvasElement).getContext("2d")!.getImageData(0, 0, (c as HTMLCanvasElement).width, (c as HTMLCanvasElement).height).data;
    let n = 0; for (let i = 0; i < d.length; i += 4) if (d[i]! > 150 && d[i + 1]! > 150) n++;
    return n;
  });
  await expect.poll(lit, { timeout: 60_000 }).toBeGreaterThan(5000);
  await expect(page.locator(".window .title", { hasText: "Error from Paint" })).toHaveCount(0);
});

// A Toolbox application, the ROM's !Help (Apache-2.0), in OSSys windows: the Toolbox makes its icon-bar
// icon and its menu from its Res file, Info opens the ProgInfo object's window, and Quit ends it.
test("the ROM's !Help, a Toolbox application, in OSSys windows", async ({ page }) => {
  test.setTimeout(180_000);
  await page.goto("/");
  await expect(page.locator("body")).toHaveAttribute("data-view", "desktop", { timeout: 30_000 });
  const windows = page.locator(".window");
  const before = await windows.count();
  await page.locator('#iconbar .icon[data-icon-name="Terminal"]').click();
  const term = windows.nth(before);
  const text = term.locator(".window-text");
  await expect(text).toHaveText(/\$ $/, { timeout: 20_000 });
  const probe = await typeCommand(page, text, "test -f /usr/systems/riscos/system/System/Modules/Index && echo modules-yes || echo modules-no");
  test.skip(!/odules-yes\s*$/.test(probe), "the RISC OS modules are not in this image");
  await typeCommand(page, text, "RISCOS_WIMP_LOG=/tmp/r4c-help.log riscos Run 'Resources:$.Apps.!Help' </dev/null &");
  const icon = page.locator('#iconbar .icon[data-icon-name="Help"]').last();
  await expect(icon).toBeVisible({ timeout: 90_000 });
  await term.locator(".titlebar .back").click();
  await icon.click({ button: "right" });
  await expect(page.locator('.menu .entry[data-text="Suspend"]')).toBeVisible({ timeout: 20_000 });
  await page.locator('.menu .entry[data-text="Info"]').click();
  const info = page.locator('.window[data-kind="canvas"]').filter({ has: page.locator(".title", { hasText: "About this program" }) });
  await expect(info).toHaveCount(1, { timeout: 30_000 });
  // (Escape goes to the window with the caret: pressed before the new window has it, it went elsewhere.)
  await expect(info.getByRole("textbox")).toBeFocused({ timeout: 10_000 });
  await page.keyboard.press("Escape");
  await expect(info).toHaveCount(0, { timeout: 20_000 });
  await icon.click({ button: "right" });
  await page.locator('.menu .entry[data-text="Quit"]').click();
  await expect(icon).toHaveCount(0, { timeout: 20_000 });
  await term.locator(".title").click();
  // (The Toolbox's own event for each choice, which it sends itself as a message.)
  await term.locator(".title").click();
  expect(await typeCommand(page, text, "grep -c 'Wimp_Poll.* -> User_Message action &44EC0' /tmp/r4c-help.log")).toMatch(/^[3-9]\n/);
  // (Nothing was moved: the desktop's report of where it made the Info box, a frame late, is no move of the user's. Taken
  // for one, it queued an Open_Window_Request that opened the box again after Escape had closed it, out of the menu.)
  expect(await typeCommand(page, text, "grep -c 'the desktop moved' /tmp/r4c-help.log")).toMatch(/^0\n/);
});

// The ROM's !Edit in OSSys's own windows. Its icon on the icon bar, a click opens a text
// window with the desktop's furniture, the text typed goes in, and its menu's Save box saves to a path typed into it;
// a file dragged in from a Filer viewer arrives, closing with unsaved text asks first, the Save box's icon dragged to
// the viewer saves there, and Quit on the bar icon's menu ends it. Its menu opens where Edit puts it (64 OS
// units left of the pointer), it loses the caret when another program takes the keyboard, the clipboard goes both ways,
// and its process is named after the task.
test("the ROM's !Edit in OSSys windows: the icon bar, typing, the menu, saving, drags both ways and Quit", async ({ page }) => {
  test.setTimeout(240_000);
  await page.goto("/");
  await expect(page.locator("body")).toHaveAttribute("data-view", "desktop", { timeout: 30_000 });
  const windows = page.locator(".window");
  const before = await windows.count();
  await page.locator('#iconbar .icon[data-icon-name="Terminal"]').click();
  const term = windows.nth(before);
  const text = term.locator(".window-text");
  await expect(text).toHaveText(/\$ $/, { timeout: 20_000 });
  const probe = await typeCommand(page, text, "test -f /usr/systems/riscos/system/System/Modules/Index && echo modules-yes || echo modules-no");
  test.skip(!/odules-yes\s*$/.test(probe), "the RISC OS modules are not in this image");
  await typeCommand(page, text, "rm -f /home/r3b-* /tmp/r4b-edit.log; RISCOS_WIMP_LOG=/tmp/r4b-edit.log riscos Run 'Resources:$.Apps.!Edit' </dev/null &");
  const icon = page.locator('#iconbar .icon[data-icon-name="Edit"]');
  await expect(icon).toBeVisible({ timeout: 90_000 });
  // (The task's name is its process's first thread's, which Tasks shows.)
  expect(await typeCommand(page, text, "cat /proc/$!/comm")).toBe("Edit\n");
  await icon.click();
  const edit = page.locator('.window[data-kind="canvas"]');
  await expect(edit).toHaveCount(1, { timeout: 30_000 });
  await expect(edit.locator(".title")).toContainText("untitled");
  await edit.locator("canvas").click({ position: { x: 40, y: 20 } });
  // (The cursor keys are the Wimp's codes, &18C for Left: Edit moves its caret and types nothing for them. Ctrl-Down
  // takes it to the end again.)
  await page.keyboard.type("Typed in OSSys\nby RISCOS");
  await page.keyboard.press("ArrowLeft");
  await page.keyboard.press("ArrowLeft");
  await page.keyboard.type(" ");
  await page.keyboard.press("Control+ArrowDown");
  await expect(edit.locator(".title")).toContainText("*", { timeout: 20_000 });
  // The menu: Edit's own, as an OSSys menu, where Edit puts it; its Save entry leads to the Save box, a dialogue window.
  await edit.locator("canvas").click({ position: { x: 60, y: 40 }, button: "middle" });
  const where = (await edit.locator("canvas").boundingBox())!;
  await expect.poll(async () => Math.round((await page.locator(".menu").first().boundingBox())!.x - where.x)).toBe(60 - 32);
  await page.locator('.menu .entry[data-text="Save"]').first().click();
  await expect(edit).toHaveCount(2, { timeout: 20_000 });
  await expect(edit.nth(1).locator(".title")).toContainText("Save as");
  await page.keyboard.press("Control+U");
  await page.keyboard.type("$.r3b-edit");
  await page.keyboard.press("Enter");
  await expect(edit).toHaveCount(1, { timeout: 20_000 });
  await expect(edit.locator(".title")).toContainText("r3b-edit", { timeout: 20_000 });
  await term.locator(".title").click();
  // (Edit ends a file without a newline of its own.)
  expect(await typeCommand(page, text, "cat /home/r3b-edit*; echo")).toBe("Typed in OSSys\nby RISC OS\n");
  // A text file dragged from a viewer onto the window: Message_DataLoad, with its RISC OS name; Edit inserts it.
  await typeCommand(page, text, "printf 'dropped in\\n' > /home/r3b-drop.txt");
  await page.keyboard.type("filer open /home");
  await page.keyboard.press("Enter");
  const viewer = page.locator('.window[data-kind="icons"][data-help="/home"]');
  await expect(viewer.locator(".item", { hasText: "r3b-drop.txt" })).toBeVisible({ timeout: 20_000 });
  // (The Terminal sent behind, the viewer moved off to the right, so neither covers Edit's window.)
  await term.locator(".titlebar .back").click();
  const vt = (await viewer.locator(".title").boundingBox())!, size = page.viewportSize()!;
  await page.mouse.move(vt.x + 20, vt.y + 5);
  await page.mouse.down();
  await page.mouse.move(size.width - 300, 40, { steps: 5 });
  await page.mouse.up();
  await viewer.locator(".item", { hasText: "r3b-drop.txt" }).dragTo(edit.locator("canvas"), { targetPosition: { x: 30, y: 10 } });
  await expect(edit.locator(".title")).toContainText("*", { timeout: 20_000 });
  // What another program put on the desktop's clipboard pastes into Edit (Ctrl-V: DataRequest, answered with DataSave).
  await term.locator(".title").click();
  await typeCommand(page, text, `python -c "from ossys import wimp; wimp.set_clipboard('pasted in')"`);
  await term.locator(".titlebar .back").click();
  await edit.locator(".title").click();
  await page.keyboard.press("Control+V");
  // Closing with unsaved text: Edit's own box asks (a dialogue of its own); Escape takes it back.
  await edit.locator(".close").click();
  await expect(edit).toHaveCount(2, { timeout: 20_000 });
  await page.keyboard.press("Escape");
  await expect(edit).toHaveCount(1, { timeout: 20_000 });
  // The Save box's icon dragged to the viewer saves there, by the name in the box.
  await edit.locator("canvas").click({ position: { x: 60, y: 40 }, button: "middle" });
  await page.locator('.menu .entry[data-text="Save"]').first().click();
  const save = edit.nth(1);
  await expect(save.locator(".title")).toContainText("Save as", { timeout: 20_000 });
  await page.keyboard.press("Control+U");
  await page.keyboard.type("r3b-dragged");
  const from = (await save.locator("canvas").boundingBox())!, to = (await viewer.boundingBox())!;
  await page.mouse.move(from.x + from.width / 2, from.y + 28);
  await page.mouse.down();
  await page.mouse.move(to.x + to.width / 2, to.y + to.height / 2, { steps: 10 });
  await page.mouse.up();
  await expect(viewer.locator(".item", { hasText: "r3b-dragged" })).toHaveCount(1, { timeout: 20_000 });
  await expect(edit).toHaveCount(1);
  await expect(edit.locator(".title")).not.toContainText("*", { timeout: 20_000 });
  // Text selected in Edit and copied (Ctrl-C: ClaimEntity for the clipboard) reaches the desktop's clipboard.
  const c = (await edit.locator("canvas").boundingBox())!;
  await page.mouse.move(c.x + 6, c.y + 8);
  await page.mouse.down();
  await page.mouse.move(c.x + 60, c.y + 8, { steps: 5 });
  await page.mouse.up();
  await page.keyboard.press("Control+C");
  await term.locator(".title").click();
  await expect.poll(() => typeCommand(page, text, `python -c "from ossys import wimp; print(repr(wimp.get_clipboard()))"`), { timeout: 20_000 }).toMatch(/^'Typed/);
  // Quit on the bar icon's menu.
  await icon.click({ button: "right" });
  await page.locator('.menu .entry[data-text="Quit"]').click();
  await expect(icon).toHaveCount(0, { timeout: 20_000 });
  await expect(edit).toHaveCount(0);
  await term.locator(".title").click();
  // (The file dropped in went in at the caret, after the text typed.)
  const saved = await typeCommand(page, text, "cat /home/r3b-dragged*; echo");
  expect(saved).toContain("Typed in OSSys\nby RISC OS");
  expect(saved).toContain("dropped in\n");
  expect(saved).toContain("pasted in");
  // (The Terminal taking the keyboard took the caret from Edit, and a click in its window gave it back.)
  await term.locator(".title").click();
  expect(await typeCommand(page, text, "grep -c 'Wimp_Poll -> Lose_Caret' /tmp/r4b-edit.log; grep -c 'Wimp_Poll -> Gain_Caret' /tmp/r4b-edit.log")).toMatch(/^[1-9]\d*\n[1-9]\d*\n?$/);
});

// The ROM's !Paint in OSSys windows. A sprite of the size typed into "Create new sprite"'s fields (the first
// click after the icon bar's reached its field), and a stroke with the pencil, a button held while Paint follows the
// pointer on null events, shows in the sprite's window as it is drawn. A press that comes with the movement
// into a window is a click; a click in the sprite's window leaves the tools window above it; the colour pane is
// stacked with the sprite's window. A click on its title bar, while it has the keyboard, reaches the task's stack.
// It is started from an Obey file that turns the screen on first (a mode change), as a disc Paint's start does: the
// Wimp still takes its own mode and OSSys's windows, leaving no window of the screen behind.
test("the ROM's !Paint in OSSys windows: a sprite of a typed size, and a pencil stroke", async ({ page }) => {
  test.setTimeout(240_000);
  await page.goto("/");
  await expect(page.locator("body")).toHaveAttribute("data-view", "desktop", { timeout: 30_000 });
  const windows = page.locator(".window");
  const before = await windows.count();
  await page.locator('#iconbar .icon[data-icon-name="Terminal"]').click();
  const term = windows.nth(before);
  const text = term.locator(".window-text");
  await expect(text).toHaveText(/\$ $/, { timeout: 20_000 });
  const probe = await typeCommand(page, text, "test -f /usr/systems/riscos/system/System/Modules/Index && echo modules-yes || echo modules-no");
  test.skip(!/odules-yes\s*$/.test(probe), "the RISC OS modules are not in this image");
  await typeCommand(page, text, "printf 'Echo <22><28>\\nRun Resources:$.Apps.!Paint\\n' >/tmp/p,feb; RISCOS_WIMP_LOG=/tmp/r4c-paint.log riscos -run /tmp/p,feb </dev/null &");
  const icon = page.locator('#iconbar .icon[data-icon-name="Paint"]');
  await expect(icon).toBeVisible({ timeout: 90_000 });
  await term.locator(".title").click();
  expect(await typeCommand(page, text, "grep -c 'the screen was on already' /tmp/r4c-paint.log")).toMatch(/^1\n/);
  await expect(page.locator('.window[data-kind="canvas"] .title', { hasText: /^Run / })).toHaveCount(0);
  await term.locator(".titlebar .back").click();
  await icon.click();
  const canvasTitled = (title: string | RegExp) => page.locator('.window[data-kind="canvas"]').filter({ has: page.locator(".title", { hasText: title }) });
  const create = canvasTitled("Create new sprite");
  await expect(create).toHaveCount(1, { timeout: 30_000 });
  const box = (await create.locator("canvas").boundingBox())!;
  const at = (x: number, y: number) => page.mouse.click(box.x + x, box.y + y);
  // The width and height fields: Ctrl-U empties a writable icon. (The first click comes with the movement into the
  // dialogue: the desktop says plainly that it is a press, not a drag from elsewhere.)
  await at(287, 49);
  await page.keyboard.press("Control+U");
  await page.keyboard.type("64");
  await at(252, 83);
  await page.keyboard.press("Control+U");
  await page.keyboard.type("48");
  await at(263, 216);
  await expect(canvasTitled("Paint tools")).toHaveCount(1, { timeout: 60_000 });
  const sprite = canvasTitled(/^newsprite$/).locator("canvas");
  // (The sprite at 1:1, 64 by 48 pixels, at the window's top left: white, and darker beyond.)
  const row = (y: number) => sprite.evaluate((c, y) => {
    const d = (c as HTMLCanvasElement).getContext("2d")!.getImageData(0, y, 80, 1).data;
    return Array.from({ length: 80 }, (_, x) => (d[4 * x]! < 128 ? "#" : d[4 * x + 2]! > 250 && d[4 * x]! > 250 ? "." : "-")).join("");
  }, y);
  await expect.poll(() => row(20)).toMatch(/^\.{64}[^.]/);
  expect(await row(47)).toMatch(/^\.{64}[^.]/);
  expect(await row(48)).not.toContain(".");
  const s = (await sprite.boundingBox())!;
  // (Paint draws only in a window of a task with the caret: a first click takes it if the keyboard went elsewhere.)
  await page.mouse.move(s.x + 30, s.y + 40, { steps: 4 });
  await page.mouse.click(s.x + 30, s.y + 40);
  await page.waitForTimeout(500);
  // Nothing was raised by the click: the tools window is still above the sprite's. The colour pane goes with the latter.
  const z = (w: ReturnType<typeof canvasTitled>) => w.evaluate((el) => Number((el as HTMLElement).style.zIndex));
  const spriteWin = canvasTitled(/^newsprite$/);
  expect(await z(canvasTitled("Paint tools"))).toBeGreaterThan(await z(spriteWin));
  const sid = await spriteWin.getAttribute("data-window");
  const pane = page.locator(`.window.popup[data-pane="${sid}"]`);
  await expect(pane).toHaveCount(1);
  expect(await z(pane)).toBe(await z(spriteWin));
  await page.mouse.move(s.x + 8, s.y + 20, { steps: 4 });
  await page.mouse.down();
  for (let x = 8; x <= 56; x += 4) { await page.mouse.move(s.x + x, s.y + 20); await page.waitForTimeout(30); }
  // Shown while the button is still held.
  await expect.poll(async () => (await row(20)).slice(0, 64).replace(/[^#]/g, "").length, { timeout: 20_000 }).toBeGreaterThan(3);
  await page.mouse.up();
  expect((await row(20)).slice(0, 8)).toBe("........");
  // The title bar of the window that has the keyboard raises it, and the task's stack hears of it.
  // (The window by its number: Paint's title for it has changed with the stroke.)
  const drawn = page.locator(`.window[data-window="${sid}"]`);
  // (A press on the title itself: Paint's colours window may lie over the title bar's middle.)
  await drawn.locator(".title").dispatchEvent("pointerdown", { button: 0, bubbles: true });
  await expect.poll(async () => (await z(drawn)) > (await z(canvasTitled("Paint tools")))).toBe(true);
  await page.waitForTimeout(300);
  await term.locator(".title").click();
  expect(await typeCommand(page, text, "grep -E 'Wimp_Poll.* -> Mouse_Click|raised on the desktop' /tmp/r4c-paint.log | tail -1")).toMatch(/raised on the desktop/);
});

// RISC OS's data transfer between two tasks, each in its own process with its own OSSys windows. The first
// Edit's Save box icon dragged to the second's window goes across as on RISC OS (DataSave to that window, then RAMFetch
// and RAMTransmit through the tasks' sockets), not through a file in /tmp; the second then saves what it received.
test("two RISC OS tasks in OSSys windows: a save dragged from one Edit to the other", async ({ page }) => {
  test.setTimeout(240_000);
  await page.goto("/");
  await expect(page.locator("body")).toHaveAttribute("data-view", "desktop", { timeout: 30_000 });
  const windows = page.locator(".window");
  const before = await windows.count();
  await page.locator('#iconbar .icon[data-icon-name="Terminal"]').click();
  const term = windows.nth(before);
  const text = term.locator(".window-text");
  await expect(text).toHaveText(/\$ $/, { timeout: 20_000 });
  const probe = await typeCommand(page, text, "test -f /usr/systems/riscos/system/System/Modules/Index && echo modules-yes || echo modules-no");
  test.skip(!/odules-yes\s*$/.test(probe), "the RISC OS modules are not in this image");
  const icons = page.locator('#iconbar .icon[data-icon-name="Edit"]');
  await typeCommand(page, text, "rm -f /home/r4a-*; RISCOS_WIMP_LOG=/tmp/r4a-one.log riscos Run 'Resources:$.Apps.!Edit' </dev/null &");
  await expect(icons).toHaveCount(1, { timeout: 90_000 });
  await typeCommand(page, text, "RISCOS_WIMP_LOG=/tmp/r4a-two.log riscos Run 'Resources:$.Apps.!Edit' </dev/null &");
  await expect(icons).toHaveCount(2, { timeout: 90_000 });
  await term.locator(".titlebar .back").click();
  const edits = page.locator('.window[data-kind="canvas"]');
  await icons.nth(0).click();
  await expect(edits).toHaveCount(1, { timeout: 30_000 });
  const one = edits.nth(0);
  await one.locator("canvas").click({ position: { x: 40, y: 20 } });
  await page.keyboard.type("Sent task to task");
  await expect(one.locator(".title")).toContainText("*", { timeout: 20_000 });
  // The second task's window, moved off to the right of the first.
  await icons.nth(1).click();
  await expect(edits).toHaveCount(2, { timeout: 30_000 });
  const id = await edits.filter({ has: page.locator(".title", { hasText: /^<untitled>$/ }) }).getAttribute("data-window");
  const two = page.locator(`.window[data-window="${id}"]`);
  const tt = (await two.locator(".title").boundingBox())!, size = page.viewportSize()!;
  await page.mouse.move(tt.x + 20, tt.y + 5);
  await page.mouse.down();
  await page.mouse.move(size.width - 500, 300, { steps: 5 });
  await page.mouse.up();
  // The first's Save box, its icon dragged to the second's window.
  await one.locator("canvas").click({ position: { x: 60, y: 40 }, button: "middle" });
  await page.locator('.menu .entry[data-text="Save"]').first().click();
  const save = edits.filter({ has: page.locator(".title", { hasText: "Save as" }) });
  await expect(save).toHaveCount(1, { timeout: 20_000 });
  const from = (await save.locator("canvas").boundingBox())!, to = (await two.locator("canvas").boundingBox())!;
  await page.mouse.move(from.x + from.width / 2, from.y + 28);
  await page.mouse.down();
  await page.mouse.move(to.x + 60, to.y + 40, { steps: 10 });
  await page.mouse.up();
  await expect(two.locator(".title")).toContainText("*", { timeout: 20_000 });
  // The second saves what came, by a name typed into its own Save box.
  await two.locator("canvas").click({ position: { x: 60, y: 40 }, button: "middle" });
  await page.locator('.menu .entry[data-text="Save"]').first().click();
  await expect(save).toHaveCount(1, { timeout: 20_000 });
  await page.keyboard.press("Control+U");
  await page.keyboard.type("$.r4a-received");
  await page.keyboard.press("Enter");
  await expect(save).toHaveCount(0, { timeout: 20_000 });
  await term.locator(".title").click();
  expect(await typeCommand(page, text, "cat /home/r4a-received*; echo")).toBe("Sent task to task\n");
  // (Whichever task was the sender: the drag ended over the other's window, the bytes went by Wimp_TransferBlock.)
  const log = await typeCommand(page, text, "cat /tmp/r4a-one.log /tmp/r4a-two.log | grep -c 'another task.s window'; cat /tmp/r4a-*.log | grep -c 'Wimp_TransferBlock'; ls /tmp/Scrap 2>&1 | head -1");
  expect(log).toMatch(/^1\n[1-9]\d*\nls: /);
});

// A save handed straight between a RISC OS task and an OSSys program goes through a pipe the
// Wimp hands over, not a file in /tmp. The ROM's !Edit's Save box icon dropped on OSSys's Edit: Edit's RAMFetch is the
// back end's, its bytes go into the pipe, and OSSys's Edit opens them as a new document, unsaved. Then OSSys's Edit's
// save box icon dropped on the ROM's Edit: the back end reads the pipe and gives it to the task by RAM transfer.
test("a save from the ROM's !Edit into OSSys's Edit and back, through a pipe with no file in /tmp", async ({ page }) => {
  test.setTimeout(240_000);
  await page.goto("/");
  await expect(page.locator("body")).toHaveAttribute("data-view", "desktop", { timeout: 30_000 });
  const windows = page.locator(".window");
  const before = await windows.count();
  await page.locator('#iconbar .icon[data-icon-name="Terminal"]').click();
  const term = windows.nth(before);
  const text = term.locator(".window-text");
  await expect(text).toHaveText(/\$ $/, { timeout: 20_000 });
  const probe = await typeCommand(page, text, "test -f /usr/systems/riscos/system/System/Modules/Index && echo modules-yes || echo modules-no");
  test.skip(!/odules-yes\s*$/.test(probe), "the RISC OS modules are not in this image");
  await typeCommand(page, text, "rm -f /tmp/Scrap /tmp/Untitled.txt /tmp/r4d-edit.log; RISCOS_WIMP_LOG=/tmp/r4d-edit.log riscos Run 'Resources:$.Apps.!Edit' </dev/null &");
  const icon = page.locator('#iconbar .icon[data-icon-name="Edit"]');
  await expect(icon).toHaveCount(1, { timeout: 90_000 });
  await term.locator(".titlebar .back").click();
  await icon.click();
  const ro = page.locator('.window[data-kind="canvas"]');
  await expect(ro).toHaveCount(1, { timeout: 30_000 });
  await ro.locator("canvas").click({ position: { x: 40, y: 20 } });
  await page.keyboard.type("Sent by RAM transfer");
  await expect(ro.locator(".title")).toContainText("*", { timeout: 20_000 });
  // OSSys's Edit, its window moved off to the right.
  await term.locator(".title").click();
  await typeCommand(page, text, "edit &");
  const ours = page.locator('.window[data-kind="text"]');
  await expect(ours).toHaveCount(1, { timeout: 60_000 });
  const ot = (await ours.locator(".titlebar .title").boundingBox())!, size = page.viewportSize()!;
  await page.mouse.move(ot.x + 20, ot.y + 5);
  await page.mouse.down();
  await page.mouse.move(size.width - 450, 320, { steps: 5 });
  await page.mouse.up();
  await term.locator(".titlebar .back").click();
  // The ROM's Edit's Save box, its icon dropped on OSSys's Edit.
  await ro.first().locator("canvas").click({ position: { x: 60, y: 40 }, button: "middle" });
  await page.locator('.menu .entry[data-text="Save"]').first().click();
  const save = ro.filter({ has: page.locator(".title", { hasText: "Save as" }) });
  await expect(save).toHaveCount(1, { timeout: 20_000 });
  const from = (await save.locator("canvas").boundingBox())!, to = (await ours.locator("textarea").boundingBox())!;
  await page.mouse.move(from.x + from.width / 2, from.y + 28);
  await page.mouse.down();
  await page.mouse.move(to.x + 60, to.y + 40, { steps: 10 });
  await page.mouse.up();
  // A new document, saved nowhere yet.
  const got = ours.filter({ has: page.locator(".title", { hasText: /^\* Untitled$/ }) });
  await expect(got).toHaveCount(1, { timeout: 30_000 });
  await expect(got.locator("textarea")).toHaveValue("Sent by RAM transfer", { timeout: 20_000 });
  // Back: OSSys's Edit's save box (F3), its icon dropped on the ROM's Edit's window.
  await got.locator("textarea").click();
  await page.keyboard.press("Control+End");
  await page.keyboard.type(" and back");
  await page.keyboard.press("F3");
  const box = page.locator('.window[data-kind="save"]');
  await expect(box).toHaveCount(1, { timeout: 20_000 });
  const icon2 = (await box.locator(".item").boundingBox())!, onto = (await ro.first().locator("canvas").boundingBox())!;
  await page.mouse.move(icon2.x + icon2.width / 2, icon2.y + icon2.height / 2);
  await page.mouse.down();
  await page.mouse.move(icon2.x + icon2.width / 2 + 20, icon2.y + icon2.height / 2 + 20, { steps: 3 });
  await page.mouse.move(onto.x + 60, onto.y + 30, { steps: 8 });
  await page.mouse.up();
  await expect(box).toHaveCount(0, { timeout: 20_000 });
  await term.locator(".title").click();
  await expect.poll(() => typeCommand(page, text, "grep -c 'RAMTransmit of 29 bytes' /tmp/r4d-edit.log"), { timeout: 30_000 }).toMatch(/^[1-9]/);
  // Both ways through the pipe: nothing was made in /tmp.
  await term.locator(".title").click();
  expect(await typeCommand(page, text, "grep -c \"through the transfer's pipe\" /tmp/r4d-edit.log; grep -c 'handed over through a pipe' /tmp/r4d-edit.log; ls /tmp/Scrap /tmp/Untitled.txt 2>&1 | grep -c 'No such'")).toMatch(/^1\n1\n2\n/);
});

// /apps/Utilities/!RISCOS, the group riscos's (the dev server's user is in every group the image declares): there in
// Utilities with its own sprite, and run, it has the Filer show OSSys's half of /usr/systems/riscos. (That anyone else
// does not see it at all is riscos.test.ts's, on the image as built.)
test("!RISCOS is in Utilities for the group's members, and opens /usr/systems/riscos/riscos", async ({ page }) => {
  await boot(page);
  const term = await openTerminal(page);
  test.skip(!/app-yes\s*$/.test(await sh(page, term, "test -d '/apps/Utilities/!RISCOS' && echo app-yes || echo app-no")), "!RISCOS is not in this image");
  await sh(page, term, "filer open /apps/Utilities");
  const app = item(viewerOf(page, "/apps/Utilities"), "!RISCOS");
  await expect(app.locator("img.sprite")).toHaveAttribute("data-sprite-name", "!riscos", { timeout: 20_000 });
  await app.dblclick();
  await expect(item(viewerOf(page, "/usr/systems/riscos/riscos"), "!Boot")).toBeVisible({ timeout: 20_000 });
});

// Printing (PDriver and RISC OS 5's PDriverPS, set up at the first PDriver call): a BASIC program's job to printer:
// goes to lpr as PostScript, and with Ghostscript (the optional ossys-agpl) reaches the page as a PDF to print; without
// it, the program is told why.
test("a RISC OS print job to printer: goes through lpr to the page's print, a PDF", async ({ page, browserName }) => {
  test.skip(browserName !== "chromium", "Chromium prints from a frame");
  test.setTimeout(180_000);
  await page.addInitScript(() => {
    const seen: string[] = [];
    (window as unknown as { __printed: string[] }).__printed = seen;
    (window as unknown as { __ossysPrint: (frame: HTMLIFrameElement, name: string) => void }).__ossysPrint = (frame, name) => {
      void fetch(frame.src).then((r) => r.arrayBuffer()).then((b) => seen.push(`${name} ${new TextDecoder().decode(b.slice(0, 5))}`));
    };
  });
  await boot(page);
  const term = await openTerminal(page);
  test.skip(!/yes/.test(await sh(page, term, "test -f /usr/systems/riscos/system/System/Modules/Index && echo yes || echo no")), "the RISC OS modules are not in this image");
  const gs = /yes/.test(await sh(page, term, "test -x /usr/bin/gs && echo yes || echo no"));
  await sh(page, term, "printf '%s\\n' 'f%=OPENOUT(\"printer:\"):SYS \"PDriver_SelectJob\",f%,\"Lines\"' 'DIM r% 16,m% 16,p% 8:r%!8=1300:r%!12=900:m%!0=&10000:m%!12=&10000:p%!0=36000:p%!4=72000' 'SYS \"PDriver_GiveRectangle\",1,r%,m%,p%,&FFFFFF00:SYS \"PDriver_DrawPage\",1,r%,0,0 TO more%' 'WHILE more%:MOVE 100,100:DRAW 900,900:SYS \"PDriver_GetRectangle\",,r% TO more%:ENDWHILE' 'SYS \"PDriver_EndJob\",f%:CLOSE#f%:PRINT \"printed\"' > /home/r4p-job,fff");
  const out = await sh(page, term, "sleep 3; riscos -quit '$.r4p-job' 2>&1 | tail -1", 90_000);
  if (!gs) { expect(out).toMatch(/Can't print: .*Ghostscript/); return; }
  expect(out).toBe("printed\n");
  const ask = page.locator(".window.ask-open");
  await expect(ask).toContainText("Lines.pdf", { timeout: 30_000 });
  await ask.locator("button", { hasText: "Print..." }).click();
  await expect.poll(() => page.evaluate(() => (window as unknown as { __printed: string[] }).__printed)).toEqual(["Lines.pdf %PDF-"]);
});

// A text file opened on the desktop (a double-click in a viewer) while RISC OS's Edit runs is offered to it first, as
// RISC OS's Filer broadcasts Message_DataOpen, and it opens the file in a window of its own; with it gone, OSSys's Edit
// opens it.
test("a text file double-clicked goes to the ROM's !Edit while it runs, else to OSSys's Edit", async ({ page }) => {
  test.setTimeout(240_000);
  await boot(page);
  const term = await openTerminal(page);
  test.skip(!/yes/.test(await sh(page, term, "test -f /usr/systems/riscos/system/System/Modules/Index && echo yes || echo no")), "the RISC OS modules are not in this image");
  await sh(page, term, "printf 'Opened by DataOpen\\n' > /home/r4d-note.txt; RISCOS_WIMP_LOG=/tmp/r4d.log riscos Run 'Resources:$.Apps.!Edit' </dev/null & echo $! > /tmp/r4d.pid");
  const icon = page.locator('#iconbar .icon[data-icon-name="Edit"]');
  await expect(icon).toBeVisible({ timeout: 90_000 });
  await page.locator('#iconbar .icon[data-icon-name="Files"]').click();
  const home = viewerOf(page, "/home");
  await item(home, "r4d-note.txt").dblclick();
  const riscosEdit = page.locator('.window[data-kind="canvas"]').filter({ has: page.locator(".title", { hasText: "r4d-note" }) });
  await expect(riscosEdit).toHaveCount(1, { timeout: 30_000 });
  await term.locator(".titlebar .title").click();
  await expect.poll(() => sh(page, term, "grep -c 'DataOpen' /tmp/r4d.log"), { timeout: 20_000 }).toMatch(/^[1-9]/);
  await sh(page, term, "kill $(cat /tmp/r4d.pid)");
  await expect(icon).toHaveCount(0, { timeout: 30_000 });
  await term.locator(".titlebar .back").click();
  await item(home, "r4d-note.txt").dblclick();
  const ossysEdit = page.locator('.window:not([data-kind="canvas"])').filter({ has: page.locator(".title", { hasText: "r4d-note.txt" }) });
  await expect(ossysEdit).toHaveCount(1, { timeout: 30_000 });
});

// StrongED and Zap, from the RISC OS system files, are offered text files as Edit is (the component's table of text
// editors). Zap is started by name from a shell, as an application of the desktop: its configuration program, in the
// 256K its !Run gives it, needs the SharedCLibrary to grow its slot, as it does in the desktop.
for (const [name, at] of [["StrongED", "StrongED.!StrongED"], ["Zap", "Zap.!Zap"]] as const) {
  test(`a text file double-clicked goes to ${name} while it runs`, async ({ page }) => {
    test.setTimeout(240_000);
    await boot(page);
    const term = await openTerminal(page);
    const app = `/usr/systems/riscos/riscos/Utilities/Text/${at.replace(".", "/")}`, note = `r4s-${name.toLowerCase()}`;
    test.skip(!/yes/.test(await sh(page, term, `test -d '${app}' && echo yes || echo no`)), `${name} is not in this image`);
    await sh(page, term, `printf 'Opened by ${name}\\n' > /home/${note}.txt; RISCOS_WIMP_LOG=/tmp/r4s.log riscos Run 'Unix:/usr.systems.riscos.riscos.Utilities.Text.${at}' </dev/null & echo $! > /tmp/r4s.pid`);
    await expect(page.locator(`#iconbar .icon[data-icon-name="${name}"]`)).toBeVisible({ timeout: 120_000 });
    await page.locator('#iconbar .icon[data-icon-name="Files"]').click();
    await item(viewerOf(page, "/home"), `${note}.txt`).dblclick();
    await expect(page.locator('.window[data-kind="canvas"]').filter({ has: page.locator(".title", { hasText: note }) })).toHaveCount(1, { timeout: 30_000 });
    await term.locator(".titlebar .title").click();
    expect(await sh(page, term, "grep -c -e 'text files: offered' -e DataOpen /tmp/r4s.log")).toMatch(/^[2-9]/);
    await sh(page, term, "kill $(cat /tmp/r4s.pid)");
  });
}

// A task's pointer shape (a sprite of its own made shape 2 by OS_SpriteOp 36, hot spot 3,5) is the pointer over its
// window, as a CSS cursor of the sprite's picture with the hot spot; OS_Byte 106,1 gives the desktop's own back.
test("a RISC OS task's pointer shape is the pointer over its window, with its hot spot", async ({ page }) => {
  test.setTimeout(180_000);
  await boot(page);
  const term = await openTerminal(page);
  test.skip(!/yes/.test(await sh(page, term, "test -f /usr/systems/riscos/system/System/Modules/Index && echo yes || echo no")), "the RISC OS modules are not in this image");
  await sh(page, term, "printf '%s\\n' 'SYS \"Wimp_Initialise\",310,&4B534154,\"Pointer\"' 'DIM a% 2000,w% 100,b% 64:!a%=2000:a%!8=16:SYS \"OS_SpriteOp\",256+9,a%' 'SYS \"OS_SpriteOp\",256+15,a%,\"hand\",0,10,6,(2<<27)+(90<<14)+(90<<1)+1' 'SYS \"OS_SpriteOp\",256+60,a%,\"hand\",0 TO r0%,r1%,r2%,r3%:GCOL 3:RECTANGLE FILL 4,4,8,8:SYS \"OS_SpriteOp\",r0%,r1%,r2%,r3%' 'FOR i%=0 TO 96 STEP 4:w%!i%=0:NEXT:w%!0=200:w%!4=200:w%!8=600:w%!12=500:w%!24=-1:w%!28=&FF000002:w%!32=&00070207:w%!44=-300:w%!48=400:w%!56=&19' 'SYS \"Wimp_CreateWindow\",,w% TO !b%:SYS \"Wimp_GetWindowState\",,b%:SYS \"Wimp_OpenWindow\",,b%' 'SYS \"OS_SpriteOp\",256+36,a%,\"hand\",2,3,5,0,0' 'T%=TIME:REPEAT:SYS \"Wimp_Poll\",0,b% TO r%:UNTIL TIME-T%>3000' > /home/r4p-ptr,fff; riscos -quit '$.r4p-ptr' </dev/null &");
  const win = page.locator('.window[data-kind="canvas"]').filter({ has: page.locator(".title", { hasText: "Pointer" }) });
  await expect(win).toHaveCount(1, { timeout: 90_000 });
  // (10 by 6 pixels at 90 dpi: one of the page's pixels each.)
  await expect.poll(() => win.locator("canvas").evaluate((c) => (c as HTMLElement).style.cursor), { timeout: 20_000 }).toMatch(/^url\("?data:image\/png;base64,[^)]+"?\) 3 5, auto$/);
});
