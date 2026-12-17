// SPDX-License-Identifier: GPL-3.0-or-later
// The Convert dialog, in steps: Format (and asset packs), Options, Where,
// Afterwards, Review (steps with nothing to choose are left out). □ queues from any step.
// Several games (a selection in Files) share the choices and get a job each.
// A dump (openDump) is the same dialog for a game of the console's: its
// source is the game, not a path, and nothing is deleted, hidden or installed.
import { useEffect, useState } from "preact/hooks";
import type { Dep, Entry, Inspect, Plan, Job } from "../api/types";
import { api } from "../api/client";
import { cachedMeta } from "../api/meta";
import { PlatformPill } from "../components/PlatformPill";
import { info, peers, locations } from "../state/engine";
import { rootOf, serverOf, onServerText, driveName, shownPath, peerDriveOf, hereName } from "../state/paths";
import { refreshJobs } from "../state/jobs";
import { gameIconUrl, versionText, loadInstalled } from "../state/games";
import { isHiddenName } from "../lib/kinds";
import { base, bytes, dir } from "../lib/format";
import { store } from "../lib/storage";
import { t, tMsg, plural, placeLabel } from "../lib/i18n";
import { ChoiceRow, SwitchRow } from "../components/Rows";
import { EntryIco, Ico } from "../components/Icons";
import { Sheet, openOverlay, closeOverlay } from "../components/Overlay";
import { choose, type ChoiceItem } from "../components/Dialogs";
import { toast } from "../components/Toasts";
import { goBack, showTab } from "../input/history";
import { stopSelecting } from "../state/selection";
import { openDest } from "./FolderPicker";
import { getNeeds } from "./getNeeds";
import { focusFirst } from "../input/focus";

// In the order Convert shows them: ShadowMount+'s default first.
export const FORMATS = [
  { value: "ffpkg", label: "FFPKG", hint: "UFS2 image · ShadowMount+'s default" },
  { value: "exfat", label: "exFAT", hint: "Plain image · loads fastest; for games that misbehave" },
  { value: "ffpfsc", label: "FFPFSC", hint: "Compressed image · smallest; big games may stutter" },
  { value: "ffpfs", label: "FFPFS", hint: "PFS image · experimental in ShadowMount+" },
  { value: "fpkg", label: "FPKG", hint: "Package to install on the console" },
  { value: "folder", label: "Folder", hint: "Loose files" },
];

export function rememberFolder(path: string) {
  if (locations.value.some((l) => l.path === path)) return;
  store.set("recent", [path].concat((store.get<string[]>("recent") || []).filter((p) => p !== path)).slice(0, 5));
}
function destLabel(v: string) {
  if (!v) return t("Next to the source");
  const l = locations.value.filter((x) => x.path === v)[0];
  return l ? placeLabel(l.label) : shownPath(v);
}

// What the dialog's buttons do, set by the open dialog: □ queues from any
// step, ○ goes a step back (false on the first: the dialog closes).
interface Control { go: () => void; back: () => boolean }

export function openConvert(entry: Entry | Entry[]) {
  const ctl: Control = { go: () => {}, back: () => false };
  const entries = Array.isArray(entry) ? entry : [entry];
  openOverlay<string>(() => <Convert entries={entries} ctl={ctl} />,
    { hints: [["dpad", t("Move, change")], ["x", t("Choose")], ["o", t("Back"), goBack], ["s", t("Add to queue"), () => ctl.go()]],
      onSquare: () => ctl.go(), onBack: () => ctl.back() })
    .then((v) => { if (v === "deps") showTab("deps"); });
}

// A dump's game: a title ID ("next": the next game that starts).
export interface DumpGame { id: string; title: string; version: string; icon: boolean; running: boolean }

export function openDump(game: DumpGame) {
  const ctl: Control = { go: () => {}, back: () => false };
  // Stands in for a source: a kind that is no format, so every format is a conversion.
  const entry: Entry = { name: game.title || game.id, path: "game:" + game.id, kind: "file" };
  openOverlay<string>(() => <Convert entries={[entry]} ctl={ctl} dump={game} />,
    { hints: [["dpad", t("Move, change")], ["x", t("Choose")], ["o", t("Back"), goBack], ["s", t("Add to queue"), () => ctl.go()]],
      onSquare: () => ctl.go(), onBack: () => ctl.back() })
    .then((v) => { if (v === "deps") showTab("deps"); });
}

// The plan usually comes back at once; past these many seconds the footer says why the button waits.
const PLAN_SLOW = 2, PLAN_LATE = 60;
function waitText(waited: number, ready: boolean): string {
  if (ready || waited < PLAN_SLOW) return "";
  if (waited < PLAN_LATE) return t("Reading the source… ({n} s)", { n: waited });
  return t("The engine hasn't answered for {n} s. It may be busy with the disk; this keeps waiting, or cancel and try again.", { n: waited });
}

function initialDest(entry: Entry, dump: boolean): string {
  let d = store.get<string>(dump ? "dumpDest" : "dest") || "";
  // A shared file (or a dump) has no folder next to it: it goes to a place here.
  if ((entry.shared || dump) && !d) d = (locations.value.filter((l) => !l.peer && !l.ftp)[0] || { path: "" }).path || "";
  if (d && !rootOf(d) && !serverOf(d)) d = "";
  return d;
}

// A game's own format: converting to it is no conversion (unless its packs change).
const formatOf = (e: Entry) => (e.game ? "folder" : e.kind);
const formatLabel = (v: string) => (FORMATS.find((f) => f.value === v) || { label: v }).label;

// Asks for each path, two at a time; resolves with the answers (or errors) by path.
function eachPath<T>(paths: string[], ask: (p: string) => Promise<T>): Promise<{ ok: Record<string, T>; err: Record<string, string> }> {
  const ok: Record<string, T> = {}, err: Record<string, string> = {};
  let next = 0;
  const worker = (): Promise<void> => {
    if (next >= paths.length) return Promise.resolve();
    const p = paths[next++];
    return ask(p).then((v) => { ok[p] = v; }, (e) => { err[p] = tMsg(e.message); }).then(worker);
  };
  return Promise.all([worker(), worker()]).then(() => ({ ok, err }));
}

