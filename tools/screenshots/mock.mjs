// A stand-in engine for README screenshots: serves the built page and answers
// its API with made-up games, a paired PC engine, network servers (a NAS
// share over SMB, an NFS export) and jobs.
// MOCK_FROZEN=1 keeps the jobs still and MOCK_PAGE=FILE serves another build
// (for comparing two builds of the page screenshot by screenshot).
// The console's own games, for dumping: one running (MOCK_RUNNING_DUMP=0
// leaves out its dump job, so Images offers "Dump…"), the made-up games as
// the installed ones, a dump waiting for its game and one for the next game
// (MOCK_DUMPS=0 leaves out every dump job).
import http from "node:http";
import zlib from "node:zlib";
import fs from "node:fs";
import path from "node:path";

const REPO = process.argv[2];
const DATA = process.argv[3]; // info.json and deps.json from a real engine
const PORT = 5960;
let T0 = 0;
const now = () => Date.now() / 1000;
const GB = 1e9;

const PC = "6f3c9a1e24b74d0e8c51a7f2d9e0b318";
const SELF = "a41b7c2d9e8f40c1b5d36e7f8a9b0c12";
const PCROOT = "/peer/" + PC + "/D:/Games";

// Made-up games: title, title ID, version, icon art.
const GAMES = {
  "Quiet Orbit": ["ALEM00014", "01.004.000", "orbit"],
  "Echoes of Arden": ["ALEM00012", "01.000.003", "hills"],
  "Neon Harbor": ["ALEM00013", "02.010.000", "harbor"],
  "Paper Kingdoms": ["ALEM00015", "01.000.000", "towers"],
  "Starlight Drift": ["ALEM00011", "01.002.000", "sunset"],
  "Tidewalker": ["ALEM00016", "01.101.000", "waves", "ps4"],
  "Ember Lane": ["ALEM00017", "01.003.000", "ember"],
  "Glass Meridian": ["ALEM00018", "01.000.002", "glass"],
  "Mossback": ["ALEM00019", "01.007.000", "moss", "ps4"],
};
const titleOf = (p) => {
  const b = path.posix.basename(p).replace(/\.(exfat|ffpkg|ffpfsc|ffpfs|pkg)$/, "").replace(/^\./, "");
  return GAMES[b] ? b : null;
};

const mt = 1792700000;
const g = (dir, name, kind, size) => ({ name, path: dir + "/" + name, kind, ...(kind === "folder" ? { game: true } : { size }), mtime: mt + name.length * 7777 });
const DIRS = {
  "/data": [{ name: "homebrew", path: "/data/homebrew", kind: "folder", mtime: mt }],
  "/data/homebrew": [
    g("/data/homebrew", "Quiet Orbit", "folder"),
    g("/data/homebrew", "Echoes of Arden.exfat", "exfat", 42.7 * GB),
    g("/data/homebrew", "Neon Harbor.ffpkg", "ffpkg", 27.9 * GB),
    g("/data/homebrew", "Paper Kingdoms.ffpfsc", "ffpfsc", 1.3 * GB),
    g("/data/homebrew", "Starlight Drift.ffpfs", "ffpfs", 18.4 * GB),
    g("/data/homebrew", "Tidewalker.exfat", "exfat", 63.2 * GB),
  ],
  "/mnt/usb0": [{ name: "homebrew", path: "/mnt/usb0/homebrew", kind: "folder", mtime: mt }],
  "/mnt/usb0/homebrew": [g("/mnt/usb0/homebrew", "Mossback.ffpfsc", "ffpfsc", 8.2 * GB), g("/mnt/usb0/homebrew", "Ember Lane.pkg", "fpkg", 31.5 * GB)],
  [PCROOT]: [
    g(PCROOT, "Ember Lane.pkg", "fpkg", 31.5 * GB),
    g(PCROOT, "Glass Meridian.pkg", "fpkg", 54.0 * GB),
    g(PCROOT, "Mossback.ffpfsc", "ffpfsc", 8.2 * GB),
    g(PCROOT, "Tidewalker.exfat", "exfat", 63.2 * GB),
  ],
  "/nfs/box": [g("/nfs/box", "Glass Meridian.ffpfsc", "ffpfsc", 12.6 * GB)],
  "/smb/nas": [g("/smb/nas", "Neon Harbor.pkg", "fpkg", 33.1 * GB), g("/smb/nas", "Starlight Drift.exfat", "exfat", 19.0 * GB)],
};
// Games in asset packs (the Files tag).
const PACKS = { "/data/homebrew/Echoes of Arden.exfat": "zstd", "/data/homebrew/Neon Harbor.ffpkg": "lz4" };
// A decrypted dump whose executables are plain ELF: conversions fake-sign them.
const UNSIGNED = { "/data/homebrew/Quiet Orbit": 3 };
// The Images tab: what ShadowMount+'s folders hold, with the made-up games'
// AMPR emulators (one of each state; PS4 games and packages have none to show).
const EMU = { ampr_emu: { id: "ampr_runtime", name: "ampr_emu" }, ng: { id: "ampr_runtime_ng", name: "ampr-emu-ng" } };
const AMPR = {
  "Echoes of Arden.exfat": { status: "update", emulator: { ...EMU.ng, name: "ampr-emu-ng 0.3.2", version: "0.3.2" }, where: "backport", target: "ampr_runtime_ng", zstd_packs: true },
  "Paper Kingdoms.ffpfsc": { status: "update", emulator: { ...EMU.ampr_emu, name: "ampr_emu 0.3.6.6-test", version: "0.3.6.6-test" }, where: "backport", target: "ampr_runtime" },
  "Quiet Orbit": { status: "missing", emulator: null, where: "", target: "ampr_runtime" },
  "Starlight Drift.ffpfs": { status: "unknown", emulator: null, where: "game", target: "ampr_runtime" },
  "Neon Harbor.ffpkg": { status: "current", emulator: { ...EMU.ampr_emu, name: "ampr_emu 0.4.2.1", version: "0.4.2.1" }, where: "game", target: "ampr_runtime" },
};
const IMAGES = {
  images: ["/data/homebrew", "/mnt/usb0/homebrew"].flatMap((dir) => DIRS[dir].map((e) => ({ ...e, folder: dir, hidden: false, allowed: true,
    ampr: e.kind === "fpkg" ? null : AMPR[e.name] || { status: "none", zstd_packs: false } }))),
  dirs: ["/data/homebrew", "/mnt/usb0/homebrew"], smp: true, refreshing: false, updated: mt, smp_update_emulators: false,
  emulators: [{ id: "ampr_runtime", label: "AMPR emulator (ampr_emu)", name: "ampr_emu", version: "0.4.2.1", latest: "0.4.2.1", downloaded: true, in_use: true },
    { id: "ampr_runtime_ng", label: "AMPR emulator (ampr-emu-ng)", name: "ampr-emu-ng", version: "0.3.3", latest: "0.3.3", downloaded: true, in_use: false }],
};
DIRS["/peer/" + PC + "/D:"] = [{ name: "Games", path: PCROOT, kind: "folder", mtime: mt }];

