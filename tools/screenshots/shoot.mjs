// Drives a headless Chromium-based browser over DevTools and saves screenshots of the mock page.
import { spawn } from "node:child_process";
import fs from "node:fs";

const OUT = process.argv[2];
const ONLY = process.argv[3] || "";
const PROFILE = process.argv[4]; // a scratch browser profile folder
const BROWSER = process.env.BROWSER || "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome";
const UA = "Mozilla/5.0 (PlayStation; PlayStation 5/9.60) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/15.4 Safari/605.1.15";
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const br = spawn(BROWSER, ["--headless=new", "--remote-debugging-port=9333", "--user-data-dir=" + PROFILE, "--no-first-run", "--hide-scrollbars", "--force-color-profile=srgb", "about:blank"], { stdio: "ignore" });
let targets;
for (let i = 0; i < 50; i++) {
  try { targets = await (await fetch("http://127.0.0.1:9333/json")).json(); if (targets.some((t) => t.type === "page")) break; } catch {}
  await sleep(200);
}
const ws = new WebSocket(targets.find((t) => t.type === "page").webSocketDebuggerUrl);
await new Promise((r) => (ws.onopen = r));
let seq = 0;
const pending = new Map();
ws.onmessage = (m) => { const d = JSON.parse(m.data); if (d.id && pending.has(d.id)) { pending.get(d.id)(d); pending.delete(d.id); } };
const cdp = (method, params = {}) => new Promise((r) => { const id = ++seq; pending.set(id, r); ws.send(JSON.stringify({ id, method, params })); });
const run = async (expr) => { const r = await cdp("Runtime.evaluate", { expression: expr, awaitPromise: true }); if (r.result && r.result.exceptionDetails) console.error(expr, JSON.stringify(r.result.exceptionDetails)); return r.result; };
const key = async (k, code, vk) => {
  await cdp("Input.dispatchKeyEvent", { type: "keyDown", key: k, code, windowsVirtualKeyCode: vk });
  await cdp("Input.dispatchKeyEvent", { type: "keyUp", key: k, code, windowsVirtualKeyCode: vk });
  await sleep(120);
};
const down = () => key("ArrowDown", "ArrowDown", 40);
const shot = async (name) => {
  if (ONLY && ONLY !== name) return;
  await sleep(600);
  const r = await cdp("Page.captureScreenshot", { format: "png" });
  fs.writeFileSync(OUT + "/" + name + ".png", Buffer.from(r.result.data, "base64"));
  console.log("saved", name);
};

await cdp("Network.setUserAgentOverride", { userAgent: UA });
await cdp("Emulation.setDeviceMetricsOverride", { width: 1600, height: 900, deviceScaleFactor: 2, mobile: false });
await cdp("Page.enable");
await cdp("Page.navigate", { url: "http://127.0.0.1:5960/" });
await sleep(2500);

// 1. Images, where the page opens on a PS5 engine: the grid, then the list.
await sleep(1500);
await shot("images");
await run(`document.querySelector('[data-key="images:view-list"]').click()`);
await sleep(800);
await shot("images-list");
await run(`document.querySelector('[data-key="images:view-grid"]').click()`);

// 2. Files: the homebrew folder, first game focused.
await run(`__alembic.showTab("files")`);
await run(`__alembic.browse("/data/homebrew")`);
await sleep(1500);
await down(); await key("ArrowUp", "ArrowUp", 38);
await shot("files");
// 2a. Selecting that game: its Install and Convert tiles (not a README picture: `shoot.sh game`).
if (ONLY === "game") {
  await key("Enter", "Enter", 13);
  await sleep(1200);
  await shot("game");
  await run(`__alembic.closeOverlay(null)`);
  await sleep(500);
}

// 2b. Convert: a package on the paired PC, opened from Files, on its Review step.
await run(`__alembic.browse(${JSON.stringify("/peer/6f3c9a1e24b74d0e8c51a7f2d9e0b318/D:/Games")})`);
await sleep(1500);
await run(`__alembic.openConvert(__alembic.state.listing.entries.find((e) => e.name === "Glass Meridian.pkg"))`);
await sleep(1500);
await key("F2", "F2", 113); // □: straight to Review
await sleep(1500);
await shot("convert");
await run(`__alembic.closeOverlay(null)`);
await sleep(500);

// 3. Queue: give the speed estimate a few seconds of samples.
await run(`__alembic.showTab("queue")`);
await sleep(6000);
await shot("queue");

// 4. Settings: the other engines and the network servers.
await run(`__alembic.showTab("settings")`);
await sleep(1200);
await run(`(() => { const s = [...document.querySelectorAll("#settings .sect")].find((x) => x.textContent === "Other engines"); s.scrollIntoView({ block: "start" }); document.querySelector("#view-settings").scrollTop -= 20; })()`);
await shot("engines");

ws.close();
br.kill();