// The choices the last conversion was queued with (issue #6): the next one
// starts from them. Never the source's deletion nor its check (that one
// always starts on), and never unpacking (it depends on the game); a format
// the games already are falls back to the default.
interface LastConvert {
  to?: string; level?: number; pkgComp?: string; profile?: string; lz4Level?: number; packs?: Packs; zstdLevel?: number;
  ampr?: boolean; bc1?: boolean; install?: boolean; keepPkg?: boolean; keepAmpr?: boolean;
}
const DEFAULTS = { level: 6, pkgComp: "stored", profile: "auto", lz4Level: 9, zstdLevel: 5, ampr: true, bc1: false, verify: true, keepPkg: false, keepAmpr: false };
const oneOf = <T,>(v: T | undefined, list: T[], fallback: T): T => (v !== undefined && list.indexOf(v) >= 0 ? v : fallback);

// The steps, in order; one with nothing to choose for the current choices is left out.
type Step = "format" | "options" | "where" | "after" | "review";
const STEP_LABEL: Record<Step, string> = { format: "Format", options: "Options", where: "Where", after: "Afterwards", review: "Review" };
// Asset packs: the game's own ("none", "lz4", "zstd") or mixed (several games, some packed).
type Packs = "none" | "lz4" | "zstd";

function Convert(props: { entries: Entry[]; ctl: Control; dump?: DumpGame }) {
  const entries = props.entries, entry = entries[0], many = entries.length > 1;
  const dump = props.dump || null, next = !!dump && dump.id === "next";
  const m = cachedMeta(entry);
  const metas = entries.map(cachedMeta);
  const anyPs4 = metas.some((x) => !!x && x.platform === "ps4");
  const anyShared = entries.some((e) => !!e.shared);
  const noBeside = anyShared || !!dump; // no "next to the source" (a dump's source is the game)
  const rt = info.value ? info.value.lz4_runtime : null;
  // ShadowMount+'s default, unless the game already is one.
  const firstTo = entries.every((e) => e.kind === "ffpkg") ? "exfat" : "ffpkg";
  const [lastConv] = useState<LastConvert | null>(() => store.get<LastConvert>("convertLast"));
  const [remembered, setRemembered] = useState(!!lastConv);
  const L: LastConvert = lastConv || {};
  // The last format, unless opened as Install… or the games already are it.
  const lastTo = L.to && FORMATS.some((f) => f.value === L.to) && !entries.every((e) => formatOf(e) === L.to) ? L.to : "";
  const [to, setTo] = useState(lastTo || firstTo);
  // A format chosen on a card (or the last one) stays; until then, changing the packs keeps the game's own format.
  const [picked, setPicked] = useState(!!lastTo);
  const [step, setStep] = useState<Step>("format");
  const [installWant, setInstall] = useState(!!L.install);
  const [keepPkg, setKeepPkg] = useState(!!L.keepPkg);
  // Installed, the game's ShadowMount+ backports go too (on by default; shown when it has one).
  const [dropBp, setDropBp] = useState(true);
  // ...and an image ShadowMount+ mounts from where it is gets hidden, or it keeps mounting it over the installed game (on by default).
  const [hideInst, setHideInst] = useState(true);
  const [dest, setDest] = useState(() => initialDest(entry, !!dump));
  // What each source is (format, size, packs), and the ones that could not be read.
  // (A dump has nothing to read: the game is read once it runs.)
  const [inspects, setInspects] = useState<{ ok: Record<string, Inspect>; err: Record<string, string> } | null>(dump ? { ok: {}, err: {} } : null);
  const inspect = inspects ? inspects.ok[entry.path] || null : null;
  const problem = !inspects ? null : many ? (Object.keys(inspects.ok).length ? null : inspects.err[entry.path] || null) : inspects.err[entry.path] || null;
  const [level, setLevel] = useState(oneOf(L.level, [1, 6, 9], DEFAULTS.level));
  // Not brought back from the last conversion: Kraken packages do not start on the console yet.
  const [pkgComp, setPkgComp] = useState(DEFAULTS.pkgComp);
  const [profile, setProfile] = useState(() => oneOf(L.profile, ["auto", "scan"].concat((info.value ? info.value.lz4_profiles : []).map((p) => p.id)), DEFAULTS.profile));
  const [lz4Level, setLz4Level] = useState(oneOf(L.lz4Level, [1, 9, 12], DEFAULTS.lz4Level));
  const [packsWant, setPacks] = useState<Packs | "">(oneOf<Packs | "">(L.packs, ["lz4", "zstd"], "")); // "": as the game is
  const [zstdLevel, setZstdLevel] = useState(oneOf(L.zstdLevel, [1, 5, 19], DEFAULTS.zstdLevel));
  const [ampr, setAmpr] = useState(L.ampr !== undefined ? !!L.ampr : DEFAULTS.ampr);
  const [bc1Want, setBc1] = useState(!!L.bc1); // smaller home-screen pictures (opt-in)
  // A package keeps an AMPR emulator the game carries (issue #7: left out by default).
  const [keepAmpr, setKeepAmpr] = useState(!!L.keepAmpr);
  const [verify, setVerify] = useState(DEFAULTS.verify);
  const [delWant, setDel] = useState(false);
  const [hideWant, setHide] = useState(!!store.get("hideSource"));
  const [name, setName] = useState("");
  const [over, setOver] = useState(false);
  // The game's update, merged into it (one game, not several; never remembered).
  const [upd, setUpd] = useState("");
  // Which engine does the work (Settings > Other engines); the source and the output can be on any.
  // Only engines that answer right now: an offline one can't take the job.
  const paired = ((peers.value && peers.value.engines) || []).filter((e) => e.paired && e.reachable);
  const onChoices = [{ value: "", label: t("This engine") }].concat(paired.map((e) => ({ value: e.id, label: e.name })));
  const [whereWant, setWhere] = useState(() => store.get<string>("convertOn") || "");
  // An engine that went offline (or was the last choice) falls back to this one.
  const where = onChoices.some((c) => c.value === whereWant) ? whereWant : "";
  const whereHidden = !paired.length || anyShared || !!dump; // a dump runs where its game is
  // The engine's plans and the choices they were made for: queueing uses them as they are.
  const [planned, setPlanned] = useState<{ key: string; plans: Record<string, Plan>; errs: Record<string, string> } | null>(null);
  const [waited, setWaited] = useState(0); // seconds without an answer to the latest plan request
  const [msg, setMsg] = useState<{ text: string; err: boolean }>({ text: "", err: false });
  const [busy, setBusy] = useState(false);

  // The packs the games have now: one kind for all, or "mixed" (left as they are).
  const packsOf = (e: Entry): Packs => {
    const i = inspects && inspects.ok[e.path];
    return i && i.lz4_packed ? "lz4" : i && i.zstd_packed ? "zstd" : "none";
  };
  const nowPacks: Packs | "mixed" = entries.map(packsOf).reduce<Packs | "mixed">((a, b, i) => (i === 0 || a === b ? b : "mixed"), "none");
  // zstd packs are for PS5 games in a folder or an image.
  const target = to;
  // A clean package (issue #7): installed, the game reads with the console's own
  // APR, so the AMPR emulator it carries is left out and its packs unpacked.
  const clean = target === "fpkg" && !anyPs4 && !keepAmpr;
  const packChoices: Packs[] = nowPacks === "mixed" || clean ? [] : (["none", "lz4"] as Packs[]).concat(!anyPs4 && target !== "fpkg" ? ["zstd"] : []);
  const packsShown = packChoices.length > 0;
  const wanted = packsWant || nowPacks;
  const packs: Packs | "mixed" = nowPacks === "mixed" ? "mixed" : clean ? "none" : packChoices.indexOf(wanted as Packs) >= 0 ? wanted : nowPacks;
  const lz4 = packs === "lz4" && nowPacks !== "lz4", zstd = packs === "zstd" && nowPacks !== "zstd";
  const unpack = nowPacks === "lz4" && packs === "none", zunpack = nowPacks === "zstd" && packs === "none";
  const packsChange = lz4 || zstd || unpack || zunpack;
  // A PS5 package can go straight to the console's installer (then it is deleted).
  const installable = target === "fpkg" && !!info.value && info.value.platform === "ps5" && !anyPs4 && !dump;
  // An update merges into one game picked in Files (a dump's tree has its update already).
  const updShown = !many && !dump;
  const update = updShown ? upd : "";
  // A source an update was merged into is never deleted (the output is a different game version).
  const del = !anyShared && !dump && !update && delWant && !(installable && installWant);
  // The source's own format is no conversion, except when its packs change.
  // Several games: a game already in the target format is left out.
  const formats = entries.map(formatOf), oneFormat = formats.every((f) => f === formats[0]) ? formats[0] : null;
  const work = entries.filter((e) => formatOf(e) !== target || packsChange || !!update);
  const skipped = entries.filter((e) => work.indexOf(e) < 0);
  const hideHiddenFor = (e: Entry) => e.kind === "fpkg" || isHiddenName(e.name) || del || target === "fpkg" || !!e.shared || !!dump;
  const hideHidden = entries.every(hideHiddenFor);
  const amprHidden = target === "fpkg" || packs === "lz4" || packs === "zstd"; // packs bring their emulator anyway
  const bc1 = bc1Want && !anyPs4; // PS4 games have no DDS pictures
  // A dump names its game, not an input (the engine reads the game's tree), and has nothing to do afterwards.
  const specFor = (e: Entry) => dump ? {
    kind: "convert", game: dump.id, to: target, output_dir: dest, output_name: next ? "" : name.trim(), level, pkg_compression: pkgComp,
    lz4, lz4_profile: profile, lz4_level: lz4Level, ...(zstd ? { zstd, zstd_level: zstdLevel } : {}), overwrite: over,
    ampr_emu: ampr ? "auto" : "off", ...(bc1 ? { bc1_pictures: true } : {}), ...(target === "fpkg" && keepAmpr ? { keep_ampr_emu: true } : {}),
  } : ({
    input: e.path, to: target, output_dir: dest, output_name: many ? "" : name.trim(), level, pkg_compression: anyPs4 ? "stored" : pkgComp,
    install_after: installable && installWant, keep_package: keepPkg, lz4, lz4_unpack: unpack,
    lz4_profile: profile, lz4_level: lz4Level, delete_source: del,
    ...(zstd || zunpack ? { zstd, zstd_level: zstdLevel, zstd_unpack: zunpack } : {}), verify, overwrite: over,
    ampr_emu: ampr ? "auto" : "off", hide_source: !hideHiddenFor(e) && hideWant && !del,
    ...(bc1 ? { bc1_pictures: true } : {}), ...(target === "fpkg" && keepAmpr ? { keep_ampr_emu: true } : {}),
    ...(update ? { update } : {}),
  });
  const specs = work.map(specFor);
  // Plans are kept by the source's path (a dump's stands-in path).
  const keyOf = (i: number) => work[i].path;
  const specKey = JSON.stringify(specs);
  // Only plans for the current choices count; older ones still name the outputs while the new ones load.
  const plans = planned ? planned.plans : {}, planErrs = planned ? planned.errs : {};
  const plan = plans[entry.path] || null;
  const nothing = !work.length ? t("Already {format}: choose other asset packs, or another format.", { format: formatLabel(target) }) : null;
  const planErr = nothing || (!planned || planned.key !== specKey ? null
    : many ? (Object.keys(planned.plans).length ? null : t("None of these can be converted this way.")) : planErrs[entry.path] || null);
  const planReady = !!planned && planned.key === specKey && !planErr && work.length > 0;

  useEffect(() => {
    if (!dump) eachPath(entries.map((e) => e.path), (p) => api<Inspect>("GET", "/api/inspect?path=" + encodeURIComponent(p))).then(setInspects);
  }, []);
  // The engine's plan for these choices: the output's name, what it needs, warnings.
  // A slow engine (busy disk, a big package read for the first time) must not
  // look like a dead dialog: count the wait and say so.
  useEffect(() => {
    if (!specs.length) return;
    let live = true, ticker = 0;
    const key = specKey, started = Date.now();
    setWaited(0);
    const timer = setTimeout(() => {
      ticker = setInterval(() => { if (live) setWaited(Math.floor((Date.now() - started) / 1000)); }, 1000) as unknown as number;
      const bySource: Record<string, unknown> = {};
      specs.forEach((sp, i) => { bySource[keyOf(i)] = sp; });
      eachPath(Object.keys(bySource), (p) => api<Plan>("POST", "/api/plan", bySource[p])).then((r) => {
        if (!live) return; // the choices changed meanwhile: a newer request is on its way
        setPlanned({ key, plans: r.ok, errs: r.err }); setMsg({ text: "", err: false });
      }).then(() => { clearInterval(ticker); if (live) setWaited(0); });
    }, 150);
    return () => { live = false; clearTimeout(timer); clearInterval(ticker); };
  }, [specKey]);

  async function go() {
    if (busy || !planReady || problem) return;
    // The games the engine has a plan for (the others say why in the list).
    const ready = specs.map((sp, i) => ({ sp, key: keyOf(i) })).filter((x) => !!planned!.plans[x.key])
      .map((x) => backportShown && dropBp && hasBackport(planned!.plans[x.key]) ? { sp: { ...x.sp, remove_backport: true }, key: x.key } : x)
      .map((x) => hideInstShown && hideInst && seen(planned!.plans[x.key]) ? { sp: { ...x.sp, hide_source: true }, key: x.key } : x);
    setBusy(true);
    try {
      const on = whereHidden ? "" : where, engine = paired.find((e) => e.id === on);
      // Components are the converting engine's own: only this engine's are fetched from here.
      if (!on) {
        const needs: Dep[] = [];
        for (const x of ready) for (const d of planned!.plans[x.key].needs || []) if (!needs.some((y) => y.id === d.id)) needs.push(d);
        if (!await getNeeds({ output: "", needs }, "This conversion needs {name}, which isn't downloaded yet.")) {
          setMsg({ text: t("Not queued: a component is needed."), err: false }); return;
        }
      }
      const jobs: Job[] = [];
      const failed: string[] = [];
      for (const { sp, key } of ready) {
        try { jobs.push(on ? await api<Job>("POST", "/api/peers/" + encodeURIComponent(on) + "/jobs", sp) : await api<Job>("POST", "/api/jobs", sp)); }
        catch (e: any) { if (!many) throw e; failed.push(base(key) + ": " + tMsg(e.message)); }
      }
      if (!jobs.length) { setMsg({ text: failed[0] || "", err: true }); return; }
      // A dump's folder is remembered apart: Convert keeps "next to the source" and its engine.
      if (dump) store.set("dumpDest", dest);
      else { store.set("dest", dest); store.set("convertOn", on); }
      const kept: LastConvert = { to: target, level, pkgComp, profile, lz4Level, zstdLevel, ampr, bc1: bc1Want, keepPkg };
      if (packsWant === "lz4" || packsWant === "zstd") kept.packs = packsWant;
      if (keepAmprShown ? keepAmpr : L.keepAmpr) kept.keepAmpr = true; // the switch shows again while it is on
      // Installing is remembered only from a conversion to FPKG that offered it.
      if (installable) kept.install = installWant;
      else if (L.install !== undefined) kept.install = L.install;
      store.set("convertLast", kept);
      closeOverlay(true);
      // A next-game dump has no output yet: its placeholder.
      const what = next ? t("Next game that starts") : jobs.length === 1 ? base(jobs[0].spec.output) : plural(jobs.length, "{n} job", "{n} jobs");
      if (dump) loadInstalled();
      toast(engine ? t("Queued on {engine}: {name}", { engine: engine.name, name: what }) : t("Queued: {name}", { name: what }), "ok");
      if (failed.length) toast(failed.length > 1 ? t("{first} (and {n} more)", { first: failed[0], n: failed.length - 1 }) : failed[0], "bad");
      if (many) stopSelecting();
      refreshJobs(true);
    } catch (e: any) { setMsg({ text: tMsg(e.message), err: true }); }
    finally { setBusy(false); }
  }

  // The game's update: none, or a dump folder, image or package chosen in the picker.
  async function pickUpdate() {
    let v = await choose<string>(t("Game update"), [
      { label: t("None"), sub: t("Convert the game as it is"), value: "", selected: !upd },
      ...(upd ? [{ label: base(upd), sub: shownPath(upd), value: upd, selected: true }] : []),
      { label: t("Choose the update…"), value: "__pick" },
    ]);
    if (v === "__pick") v = await openDest(null, "update", upd ? dir(upd) : dir(entry.path));
    if (v != null) setUpd(v);
  }

  async function pickDest() {
    const items: ChoiceItem<string>[] = noBeside ? [] : [{ label: many ? t("Next to each source") : t("Next to the source"), value: "", selected: dest === "" }];
    // This engine's places and recent folders, then each paired engine's under its name.
    const here = hereName();
    const groups: { who: string; list: ChoiceItem<string>[] }[] = [{ who: here, list: [] }];
    const groupOf = (who: string) => groups.find((g) => g.who === who) || (groups.push({ who, list: [] }), groups[groups.length - 1]);
    const onEngine = (p: string) => { const s = shownPath(p); const i = s.indexOf(": "); return p.indexOf("/peer/") === 0 && i > 0 ? s.slice(i + 2) : s; };
    for (const l of locations.value) groupOf(l.peer ? l.engine! : here).list.push({ label: placeLabel((l.peer ? l.place! : l.label).replace(/ · homebrew.*$/, " · homebrew")), sub: onEngine(l.path), value: l.path, selected: dest === l.path });
    for (const p of (store.get<string[]>("recent") || []).filter((p) => rootOf(p) && !locations.value.some((l) => l.path === p))) {
      const pd = peerDriveOf(p);
      groupOf(pd ? pd.engine : here).list.push({ label: base(p), sub: onEngine(p), value: p, selected: dest === p });
    }
    const shown = groups.filter((g) => g.list.length);
    for (const g of shown) {
      if (shown.length > 1) items.push({ heading: g.who });
      items.push(...g.list);
    }
    items.push({ label: t("Choose a folder…"), value: "__pick" });
    let v = await choose(t("Save to"), items);
    if (v === "__pick") v = await openDest(null, "pick", dest || (dump ? "/data" : dir(entry.path)));
    if (v != null) { setDest(v); if (v) rememberFolder(v); }
  }

  const profiles = [{ value: "auto", label: t("Automatic") }].concat((info.value ? info.value.lz4_profiles : []).map((p) => ({ value: p.id, label: p.label }))).concat([{ value: "scan", label: t("Scan (untested)") }]);
  const rtNote = rt && !rt.present ? <div class="note">{t("No ampr_emu runtime yet: only games that ship it can be packed.") + " "}
      <a href="#" onClick={(ev) => { ev.preventDefault(); closeOverlay("deps"); }}>{t("Get it in Components")}</a></div>
    : rt && !rt.pinned ? <div class="note">{t("The runtime file is not the pinned ampr_emu 0.4.2.1 build.")}</div> : null;
  // LZ4 packs inside an FFPFSC work, but the console then undoes zlib and LZ4.
  const lz4NoteShown = target === "ffpfsc" && packs === "lz4";
  const firstPlan = plan || plans[Object.keys(plans)[0]] || null;
  // Where the output goes: the plan's, or (a next-game dump, named only when a game starts) its folder.
  const outRef = firstPlan ? firstPlan.output || (dump ? dest : "") : "";
  const r: any = outRef ? rootOf(outRef) : null;
  const need = work.reduce((n, e) => n + (inspects && inspects.ok[e.path] ? inspects.ok[e.path].bytes : 0), 0);
  const outSpace = !outRef ? "" : r ? t("{size} free on {drive}", { size: bytes(r.free), drive: driveName(r.root) })
      + (need ? " · " + (many ? t("the games are {size} unpacked", { size: bytes(need) }) : t("the game is {size} unpacked", { size: bytes(need) })) : "")
    : serverOf(outRef) ? onServerText(serverOf(outRef)!) : "";
  const warnings = plan && plan.warnings ? plan.warnings : [];
  const unsignedN = plan && plan.unsigned_executables ? plan.unsigned_executables : 0;
  const anyUnsigned = many && Object.keys(plans).some((k) => !!plans[k].unsigned_executables);
  const amprNeeded = many ? Object.keys(plans).some((k) => !!plans[k].ampr_needed) : !!plan && !!plan.ampr_needed;
  // A dump of a game not running yet (or of the next game): whether it needs
  // the emulator is known only once it runs, so the choice is offered anyway.
  const amprUnknown = !!dump && !(plan && plan.ampr_needed !== undefined);
  const amprShown = !amprHidden && (amprNeeded || amprUnknown);
  // A package of a game that carries an AMPR emulator or its packs: leave them out, or keep them.
  const carries = (p: Plan | undefined) => !!p && (!!p.ships_emulator || !!p.lz4_packs || !!p.zstd_packs);
  const carriesEmu = (many ? Object.keys(plans).some((k) => carries(plans[k])) : carries(plan || undefined)) || (nowPacks !== "none" && nowPacks !== "mixed");
  const keepAmprShown = target === "fpkg" && !anyPs4 && !dump && (carriesEmu || keepAmpr);
  const needs: Dep[] = [];
  for (const k of Object.keys(plans)) for (const d of plans[k].needs || []) if (!needs.some((x) => x.id === d.id)) needs.push(d);

  // What each step holds; empty ones are left out.
  const compShown = target === "ffpfsc" || (target === "fpkg" && !anyPs4);
  const installShown = installable;
  // The backports are this engine's: not offered when another engine converts.
  const hasBackport = (p?: Plan | null) => !!p && !!p.backports && p.backports.length > 0;
  const backportShown = installable && installWant && (whereHidden || !where) && Object.keys(plans).some((k) => hasBackport(plans[k]));
  const seen = (p?: Plan | null) => !!p && !!p.shadowmount_sees;
  const hideInstShown = installable && installWant && (whereHidden || !where) && Object.keys(plans).some((k) => seen(plans[k]));
  const delShown = !anyShared && !dump && !update && !(installable && installWant);
  const has: Record<Step, boolean> = {
    format: true, options: compShown || lz4 || zstd || amprShown || keepAmprShown || !anyPs4 || updShown, where: true, // PS5 games: the pictures switch
    after: installShown || delShown || !hideHidden, review: true,
  };
  const steps = (["format", "options", "where", "after", "review"] as Step[]).filter((s) => has[s]);
  const at = Math.max(0, steps.indexOf(step));
  const cur = steps[at];
  const goTo = (s: Step) => { setMsg({ text: "", err: false }); setStep(s); };
  const move = (d: -1 | 1) => { const n = at + d; if (n >= 0 && n < steps.length) goTo(steps[n]); };
  props.ctl.go = () => { if (cur !== "review") goTo("review"); else go(); };
  props.ctl.back = () => { if (at === 0) return false; move(-1); return true; };
  // Each step starts on the chosen format, then on Next (✕ again takes the
  // choices as they are), and on Add to queue on Review.
  useEffect(() => { setTimeout(focusFirst, 0); }, [cur]);

  // Review: one line per step, ✕ goes back to it.
  const optionBits: string[] = [];
  const updInfo = update && plan && plan.update_info ? plan.update_info : null;
  if (update) optionBits.push(updInfo && updInfo.version ? t("Update {version} merged", { version: versionText(updInfo.version) }) : t("Update merged"));
  if (target === "ffpfsc") optionBits.push(t("zlib level {n}", { n: level }));
  if (target === "fpkg" && !anyPs4) optionBits.push(pkgComp === "kraken" ? t("Kraken") : t("Stored"));
  if (packs === "lz4") optionBits.push(nowPacks === "lz4" ? t("LZ4 packs kept") : t("LZ4 packs, level {n}", { n: lz4Level }));
  if (packs === "zstd") optionBits.push(nowPacks === "zstd" ? t("zstd packs kept") : t("zstd packs, level {n}", { n: zstdLevel }));
  if (unpack || zunpack) optionBits.push(t("Packs unpacked"));
  if (amprShown) optionBits.push(ampr ? t("AMPR emulator added") : t("No AMPR emulator"));
  if (keepAmprShown) optionBits.push(keepAmpr ? t("AMPR emulator kept") : t("AMPR emulator left out"));
  if (bc1) optionBits.push(t("Smaller home-screen pictures"));
  const afterBits: string[] = [];
  if (installable && installWant) afterBits.push(keepPkg ? t("Installed; the package is kept") : t("Installed, then the package is deleted"));
  if (backportShown && dropBp) afterBits.push(t("The ShadowMount+ backport is removed"));
  if (hideInstShown && hideInst) afterBits.push(t("The image is hidden from ShadowMount+ once installed"));
  if (del) afterBits.push(verify ? t("The output is checked, then the source is deleted") : t("The source is deleted"));
  else if (!hideHidden && hideWant) afterBits.push(t("The source is hidden from ShadowMount+"));
  if (!afterBits.length) afterBits.push(many ? t("The sources are kept") : t("The source is kept"));
  const onEngine = !whereHidden && where ? (paired.find((e) => e.id === where) || { name: "" }).name : "";
  const outPath = many ? destLabel(dest) : plan && plan.output ? shownPath(plan.output) : destLabel(dest);
  const summary: [Step, string, string][] = [
    ["format", formatLabel(target), t((FORMATS.find((f) => f.value === target) || { hint: "" }).hint)],
    ["options", optionBits.join(" · ") || t("Nothing to change"), ""],
    ["where", outPath, (onEngine ? t("Converted on {engine}", { engine: onEngine }) + " · " : "") + outSpace],
    ["after", afterBits.join(" · "), ""],
  ];
  const notes = <>
    <div class="note" hidden={!amprShown}>{!amprShown ? "" : amprUnknown ? (ampr ? t("The AMPR emulator goes in only if the game turns out to use the console's APR; the engine can tell once the game runs.")
        : t("No AMPR emulator, even if the game turns out to use the console's APR.")) : many ? (ampr ? t("Games that use the console's APR and ship no emulator get ampr_emu in their fakelib.")
        : t("Some of these games use the console's APR and ship no emulator: without it, they will likely stop at start."))
      : ampr ? t("This game uses the console's APR and ships no emulator: ampr_emu goes into its fakelib.")
      : t("This game uses the console's APR and ships no emulator: without it, it will likely stop at start.")}</div>
    <div class="note" hidden={!unsignedN && !anyUnsigned}>{anyUnsigned ? t("Some of these games have unsigned executables, so they would not start: they are fake-signed on the way.")
      : !unsignedN ? "" : plural(unsignedN, "This game has {n} unsigned executable, so it would not start: it is fake-signed on the way.", "This game has {n} unsigned executables, so it would not start: they are fake-signed on the way.")}</div>
    <div class="note" hidden={!needs.length}>{needs.length ? t("Needs {list}. You'll be asked to download it when you add this to the queue.", { list: needs.map((d) => t(d.label) + " (" + bytes(d.bytes) + ")").join(", ") }) : ""}</div>
    <div class="note" hidden={!warnings.length}>{warnings.map(tMsg).join(" ")}</div>
    {dump ? <div class="note">{(next ? t("The dump takes the next game that starts, once it has run for 30 seconds.")
      : !dump.running ? t("The dump starts once you start the game and it has run for 30 seconds.") : "")
      + (next || !dump.running ? " " : "") + t("Keep the game running until the dump finishes; closing it pauses the dump until you start it again.")}</div> : null}
  </>;

  const packLabel = (p: Packs) => (p === "none" ? t("None") : p === "lz4" ? "LZ4" : "zstd") + (p === nowPacks ? " · " + t("as now") : "");
  const packHint = packs === "lz4" ? (nowPacks === "zstd" ? t("Replaces the zstd packs; both AMPR emulators read LZ4 packs") : t("For ampr_emu games; both AMPR emulators read them"))
    : packs === "zstd" ? (nowPacks === "lz4" ? t("Replaces the LZ4 packs with smaller zstd ones; read only by ampr-emu-ng, which goes into the game")
      : t("Smaller than LZ4 and faster to make; read only by ampr-emu-ng, which goes into the game"))
    : unpack ? t("Turns the packs back into ordinary files; ampr_emu's runtime stays in fakelib")
    : zunpack ? t("Turns the packs back into ordinary files; ampr-emu-ng stays in fakelib")
    : t("Big files that hold the game's small ones, read by an AMPR emulator");

  // Back to the defaults; the next conversion starts from them too.
  const useDefaults = () => {
    setTo(firstTo); setPicked(false); setPacks("");
    setLevel(DEFAULTS.level); setPkgComp(DEFAULTS.pkgComp); setProfile(DEFAULTS.profile); setLz4Level(DEFAULTS.lz4Level);
    setZstdLevel(DEFAULTS.zstdLevel); setAmpr(DEFAULTS.ampr); setBc1(DEFAULTS.bc1); setVerify(DEFAULTS.verify);
    setInstall(false); setKeepPkg(DEFAULTS.keepPkg); setKeepAmpr(DEFAULTS.keepAmpr);
    store.set("convertLast", null); setRemembered(false);
    setTimeout(focusFirst, 0); // the row is gone: the chosen format takes the focus
    toast(t("Back to the default choices"), "ok");
  };

  // Packs a game in its own format (exFAT stays exFAT) until a format is picked; a package is converted anyway.
  const choosePacks = (v: Packs) => {
    setPacks(v);
    if (!picked && !dump && oneFormat && oneFormat !== "fpkg") setTo(v === nowPacks ? firstTo : oneFormat);
  };
  const body = cur === "format" ? <>
      <ChoiceRow label={t("Asset packs")} hint={packHint} hidden={!packsShown} value={packs as Packs} onChange={choosePacks}
        options={packChoices.map((p) => ({ value: p, label: packLabel(p) }))} dataKey="cv:packs" />
      <div class="lbl">{many ? t("Convert {n} games to", { n: entries.length }) : t("Convert to")}</div>
      <div class="opts">
        {FORMATS.map((f) => {
          const same = f.value === oneFormat;
          return (
            <button key={f.value} class={"opt" + (target === f.value ? " sel" : "")} data-key={f.value} data-autofocus={target === f.value ? "" : undefined}
              onClick={() => { setTo(f.value); setPicked(true); goTo(steps[1]); }}>
              <b>{f.label}{f.value === "ffpkg" ? <span class="tag rec">{t("Recommended")}</span> : null}{same ? <span class="tag">{t("Current")}</span> : null}</b>
              <span>{t(f.hint)}</span>
            </button>
          );
        })}
      </div>
      <div class="note" hidden={packs !== "zstd"}>{t("Turn off ShadowMount+'s “update emulators”: it would swap ampr-emu-ng for another emulator that can't read these packs.")}</div>
      {/* zstd pass 1 keeps no checkpoints yet: a dump cannot continue from it. */}
      <div class="note" hidden={packs !== "zstd" || !dump}>{t("With zstd packs, closing the game or restarting the engine while it packs starts the dump over.")}</div>
      <div class="note" hidden={!lz4NoteShown}>{t("FFPFSC loads slower than exFAT here: the console undoes zlib, then LZ4, and zlib saves little on LZ4 data.")}</div>
      <button class="frow" hidden={!remembered} data-key="cv:defaults" onClick={useDefaults}>
        <div class="fl"><b>{t("Use the default choices")}</b><small>{t("This starts with the choices of your last conversion")}</small></div>
        <span class="arr">›</span>
      </button>
    </>
    : cur === "options" ? <>
      <div class="lbl">{t("Options for {format}", { format: formatLabel(target) })}</div>
      {/* Issue #12: a dumped update merged into the game, one game at the update's version. */}
      <button class="frow" hidden={!updShown} data-key="cv:update" onClick={pickUpdate}>
        <div class="fl"><b>{t("Game update")}</b><small>{updInfo ? t("Version {version} over the game's {base}", { version: versionText(updInfo.version || "?"), base: versionText(updInfo.base_version || "?") })
          : t("Merges the game's update (its dump folder, image or package) into it: one game at the update's version. Experimental.")}</small></div>
        <div class="val"><span class="ellip" style="max-width:20rem">{update ? base(update) : t("None")}</span><span class="arr">›</span></div>
      </button>
      <ChoiceRow label={t("Compression")} hint={t("Level 9 matches PS5PKGTool byte for byte")} hidden={target !== "ffpfsc"} value={level} onChange={setLevel}
        options={[{ value: 1, label: t("1 · fastest") }, { value: 6, label: t("6 · balanced") }, { value: 9, label: t("9 · smallest") }]} />
      {/* PS4 packages are always written stored. */}
      <ChoiceRow label={t("Compression")} hint={t("Executables stay uncompressed")}
        hidden={target !== "fpkg" || anyPs4} value={pkgComp} onChange={setPkgComp}
        options={[{ value: "stored", label: t("Stored · fastest") }, { value: "kraken", label: t("Kraken · smaller") }]} />
      <div class="note" hidden={target !== "fpkg" || anyPs4 || pkgComp !== "kraken"}>{t("Kraken packages install but do not start on the console yet. Choose Stored to play the game.")}</div>
      {/* The packs themselves are chosen on the Format step; here, how they are made. */}
      <div hidden={!lz4}>
        <ChoiceRow label={t("Profile")} hint={t("Automatic uses a console-tested profile when one matches")} options={profiles} value={profile} onChange={setProfile} />
        <ChoiceRow label={t("LZ4 level")} options={[{ value: 1, label: t("1 · fast") }, { value: 9, label: t("9 · default") }, { value: 12, label: t("12 · smallest") }]} value={lz4Level} onChange={setLz4Level} />
        {rtNote}
      </div>
      <ChoiceRow label={t("zstd level")} hidden={!zstd} options={[{ value: 1, label: t("1 · fastest") }, { value: 5, label: t("5 · default") }, { value: 19, label: t("19 · smallest") }]} value={zstdLevel} onChange={setZstdLevel} />
      {/* ampr_emu for games that use the console's APR (not packages: installed, they have the real one). */}
      {/* Issue #7: an installed package reads with the console's own APR. */}
      <SwitchRow label={t("Keep the AMPR emulator")} hint={t("An installed package reads with the console's own APR, so an AMPR emulator the game carries is left out and its asset packs unpacked. Keep them only for a package that needs them.")}
        on={keepAmpr} onChange={setKeepAmpr} hidden={!keepAmprShown} dataKey="cv:keepampr" />
      <SwitchRow label={t("Add the AMPR emulator")} hint={t("This game uses the console's APR: without an emulator it stops at start from an image or folder")} on={ampr} onChange={setAmpr} hidden={!amprShown} />
      {/* Issue #1: BC1 instead of BC7 for pic0, pic1, pic2; tried on one console so far. */}
      <SwitchRow label={t("Smaller home-screen pictures")} hint={t("Encodes the background pictures again as BC1 from their PNGs: about 12 MB less per game, a little less sharp. Experimental: tried on one console.")}
        on={bc1Want} onChange={setBc1} hidden={anyPs4} dataKey="cv:bc1" />
    </>
    : cur === "where" ? <>
      <div class="lbl">{t("Output")}</div>
      <button class="frow" onClick={pickDest}>
        <div class="fl"><b>{t("Save to")}</b><small>{outSpace}</small></div>
        <div class="val"><span class="ellip" style="max-width:20rem">{destLabel(dest)}</span><span class="arr">›</span></div>
      </button>
      <div hidden={many || next}>
        <div class="lbl">{t("Name")}</div>
        <input class="input mono" style="margin-bottom:.5rem" spellcheck={false} autocapitalize="off" placeholder={plan ? base(plan.output) : ""} value={name}
          onInput={(e) => setName((e.target as HTMLInputElement).value)}
          onKeyDown={(e) => { if (e.key === "Enter") { e.preventDefault(); (e.target as HTMLInputElement).blur(); } }} />
      </div>
      <SwitchRow label={t("Replace the output if it exists")} on={over} onChange={setOver} />
      <ChoiceRow label={t("Convert on")} hint={t("The engine that does the work; the source and the output can be on any paired engine")} options={onChoices} value={where}
        onChange={setWhere} hidden={whereHidden} />
    </>
    : cur === "after" ? <>
      <div class="lbl">{t("When it's done")}</div>
      <SwitchRow label={t("Install when done")} hint={t("The package goes to the console's installer and is deleted once the installer has read it; it needs room until then")}
        on={installWant} onChange={setInstall} hidden={!installShown} dataKey="cv:install" />
      <div class="indent" hidden={!installShown || !installWant}>
        <SwitchRow label={t("Keep the package")} hint={t("Leaves the .pkg after installing, to install again or elsewhere")} on={keepPkg} onChange={setKeepPkg} dataKey="cv:keep" />
        <SwitchRow label={t("Remove the ShadowMount+ backport")} hint={t("With kstuff running next to ShadowMount+, the installed game starts with the backport too. An image of the game that ShadowMount+ still mounts loses it as well.")}
          on={dropBp} onChange={setDropBp} hidden={!backportShown} dataKey="cv:backport" />
        <SwitchRow label={t("Hide the image from ShadowMount+")} hint={t("Renames it to .name once installed, so ShadowMount+ stops mounting it over the installed game")}
          on={hideInst} onChange={setHideInst} hidden={!hideInstShown} dataKey="cv:hideinst" />
      </div>
      <SwitchRow label={many ? t("Delete the sources when done") : t("Delete the source when done")}
        hint={many ? t("Each one after its conversion succeeds") : entry.kind === "fpkg" || entry.kind === "ffpkg" ? t("Frees {size} after a successful conversion", { size: bytes(entry.size) }) : t("Frees its space after a successful conversion")}
        on={del} onChange={setDel} hidden={!delShown} />
      <div class="indent" hidden={!del}>
        <SwitchRow label={t("Check the output first")} hint={t("Compares every file before deleting; recommended")} on={verify} onChange={setVerify} />
      </div>
      {/* ShadowMount+ never scans packages, so only images and folders need hiding. */}
      <SwitchRow label={t("Hide the source from ShadowMount+")} hint={t("Renames it to .name when done, so ShadowMount+ switches to the new image")} on={hideWant}
        onChange={(on) => { setHide(on); store.set("hideSource", on); }} hidden={hideHidden} />
    </>
    : <div class="cv">
      <div>
        <div class="lbl">{t("Review")}</div>
        {summary.filter((s) => has[s[0]]).map(([s, main, sub]) => (
          <button class="frow sum" onClick={() => goTo(s)}>
            <div class="sk">{t(STEP_LABEL[s])}</div>
            <div class="fl"><b class={s === "where" && (many ? !!dest : !!plan && !!plan.output) ? "mono" : ""}>{main}</b>{sub ? <small>{sub}</small> : null}</div>
            <span class="arr">›</span>
          </button>
        ))}
        {notes}
      </div>
      {dump ? <GameSide game={dump} />
        : many ? <ManySide entries={entries} work={work} skipped={skipped} target={target} plans={plans} errs={planErrs} inspects={inspects} />
        : <Source entry={entry} m={m} inspect={inspect} problem={problem} />}
    </div>;

  const last = at === steps.length - 1;
  return (
    <Sheet cls="wide wz" top={<>
      <div class="sh-head wz-head">
        <span>{dump ? t("Dump") : t("Convert")}</span>
        <span class="wz-game ellip">{next ? t("Next game that starts") : many ? plural(entries.length, "{n} game", "{n} games") : m && m.title ? m.title : entry.name}</span>
      </div>
      <div class="wz-steps">
        {steps.map((s, i) => (
          <button class={"wz-step" + (i === at ? " cur" : i < at ? " done" : "")} tabIndex={-1} data-nonav onClick={() => goTo(s)}>
            <span class="n">{i < at ? "✓" : i + 1}</span>{t(STEP_LABEL[s])}
          </button>
        ))}
      </div>
    </>} foot={<>
      <span class={"msg" + (planErr || msg.err || waited >= PLAN_LATE ? " err" : "")}>{planErr || msg.text || waitText(waited, planReady)}</span>
      {at === 0 ? <button class="btn" onClick={() => closeOverlay(null)}>{t("Cancel")}</button>
        : <button class="btn" onClick={() => move(-1)}>{t("Back")}</button>}
      {last ? null : <button class="btn" disabled={busy || !planReady || !!problem} onClick={go}>{t("Add to queue")}</button>}
      {last ? <button class="btn primary" data-autofocus="" disabled={busy || !planReady || !!problem} onClick={go}>{t("Add to queue")}</button>
        : <button class="btn primary" data-autofocus={at > 0 ? "" : undefined} onClick={() => move(1)}>{t("Next")}</button>}
    </>}>
      <div class="wz-body">{body}</div>
    </Sheet>
  );
}