const SPACE = [{ root: "/data", total: 825 * GB, free: 312 * GB }, { root: "/mnt/usb0", total: 2000 * GB, free: 1460 * GB }];
const PEER_DRIVES = [{ id: PC, engine: "Living room PC", platform: "host", root: PCROOT, label: "Games", free: 873 * GB, total: 2000 * GB }];
const SERVERS = [
  { id: "nas", protocol: "smb", name: "NAS", host: "192.168.1.20", port: 445, user: "games", root: "Games", path: "/smb/nas" },
  { id: "box", protocol: "nfs", name: "Media box", host: "192.168.1.40", port: 2049, user: "1000:1000", root: "/srv/games", path: "/nfs/box" },
  { id: "files", protocol: "ftp", name: "File server", host: "192.168.1.30", port: 21, user: "games", root: "", tls: true, path: "/ftp/files" },
];
const PROTOCOL_LABEL = { ftp: "FTP", smb: "SMB", webdav: "WebDAV", nfs: "NFS" };
const LOCATIONS = [
  { label: "Internal · homebrew (ShadowMount+)", path: "/data/homebrew", exists: true },
  { label: "Internal storage", path: "/data", exists: true },
  { label: "USB 0 · homebrew", path: "/mnt/usb0/homebrew", exists: true },
  { label: "USB 0", path: "/mnt/usb0", exists: true },
  { label: "SMB: NAS", path: "/smb/nas", exists: true, ftp: true, server: "smb" },
  { label: "NFS: Media box", path: "/nfs/box", exists: true, ftp: true, server: "nfs" },
  { label: "Living room PC · Games", path: PCROOT, exists: true, peer: PC, engine: "Living room PC", place: "Games" },
  { label: "Living room PC · Finished", path: "/peer/" + PC + "/E:/Finished", exists: true, peer: PC, engine: "Living room PC", place: "Finished", custom: true },
];
const PEERS = {
  enabled: true, listening: true, engines: [
    { id: PC, name: "Living room PC", os: "Windows 11 (x64)", platform: "host", version: "0.2.0", address: "192.168.1.50", port: 5940, url: "http://192.168.1.50:5940/", manual: false, reachable: true, seen_ago: 1, paired: true, waiting_for_code: false },
    { id: "0c8e", name: "Study Mac", os: "macOS 27.0 (arm64)", platform: "host", version: "0.2.0", address: "192.168.1.64", port: 5940, url: "http://192.168.1.64:5940/", manual: false, reachable: true, seen_ago: 2, paired: false, waiting_for_code: false },
  ],
};

