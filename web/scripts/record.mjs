// Records the README animation from a running build of the app:
//
//   npx vite preview --port 4173 &
//   node scripts/record.mjs http://localhost:4173/ ../docs/img/replay.gif [scenario] [seconds] [speed]
//
// Drives headless Chrome over the DevTools protocol, pauses playback, steps
// the scrubber frame by frame (so the animation does not depend on how fast
// the machine renders) and screenshots the replay card; ffmpeg assembles the
// frames into a palette-optimised GIF.

import { spawn, spawnSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

const [url, out, scenario = "", seconds = "40", speed = "4"] = process.argv.slice(2);
if (!url || !out) {
  console.error("usage: record.mjs URL OUT.gif [scenario] [seconds of drive] [playback speed]");
  process.exit(2);
}
const CHROME = process.env.CHROME ?? "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome";
const FPS = 12;
const port = 9555;
const profile = fs.mkdtempSync(path.join(os.tmpdir(), "crucible-rec-"));
const chrome = spawn(CHROME, ["--headless=new", `--remote-debugging-port=${port}`, "--window-size=1280,900",
  `--user-data-dir=${profile}`, "about:blank"], { stdio: "ignore" });
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

let ws;
for (let i = 0; i < 40 && !ws; i++) {
  await sleep(250);
  try {
    const t = await (await fetch(`http://127.0.0.1:${port}/json/new?about:blank`, { method: "PUT" })).json();
    ws = new WebSocket(t.webSocketDebuggerUrl);
  } catch { /* chrome still starting */ }
}
await new Promise((r) => ws.addEventListener("open", r));
let id = 0;
const pending = new Map();
ws.addEventListener("message", (m) => {
  const d = JSON.parse(m.data);
  if (pending.has(d.id)) { pending.get(d.id)(d.result); pending.delete(d.id); }
});
const send = (method, params = {}) => new Promise((r) => { pending.set(++id, r); ws.send(JSON.stringify({ id, method, params })); });
const ev = async (expression) => (await send("Runtime.evaluate", { expression, awaitPromise: true, returnByValue: true })).result?.value;

await send("Emulation.setEmulatedMedia", { features: [{ name: "prefers-color-scheme", value: "dark" }] });
await send("Emulation.setDeviceMetricsOverride", { width: 1280, height: 900, deviceScaleFactor: 1, mobile: false });
await send("Page.navigate", { url: url + (scenario ? `#/s/${scenario}` : "") });
for (let i = 0; i < 60 && !(await ev(`!!document.querySelector('.replay canvas') && !document.querySelector('.empty.overlay')`)); i++) await sleep(250);
await sleep(800);

// Pause, then step the scrubber.
await ev(`(() => { const b = document.querySelector('.btn.play'); if (b.getAttribute('aria-pressed') === 'true') b.click(); })()`);
const rect = await ev(`(() => { const r = document.querySelector('.replay').getBoundingClientRect();
  const s = document.querySelector('.strips').getBoundingClientRect();
  return { x: r.x, y: r.y, w: r.width, h: s.bottom - r.y }; })()`);
const frames = fs.mkdtempSync(path.join(os.tmpdir(), "crucible-frames-"));
const ticksPerFrame = (100 * Number(speed)) / FPS;
const n = Math.round((Number(seconds) * 100) / ticksPerFrame);
for (let i = 0; i < n; i++) {
  const tick = 1 + Math.round(i * ticksPerFrame);
  await ev(`(() => { const s = document.querySelector('.transport input[type=range]');
    Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value').set.call(s, '${tick}');
    s.dispatchEvent(new Event('input', { bubbles: true })); })()`);
  await ev(`new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)))`);
  const shot = await send("Page.captureScreenshot", { format: "png", clip: { x: rect.x, y: rect.y, width: rect.w, height: rect.h, scale: 1 } });
  fs.writeFileSync(path.join(frames, `f${String(i).padStart(4, "0")}.png`), Buffer.from(shot.data, "base64"));
}
chrome.kill();

const scale = "fps=" + FPS + ",scale=960:-1:flags=lanczos";
const r = spawnSync("ffmpeg", ["-y", "-loglevel", "error", "-framerate", String(FPS), "-i", path.join(frames, "f%04d.png"),
  "-vf", `${scale},split[a][b];[a]palettegen=max_colors=96:stats_mode=diff[p];[b][p]paletteuse=dither=bayer:bayer_scale=4:diff_mode=rectangle`,
  out], { stdio: "inherit" });
fs.rmSync(frames, { recursive: true, force: true });
fs.rmSync(profile, { recursive: true, force: true });
if (r.status !== 0) process.exit(r.status ?? 1);
console.log(`${out}: ${n} frames, ${(fs.statSync(out).size / 1e6).toFixed(1)} MB`);
process.exit(0);