// One game: what it is.
function Source(props: { entry: Entry; m: ReturnType<typeof cachedMeta>; inspect: Inspect | null; problem: string | null }) {
  const { entry, m, inspect, problem } = props;
  return (
    <div class="side">
      <div class="head">
        <EntryIco entry={entry} meta={m} />
        <div style="min-width:0"><b>{m && m.title ? m.title : entry.name}</b><div class="muted ellip"><PlatformPill meta={m} /><span class="mono">{m && m.title ? entry.name : ""}</span></div></div>
      </div>
      <div class="facts">
        {problem ? [<div>{t("Problem")}</div>, <div class="err">{problem}</div>]
          : !inspect ? [<div>{t("Reading")}</div>, <div class="muted">…</div>]
          : [
            <div>{t("Format")}</div>, <div>{inspect.format + (inspect.lz4_packed ? " · " + t("LZ4-packed") : inspect.zstd_packed ? " · " + t("zstd-packed") : "")}</div>,
            <div>{t("Title ID")}</div>, <div>{inspect.title_id || "—"}</div>,
            <div>{t("Contents")}</div>, <div>{plural(inspect.files, "{n} file", "{n} files") + " · " + bytes(inspect.bytes)}</div>,
          ]}
      </div>
    </div>
  );
}

// A dump's game: its icon, title, version and title ID, and whether it runs.
function GameSide(props: { game: DumpGame }) {
  const g = props.game, next = g.id === "next";
  return (
    <div class="side">
      <div class="head">
        <Ico kind="game" label={t("GAME")} icon={!next && g.icon ? gameIconUrl(g.id) : null} />
        <div style="min-width:0"><b>{next ? t("Next game that starts") : g.title || g.id}</b></div>
      </div>
      <div class="facts">
        {next ? [<div>{t("Game")}</div>, <div>{t("Whichever game starts next on this console")}</div>]
          : [<div>{t("Title ID")}</div>, <div>{g.id}</div>,
            <div>{t("Version")}</div>, <div>{g.version ? versionText(g.version) : "—"}</div>,
            <div>{t("Game")}</div>, <div>{g.running ? t("Running now") : t("Not running")}</div>]}
      </div>
    </div>
  );
}