const realInfo = JSON.parse(fs.readFileSync(path.join(DATA, "info.json"), "utf8"));
const MOCK_STATE = {};
const INFO = Object.assign({}, realInfo, {
  id: SELF, platform: "ps5", os: "PS5", host_name: "PS5", state_dir: "/data/alembic", roots: ["/data", "/mnt/usb0"],
  can_restart: true,
  network_urls: ["http://192.168.1.30:5940/"], local_url: "http://192.168.1.30:5940/", open_to_network: true,
  lz4_runtime: { path: "/data/alembic/runtime/libSceAmpr.sprx", present: true, sha256: "", pinned: true },
  launcher: { supported: true, installed: true, title_id: "ALEM00001", status: "registered", off: false },
  cache: { games: 9, bytes: 1830000 }, port: 5940, enter_button: "cross", lang: process.env.MOCK_LANG || "en", busy: true, cpu_instructions: "AES, CRC32C, SHA-256",
});
const DEPS = JSON.parse(fs.readFileSync(path.join(DATA, "deps.json"), "utf8"))
  .map((d) => Object.assign(d, { state: "installed", files: d.files.map((f) => Object.assign(f, { path: f.path.replace(/^.*\/(runtime|keys)\//, "/data/alembic/$1/") })) }));

// Jobs. Running ones move along with the clock.
const spec = (o) => Object.assign({ kind: "convert", level: 6, overwrite: false, rebuild: false, cluster_size: 0, lz4: false, lz4_profile: "auto", lz4_level: 9, lz4_runtime: "", lz4_unpack: false, zstd: false, zstd_level: 5, zstd_unpack: false, ampr_emu: "auto", delete_source: false, verify: true }, o);
const running = (id, s, stage, total, startPct, rate, elapsed0) => () => {
  const e = process.env.MOCK_FROZEN ? 0 : now() - T0; // frozen: for comparing two builds
  return { id, spec: s, state: "running", stage, done: Math.min(total, Math.round(total * startPct + rate * e)), total, created: mt, started: mt, finished: 0, error: "", result: null, elapsed: Math.round(elapsed0 + e), keeps_progress: true };
};
// Steps as the engine lists them (job_steps.cpp); `at` the current one, the
// overall figure from it and the stage's progress (every step an equal share).
const steps = (labels) => labels.map((label, i) => ({ id: "s" + i, label }));
const withSteps = (f, labels, at) => () => {
  const j = f(), n = labels.length, part = j.total ? j.done / j.total : 0;
  return Object.assign(j, { steps: steps(labels), step: j.state === "done" ? n : at, overall: j.state === "done" ? 1000 : Math.floor(1000 * (at + part) / n) });
};
const RUNNING_GAME = "Ember Lane";
const DUMPS = process.env.MOCK_DUMPS === "0" ? [] : [
  ...(process.env.MOCK_RUNNING_DUMP === "0" ? [] : [withSteps(running(8, spec({ game: GAMES[RUNNING_GAME][0], input: "/mnt/sandbox/pfsmnt/" + GAMES[RUNNING_GAME][0] + "-app0",
    output: "/data/homebrew/" + RUNNING_GAME + " [" + GAMES[RUNNING_GAME][0] + "].ffpkg", to: "ffpkg" }), "Writing UFS2 image", 27.2 * GB, 0.37, 140e6, 412),
    ["Wait for the game", "Decrypt executables", "Write the image"], 2)]),
  withSteps(() => ({ id: 9, spec: spec({ game: GAMES["Quiet Orbit"][0], input: "", output: "/mnt/usb0/homebrew/Quiet Orbit [" + GAMES["Quiet Orbit"][0] + "].exfat", to: "exfat" }),
    state: "queued", stage: "Waiting for the game to start", done: 0, total: 0, created: mt, started: 0, finished: 0, error: "", result: null, keeps_progress: true }),
  ["Wait for the game", "Decrypt executables", "Write the image"], 0),
  withSteps(() => ({ id: 10, spec: spec({ game: "next", input: "", output: "", output_dir: "/data/homebrew", to: "ffpkg" }),
    state: "queued", stage: "Waiting for a game to start", done: 0, total: 0, created: mt, started: 0, finished: 0, error: "", result: null, keeps_progress: true }),
  ["Wait for the game", "Decrypt executables", "Write the image"], 0),
];
// A dump that failed in its last step (the step list marks where).
if (process.env.MOCK_DUMPS !== "0") DUMPS.push(withSteps(() => ({ id: 11, spec: spec({ game: GAMES["Paper Kingdoms"][0], input: "", output: "/mnt/usb0/homebrew/Paper Kingdoms [" + GAMES["Paper Kingdoms"][0] + "].ffpkg", to: "ffpkg" }),
  state: "failed", stage: "Writing UFS2 image", done: 0, total: 0, created: mt, started: mt, finished: mt + 1800, error: "No space left on device", result: null }),
  ["Wait for the game", "Decrypt executables", "Write the image"], 2));
let LOCAL = [
  () => ({ id: 3, spec: spec({ input: "/data/homebrew/Paper Kingdoms", output: "/data/homebrew/Paper Kingdoms.ffpfsc", to: "ffpfsc" }), state: "done", stage: "Done", done: 1, total: 1, created: mt, started: mt, finished: mt + 3600, error: "", elapsed: 41,
    result: { from: "folder", to: "FFPFSC", output: "/data/homebrew/Paper Kingdoms.ffpfsc", method: "built a new exFAT image from the folder and compressed it", output_bytes: 1.3 * GB } }),
  () => ({ id: 4, spec: spec({ input: "/smb/nas/Neon Harbor.pkg", output: "/data/homebrew/Neon Harbor.ffpkg", to: "ffpkg" }), state: "done", stage: "Done", done: 1, total: 1, created: mt, started: mt, finished: mt + 7200, error: "", elapsed: 1514,
    result: { from: "FPKG", to: "FFPKG", output: "/data/homebrew/Neon Harbor.ffpkg", method: "built a new UFS2 image from the file tree", output_bytes: 27.9 * GB, ampr_emulator: "/data/homebrew/Neon Harbor.ffpkg" } }),
  withSteps(running(5, spec({ input: PCROOT + "/Glass Meridian.pkg", output: "/data/homebrew/Glass Meridian.ffpfsc", to: "ffpfsc" }), "Compressing PFSC", 54.0 * GB, 0.463, 160e6, 1121),
    ["Check the package", "Write the image", "Compress"], 2),
  ...DUMPS,
  () => ({ id: 6, spec: spec({ input: "/data/homebrew/Tidewalker.exfat", output: "/mnt/usb0/homebrew/Tidewalker.ffpfsc", to: "ffpfsc", level: 9 }), state: "paused", stage: "Paused", done: 0, total: 0, created: mt, started: 0, finished: 0, error: "", result: null, keeps_progress: true, checkpoint: { done: 24.1 * GB, total: 63.2 * GB } }),
  () => ({ id: 7, spec: spec({ input: "/data/homebrew/Echoes of Arden.exfat", output: "/smb/nas/Echoes of Arden.exfat", kind: "copy" }), state: "queued", stage: "", done: 0, total: 0, created: mt, started: 0, finished: 0, error: "", result: null }),
];
// The PC's own jobs, with paths as it sees them.
let REMOTE = [
  () => ({ id: 1, spec: spec({ input: "D:/Games/Mossback.ffpfsc", output: "/peer/" + SELF + "/mnt/usb0/homebrew/Mossback.ffpfsc", kind: "copy" }), state: "done", stage: "Done", done: 1, total: 1, created: mt, started: mt, finished: mt + 5400, error: "", elapsed: 66,
    result: { output: "/peer/" + SELF + "/mnt/usb0/homebrew/Mossback.ffpfsc", output_bytes: 8.2 * GB } }),
  running(2, spec({ input: "D:/Games/Ember Lane.pkg", output: "D:/Games/Ember Lane-zstd.exfat", to: "exfat", zstd: true }), "zstd pass 1", 31.5 * GB, 0.42, 380e6, 248),
];

const ICON_ART = {
  orbit: ["#1b1f4a", "#4a55c9", '<ellipse cx="256" cy="256" rx="190" ry="70" fill="none" stroke="#c9d3ff" stroke-width="14" opacity=".8"/><circle cx="256" cy="256" r="62" fill="#ffb44d"/><circle cx="420" cy="232" r="14" fill="#fff"/>'],
  hills: ["#16332a", "#3c7a55", '<circle cx="380" cy="150" r="34" fill="#f4f1dc"/><path d="M0 330 Q160 200 330 320 T512 300 V512 H0z" fill="#2f6b49"/><path d="M0 400 Q200 300 512 410 V512 H0z" fill="#1e4a33"/>'],
  harbor: ["#3a1c6b", "#1fb5d1", '<path d="M256 110 L330 330 H182z" fill="#22e0d0"/><rect x="0" y="330" width="512" height="182" fill="#0f6f8f" opacity=".7"/>'],
  towers: ["#6b3a1a", "#e09a4a", '<g fill="#3a1d10"><rect x="90" y="250" width="56" height="262"/><rect x="176" y="200" width="56" height="312"/><rect x="262" y="230" width="56" height="282"/><rect x="348" y="180" width="56" height="332"/></g><g fill="#c0392b"><path d="M90 250 l28 -50 28 50z"/><path d="M176 200 l28 -50 28 50z"/><path d="M262 230 l28 -50 28 50z"/><path d="M348 180 l28 -50 28 50z"/></g>'],
  sunset: ["#2c1d55", "#e0517a", '<circle cx="256" cy="250" r="96" fill="#ffd27a"/><g stroke="#ff8fa8" stroke-width="12"><path d="M0 360H512M0 400H512M0 440H512M0 480H512"/></g>'],
  waves: ["#0e3a63", "#7fd0f0", '<g fill="none" stroke="#e8f8ff" stroke-width="16" opacity=".85"><path d="M0 300 q64 -40 128 0 t128 0 t128 0 t128 0"/><path d="M0 370 q64 -40 128 0 t128 0 t128 0 t128 0"/><path d="M0 440 q64 -40 128 0 t128 0 t128 0 t128 0"/></g>'],
  ember: ["#2a0f0f", "#d8452c", '<path d="M256 90 C330 190 360 250 330 330 C310 390 200 400 180 330 C160 270 220 240 256 90z" fill="#ffb347"/><path d="M256 220 C290 280 300 320 270 360 C240 380 220 340 236 300z" fill="#fff1c1"/>'],
  glass: ["#0f2b3d", "#8fe3d6", '<g fill="#dffaf5" opacity=".75"><path d="M120 400 L256 110 L392 400z"/></g><path d="M256 110 L256 400" stroke="#0f2b3d" stroke-width="8"/><path d="M60 420 H452" stroke="#dffaf5" stroke-width="10"/>'],
  moss: ["#1f2e14", "#7aa63c", '<ellipse cx="256" cy="330" rx="170" ry="110" fill="#4c6b27"/><ellipse cx="256" cy="300" rx="150" ry="80" fill="#8fbf4a"/><circle cx="380" cy="300" r="12" fill="#1f2e14"/>'],
};
// The same art's colours as a small PNG (the console app reads only PNG):
// its gradient with a lighter disc in the middle.
const CRC = new Int32Array(256).map((_, n) => { let c = n; for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; return c; });
const crc32 = (buf) => { let c = -1; for (const b of buf) c = CRC[(c ^ b) & 255] ^ (c >>> 8); return (c ^ -1) >>> 0; };
const chunk = (type, data) => {
  const len = Buffer.alloc(4), crc = Buffer.alloc(4), td = Buffer.concat([Buffer.from(type), data]);
  len.writeUInt32BE(data.length); crc.writeUInt32BE(crc32(td));
  return Buffer.concat([len, td, crc]);
};
const iconPng = (art) => {
  const [a, b] = ICON_ART[art], N = 64, rgb = (h) => [1, 3, 5].map((i) => parseInt(h.slice(i, i + 2), 16));
  const ca = rgb(a), cb = rgb(b), raw = Buffer.alloc(N * (N * 3 + 1));
  for (let y = 0; y < N; y++) {
    raw[y * (N * 3 + 1)] = 0;
    for (let x = 0; x < N; x++) {
      const t = y / (N - 1), d = Math.hypot(x - N / 2, y - N / 2) < N / 5 ? 0.45 : 0;
      for (let k = 0; k < 3; k++) raw[y * (N * 3 + 1) + 1 + x * 3 + k] = Math.round((cb[k] * (1 - t) + ca[k] * t) * (1 - d) + 255 * d);
    }
  }
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(N, 0); ihdr.writeUInt32BE(N, 4); ihdr[8] = 8; ihdr[9] = 2;
  return Buffer.concat([Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]), chunk("IHDR", ihdr), chunk("IDAT", zlib.deflateSync(raw)), chunk("IEND", Buffer.alloc(0))]);
};
const iconSvg = (art) => {
  const [a, b, body] = ICON_ART[art];
  return `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 512 512"><defs><linearGradient id="g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="${b}"/><stop offset="1" stop-color="${a}"/></linearGradient></defs><rect width="512" height="512" fill="url(#g)"/>${body}</svg>`;
};

function browse(p) {
  if (p === "/" || !p) {
    return { path: "/", parent: null, entries: [
      ...SPACE.map((s) => ({ name: s.root, path: s.root, kind: "folder" })),
      ...SERVERS.map((s) => ({ name: PROTOCOL_LABEL[s.protocol] + ": " + s.name, path: s.path, kind: "folder", ftp: true, server: s.protocol })),
      ...PEER_DRIVES.map((d) => ({ name: d.engine + " · " + d.label, path: d.root, kind: "folder", peer: d.id })),
    ] };
  }
  const entries = DIRS[p];
  if (!entries) return null;
  const sp = SPACE.find((s) => p === s.root || p.startsWith(s.root + "/")) || PEER_DRIVES.find((s) => p.startsWith(s.root));
  return { path: p, parent: path.posix.dirname(p), entries, ...(sp ? { free: sp.free, total: sp.total } : {}) };
}

const DEFAULT_NAMES = ["{title} [{titleid}]", "{title} [{titleid}] [v{version}]", "{title} [{titleid}] [{format}]", "{titleid} - {title}", "{titleid}"]
  .map((pattern) => ({ pattern, spaces: "keep", letters: "keep" }));
let NAMES = DEFAULT_NAMES.slice();
const SAMPLE = { title: "Sample Game - Deluxe Edition", titleid: "ABCD12345", contentid: "UP0000-ABCD12345_00-SAMPLEGAME000000", version: "01.004.000", format: "FFPFSC", platform: "PS5", name: "Sample Game", ext: ".ffpfsc" };
function render(f, g) {
  let missing = false;
  const field = (all, name, mods) => {
    let v = g[name.toLowerCase().replace(/[_-]/g, "")];
    if (v === undefined) return all;
    if (!v) missing = true;
    for (const m of (mods || "").split(":").filter(Boolean)) v = m === "upper" ? v.toUpperCase() : m === "lower" ? v.toLowerCase() : m === "nospace" ? v.replace(/ /g, "") : /^\d+$/.test(m) ? v.slice(0, +m).trim() : v;
    return v;
  };
  const fill = (s) => s.replace(/\{(\w+)((?::\w+)*)\}|\[(\w+)((?::\w+)*)\]/g, (all, a, am, b, bm) => (a ? field(all, a, am) : (() => { const r = field(all, b, bm); return r; })()));
  let out = f.pattern.replace(/<([^<>]*)>/g, (all, inner) => { const was = missing; missing = false; const r = fill(inner); const drop = missing; missing = was; return drop ? "" : r; });
  out = fill(out).replace(/\s+/g, " ").trim();
  if (missing) return "";
  if (f.letters === "upper") out = out.toUpperCase(); else if (f.letters === "lower") out = out.toLowerCase();
  if (f.spaces !== "keep") out = out.replace(/ /g, f.spaces === "none" ? "" : f.spaces);
  return out + g.ext;
}
const namesJson = () => ({ formats: NAMES.map((f) => Object.assign({}, f, { sample: render(f, SAMPLE) })) });

function send(res, code, body, type) {
  res.writeHead(code, { "Content-Type": type || "application/json" });
  res.end(typeof body === "string" || Buffer.isBuffer(body) ? body : JSON.stringify(body));
}

http.createServer((req, res) => {
  const u = new URL(req.url, "http://x");
  const p = u.pathname, q = (k) => u.searchParams.get(k);
  let body = "";
  req.on("data", (c) => (body += c));
  req.on("end", () => {
    const json = body ? JSON.parse(body) : {};
    if (p === "/" || p === "/index.html") return send(res, 200, fs.readFileSync(process.env.MOCK_PAGE || REPO + "/build/web/index.html"), "text/html; charset=utf-8");
    const i18n = /^\/(i18n\.[a-z]+\.json)$/.exec(p);
    if (i18n && fs.existsSync(REPO + "/src/engine/web/" + i18n[1])) return send(res, 200, fs.readFileSync(REPO + "/src/engine/web/" + i18n[1]), "application/json; charset=utf-8");
    if (p === "/icon.svg" || p === "/favicon.ico") return send(res, 200, fs.readFileSync(REPO + "/assets/icon/alembic.svg"), "image/svg+xml");
    if (p === "/api/info") return send(res, 200, INFO);
    if (p === "/api/fs/space") return send(res, 200, SPACE);
    if (p === "/api/locations") return send(res, 200, LOCATIONS);
    // Adding a TLS server: the first try meets an unknown certificate (the trust dialog).
    if ((p === "/api/servers" && req.method === "POST") || (p.indexOf("/api/servers/") === 0 && req.method === "PUT")) {
      if (json.tls && !json.fingerprint) {
        const fp = "3F:A1:9C:07:52:E8:4B:D0:6E:21:9A:C4:7F:13:88:5B:E2:0D:C9:41:76:AF:3B:58:90:12:DE:64:A7:C5:2B:F8";
        return send(res, 400, { error: "the server's certificate is not trusted yet (SHA-256 " + fp + ")", certificate: fp });
      }
      return send(res, 200, { id: "new", path: "/ftp/new" });
    }
    if (p === "/api/servers" || p === "/api/ftp") return send(res, 200, SERVERS);
    if (p === "/api/peer-drives") return send(res, 200, PEER_DRIVES);
    if (p === "/api/peers") return send(res, 200, PEERS);
    if (p === "/api/deps") return send(res, 200, DEPS);
    if (p === "/api/images") return send(res, 200, IMAGES);
    if (p === "/api/pair/incoming") return send(res, 200, {});
    if (p === "/api/lang") return send(res, 200, {});
    // MOCK_APP_PACKAGE=1: the app installed from its package, a newer release out.
    if (process.env.MOCK_APP_PACKAGE && p.indexOf("/api/update") === 0) {
      if (p === "/api/update/app") MOCK_STATE.appPending = true;
      const pending = !!MOCK_STATE.appPending;
      return send(res, 200, {
        current: "0.8.2", state: "idle", error: "", checked: Math.floor(Date.now() / 1000), can_install: true,
        latest: { version: "0.8.2", notes: "", url: "https://github.com/" }, newer: false, searched: "no", payloads: [],
        app: { path: "/user/app/PPSA99594/app.pkg", image: true, kind: "package", version: "0.8.1", in_release: true, current: false },
        app_pending: pending,
      });
    }
    // The console's games (dumping).
    const byId = (id) => Object.keys(GAMES).find((k) => GAMES[k][0] === id);
    const gameJson = (t) => ({ title_id: GAMES[t][0], title: t, version: GAMES[t][1], icon: true });
    if (p === "/api/games/running") return send(res, 200, { games: [Object.assign(gameJson(RUNNING_GAME), { settled: true, pid: 4242, update: false })] });
    if (p === "/api/games/installed") {
      const active = LOCAL.map((f) => f()).filter((j) => j.spec.game && ["queued", "running", "paused"].includes(j.state));
      const games = Object.keys(GAMES).map((t) => {
        const ps4 = GAMES[t][3] === "ps4", job = active.find((j) => j.spec.game === GAMES[t][0]);
        return Object.assign(gameJson(t), { running: t === RUNNING_GAME, update: t === "Neon Harbor", dumpable: !ps4 }, ps4 ? { why: "PS4 games cannot be dumped yet" } : {}, job ? { job: job.id } : {});
      });
      const nj = active.find((j) => j.spec.game === "next");
      return send(res, 200, { games, next_job: nj ? nj.id : 0, supported: true });
    }
    if (p === "/api/games/info") { const t = byId(q("id")); return t ? send(res, 200, Object.assign(gameJson(t), { running: t === RUNNING_GAME })) : send(res, 404, { error: "no such game" }); }
    if (p === "/api/games/icon") { const t = byId(q("id")); return t ? send(res, 200, iconPng(GAMES[t][2]), "image/png") : send(res, 404, ""); }
    // Queueing: the job as the engine would list it (a dump's output named from its game).
    if (p === "/api/jobs" && req.method === "POST") {
      const id = 20 + LOCAL.length, t = json.game && json.game !== "next" ? byId(json.game) : null;
      const ext = { ffpfsc: ".ffpfsc", exfat: ".exfat", ffpkg: ".ffpkg", ffpfs: ".ffpfs", fpkg: ".pkg", folder: "" }[json.to] || "";
      const out = json.game === "next" ? "" : (json.output_dir || "/data/homebrew") + "/" + (json.output_name || (t ? t + " [" + GAMES[t][0] + "]" + ext : path.posix.basename(json.input || "") + ext));
      const labels = json.game ? ["Wait for the game", "Decrypt executables", "Write the image"] : ["Write the image"];
      const j = { id, spec: spec(Object.assign({}, json, { output: out })), state: "queued", stage: json.game ? (json.game === "next" ? "Waiting for a game to start" : "Waiting for the game to start") : "",
        done: 0, total: 0, created: now(), started: 0, finished: 0, error: "", result: null, steps: steps(labels), step: json.game ? 0 : -1, overall: 0 };
      LOCAL.push(() => j);
      return send(res, 201, j);
    }
    if (p === "/api/jobs" && !T0) T0 = now();
    if (p === "/api/jobs") return send(res, 200, LOCAL.map((f) => f()));
    // Clearing and removing finished jobs, here and on the paired PC.
    const finished = (f) => ["done", "failed", "cancelled", "interrupted"].includes(f().state);
    if (p === "/api/jobs/clear" && req.method === "POST") { LOCAL = LOCAL.filter((f) => !finished(f)); return send(res, 200, {}); }
    const del = /^\/api\/(peers\/([0-9a-f]+)\/)?jobs\/(\d+)$/.exec(p);
    if (del && req.method === "DELETE") {
      const n = Number(del[3]), keep = (f) => f().id !== n;
      if (del[2]) REMOTE = REMOTE.filter(keep); else LOCAL = LOCAL.filter(keep);
      return send(res, 200, {});
    }
    if (p === "/api/peers/jobs") return send(res, 200, REMOTE.map((f) => Object.assign(f(), { engine: { id: PC, name: "Living room PC" } })));
    if (p === "/api/browse") { const b = browse(q("path")); return b ? send(res, 200, b) : send(res, 404, { error: "no such folder" }); }
    if (p === "/api/meta") {
      const t = titleOf(q("path"));
      if (!t) return send(res, 404, { error: "not a game" });
      const [id, v, , platform] = GAMES[t];
      return send(res, 200, { title: t, title_id: id, content_id: "UP0000-" + id + "_00-0000000000000000", version: v, icon: true, platform: platform || "ps5", packs: PACKS[q("path")] || "" });
    }
    if (p === "/api/icon") { const t = titleOf(q("path")); return t ? send(res, 200, iconSvg(GAMES[t][2]), "image/svg+xml") : send(res, 404, ""); }
    if (p === "/api/inspect") {
      const ip = q("path"), t = titleOf(ip), kind = (Object.values(DIRS).flat().find((e) => e.path === ip) || {}).kind;
      const fmt = { exfat: "exFAT", ffpkg: "FFPKG (UFS2)", ffpfsc: "FFPFSC", ffpfs: "FFPFS (PFS)", fpkg: "FPKG", folder: "folder" }[kind] || "folder";
      return send(res, 200, { path: ip, format: fmt, title_id: t ? GAMES[t][0] : "", files: 3184, bytes: 61.9 * GB, lz4_packed: PACKS[ip] === "lz4", zstd_packed: PACKS[ip] === "zstd", lz4_profile: "scan", engine: "" });
    }
    // Rename formats: a rough stand-in for name_formats.cpp (fields, :upper/:lower, < >, spaces and letters).
    if (p === "/api/names" && req.method === "POST") { NAMES = json.reset ? DEFAULT_NAMES.slice() : json.formats; return send(res, 200, namesJson()); }
    if (p === "/api/names") return send(res, 200, namesJson());
    if (p === "/api/names/preview") {
      const bad = (json.pattern.match(/\{(\w+)/g) || []).map((x) => x.slice(1)).find((n) => !(n.toLowerCase().replace(/[_-]/g, "") in SAMPLE));
      return send(res, 200, bad ? { error: "unknown field " + bad + ": use title, titleid, contentid, version, format, platform or name" } : { name: render(json, SAMPLE) });
    }
    if (p === "/api/names/apply") {
      return send(res, 200, { results: (json.paths || []).map((sp) => {
        const t = titleOf(sp), e = Object.values(DIRS).flat().find((x) => x.path === sp) || {};
        if (!t) return { path: sp, name: "", warning: "", fitted: "" };
        const ext = e.kind === "folder" ? "" : (/\.[^.]+$/.exec(sp) || [""])[0];
        const g = { title: t, titleid: GAMES[t][0], contentid: "UP0000-" + GAMES[t][0] + "_00-0000000000000000", version: GAMES[t][1], format: { fpkg: "PKG", folder: "" }[e.kind] ?? (e.kind || "").toUpperCase(), platform: (GAMES[t][3] || "ps5").toUpperCase(), name: t, ext };
        return { path: sp, name: render(json, g), warning: "", fitted: "" };
      }) });
    }
    if (p === "/api/names/suggest") {
      const sp = q("path"), t = titleOf(sp), e = Object.values(DIRS).flat().find((x) => x.path === sp) || {};
      if (!t) return send(res, 200, { suggestions: [] });
      const ext = e.kind === "folder" ? "" : (/\.[^.]+$/.exec(sp) || [""])[0];
      const g = { title: t, titleid: GAMES[t][0], contentid: "UP0000-" + GAMES[t][0] + "_00-0000000000000000", version: GAMES[t][1], format: { fpkg: "PKG", folder: "" }[e.kind] ?? (e.kind || "").toUpperCase(), platform: (GAMES[t][3] || "ps5").toUpperCase(), name: t, ext };
      const seen = new Set([path.posix.basename(sp)]);
      return send(res, 200, { suggestions: NAMES.map((f) => ({ name: render(f, g), pattern: f.pattern, warning: "" })).filter((x) => x.name && !seen.has(x.name) && seen.add(x.name)) });
    }
    if (p === "/api/plan" && json.game) {
      // A dump: the next game's output is known only when it starts.
      if (json.game === "next") return send(res, 200, spec(json));
      const t = byId(json.game), ext = { ffpfsc: ".ffpfsc", exfat: ".exfat", ffpkg: ".ffpkg", ffpfs: ".ffpfs", fpkg: ".pkg", folder: "" }[json.to] || "";
      if (!t) return send(res, 404, { error: "no game " + json.game + " on this console" });
      return send(res, 200, Object.assign({}, spec(json), { output: json.output_dir + "/" + (json.output_name || t + " [" + json.game + "]" + ext), needs: [], warnings: [] },
        t === RUNNING_GAME ? { ampr_needed: true, ships_emulator: false } : {}));
    }
    if (p === "/api/plan") {
      const ext = { ffpfsc: ".ffpfsc", exfat: ".exfat", ffpkg: ".ffpkg", ffpfs: ".ffpfs", fpkg: ".pkg", folder: "" }[json.to] || "";
      const name = json.output_name || path.posix.basename(json.input || "").replace(/\.[a-z]+$/, "") + ext;
      const dir = json.output_dir || path.posix.dirname(json.input || "/");
      // One game has a ShadowMount+ backport (install plans list it, and plans to FPKG).
      const bp = titleOf(json.input || "") === "Quiet Orbit" && (json.kind === "install" || json.to === "fpkg")
        ? { backports: ["/data/homebrew/backports/" + GAMES["Quiet Orbit"][0]] } : {};
      // Installed, an image or folder ShadowMount+ mounts from where it is can be hidden;
      // that game carries the AMPR emulator, which an install leaves out unless kept.
      const inst = json.kind === "install" || json.to === "fpkg";
      const sees = inst && /^\/(data\/homebrew|mnt\/(usb\d|ext\d))\//.test(json.input || "") && !/\/\./.test(json.input || "") && !/\.pkg$/.test(json.input || "")
        ? { shadowmount_sees: true } : {};
      const carries = json.kind === "install" && json.ampr && titleOf(json.input || "") === "Quiet Orbit" ? { ships_emulator: true } : {};
      return send(res, 200, Object.assign({}, spec(json), { output: dir + "/" + name, needs: [], ampr_needed: true, ships_emulator: false, warnings: [] },
        UNSIGNED[json.input] ? { unsigned_executables: UNSIGNED[json.input] } : {}, bp, sees, carries));
    }
    send(res, 404, { error: "not found" });
  });
}).listen(PORT, "127.0.0.1", () => console.log("mock on http://127.0.0.1:" + PORT));