// Several games: what each one becomes, or why it is left out.
function ManySide(props: { entries: Entry[]; work: Entry[]; skipped: Entry[]; target: string; plans: Record<string, Plan>; errs: Record<string, string>;
  inspects: { ok: Record<string, Inspect>; err: Record<string, string> } | null }) {
  const { work, skipped, plans, errs, inspects } = props;
  const label = formatLabel(props.target);
  return (
    <div class="side">
      <div class="lbl">{plural(props.entries.length, "{n} game", "{n} games")}</div>
      <div class="many">
        {work.map((e) => {
          const m = cachedMeta(e), p = plans[e.path], err = errs[e.path] || (inspects && inspects.err[e.path]);
          return (
            <div class="item">
              <div class="ellip"><b>{m && m.title ? m.title : e.name}</b></div>
              <div class={"ellip " + (err ? "err" : "mono muted")} style="font-size:.85rem">{err ? err : p ? "→ " + base(p.output) : "…"}</div>
              {p && p.warnings && p.warnings.length ? <div class="note" style="margin-top:.15rem">{p.warnings.map(tMsg).join(" ")}</div> : null}
            </div>
          );
        })}
        {skipped.map((e) => {
          const m = cachedMeta(e);
          return (
            <div class="item">
              <div class="ellip muted"><b>{m && m.title ? m.title : e.name}</b></div>
              <div class="muted" style="font-size:.85rem">{t("Already {format}: left out", { format: label })}</div>
            </div>
          );
        })}
      </div>
    </div>
  );
}
