// SPDX-License-Identifier: GPL-3.0-or-later
// The folder picker: copy and move queue a job; "pick" resolves with a folder;
// "update" with a game's update: a folder (its dump), or an image or package chosen in the list.
import { useEffect, useRef, useState } from "preact/hooks";
import type { Entry, Listing } from "../api/types";
import { api } from "../api/client";
import { locations } from "../state/engine";
import { rootOf, serverOf, onServerText, driveName, shownPath, hereName } from "../state/paths";
import { TOP } from "../state/view";
import { refreshJobs } from "../state/jobs";
import { bytes, dir, join } from "../lib/format";
import { t, tMsg, plural, placeLabel } from "../lib/i18n";
import { ICONS, EntryIco } from "../components/Icons";
import { SwitchRow } from "../components/Rows";
import { Sheet, openOverlay, closeOverlay } from "../components/Overlay";
import { Crumbs } from "../components/Crumbs";
import { toast } from "../components/Toasts";
import { focusEl } from "../input/focus";
import { goBack } from "../input/history";

type Kind = "copy" | "move" | "pick" | "update";
// What an update can be besides a folder: an image or a package.
const GAME_FILES = ["fpkg", "exfat", "ffpfsc", "ffpkg", "ffpfs"];
interface Chosen { folder: string; name: string; overwrite: boolean }
// What the picker's □ and its button do, set by the open picker.
interface Control { go: () => void }

export function openDest(entry: Entry | null, kind: "copy" | "move", start?: string): Promise<string | null>;
export function openDest(entry: Entry | null, kind: "pick" | "update", start?: string): Promise<string | null>;
export async function openDest(entry: Entry | null, kind: Kind, start?: string): Promise<string | null> {
  const pick = kind === "pick" || kind === "update";
  const ctl: Control = { go: () => {} };
  const goLabel = pick ? t("Use this folder") : kind === "copy" ? t("Copy here") : t("Move here");
  // Update mode: ✕ opens a folder or takes an image or package.
  const chosen = await openOverlay<Chosen>(() => <Picker entry={entry} kind={kind} start={start || (entry ? dir(entry.path) : TOP)} ctl={ctl} />,
    { hints: [["x", kind === "update" ? t("Choose") : t("Open folder")], ["o", t("Cancel"), goBack], ["s", goLabel, () => ctl.go()]], onSquare: () => ctl.go() });
  if (!chosen || pick || !entry) return chosen ? chosen.folder : null;
  const n = chosen.name.trim();
  if (!n || n.indexOf("/") >= 0) { toast(t("Enter a plain name"), "bad"); return null; }
  try {
    await api("POST", "/api/jobs", { kind, input: entry.path, output: join(chosen.folder, n), overwrite: chosen.overwrite });
    toast(kind === "copy" ? t("Copy queued") : t("Move queued"), "ok"); refreshJobs();
  } catch (e: any) { toast(tMsg(e.message), "bad"); }
  return chosen.folder;
}

// Copy or move several entries into one folder (a selection in Files), each
// keeping its name: one job each. True when at least one was queued.
export async function openDestMany(entries: Entry[], kind: "copy" | "move", start?: string): Promise<boolean> {
  const ctl: Control = { go: () => {} };
  const goLabel = kind === "copy" ? t("Copy here") : t("Move here");
  const chosen = await openOverlay<Chosen>(() => <Picker entry={null} many={entries} kind={kind} start={start || dir(entries[0].path)} ctl={ctl} />,
    { hints: [["x", t("Open folder")], ["o", t("Cancel"), goBack], ["s", goLabel, () => ctl.go()]], onSquare: () => ctl.go() });
  if (!chosen) return false;
  let queued = 0;
  const failed: string[] = [];
  for (const e of entries) {
    try { await api("POST", "/api/jobs", { kind, input: e.path, output: join(chosen.folder, e.name), overwrite: chosen.overwrite }); queued++; }
    catch (err: any) { failed.push(e.name + ": " + tMsg(err.message)); }
  }
  if (queued) { toast(plural(queued, "{n} job queued", "{n} jobs queued"), "ok"); refreshJobs(); }
  if (failed.length) toast(failed.length > 1 ? t("{first} (and {n} more)", { first: failed[0], n: failed.length - 1 }) : failed[0], "bad");
  return queued > 0;
}

function Picker(props: { entry: Entry | null; many?: Entry[]; kind: Kind; start: string; ctl: Control }) {
  const { entry, kind, many } = props;
  const pick = kind === "pick" || kind === "update", upd = kind === "update";
  const [data, setData] = useState<Listing | null>(null);
  const [msg, setMsg] = useState<{ text: string; err: boolean }>({ text: "", err: false });
  const [name, setName] = useState(entry ? entry.name : "");
  const [over, setOver] = useState(false);
  const list = useRef<HTMLDivElement>(null);
  const cur = data ? data.path : null;

  async function load(path: string) {
    let d: Listing;
    try { d = await api<Listing>("GET", "/api/browse?path=" + encodeURIComponent(path || TOP)); }
    catch (e: any) { setMsg({ text: tMsg(e.message), err: true }); return; }
    setMsg({ text: "", err: false });
    setData(d);
  }
  useEffect(() => { load(props.start); }, []);
  // A new folder: the focus goes to its first row, unless it is already in the list.
  useEffect(() => {
    const box = list.current;
    if (box && !box.contains(document.activeElement)) { const f = box.querySelector(".row") as HTMLElement | null; if (f) focusEl(f); }
  }, [data]);

  const go = () => { if (cur) closeOverlay(pick ? { folder: cur, name: "", overwrite: false } : { folder: cur, name, overwrite: over }); };
  const need = many ? many.reduce((n, e) => n + (e.size || 0), 0) : entry ? entry.size || 0 : 0;
  props.ctl.go = go;

  // Places by engine: this one's, then each paired engine's under its name.
  const groups: { who: string; list: typeof locations.value }[] = [];
  for (const l of locations.value.filter((x) => x.exists)) {
    const who = l.peer ? l.engine! : hereName();
    let g = groups.find((x) => x.who === who);
    if (!g) groups.push(g = { who, list: [] });
    g.list.push(l);
  }
  const folders = data ? data.entries.filter((x) => x.kind === "folder" || (upd && GAME_FILES.indexOf(x.kind) >= 0)) : [];
  const r: any = !cur ? null : rootOf(cur);
  const srv = !r ? serverOf(cur) : null;
  const space = !data ? "" : srv ? onServerText(srv) + "  ·  " + cur
    : r ? t("{size} free on {drive}", { size: bytes(r.free), drive: driveName(r.root) }) + (need ? " · " + t("needs {size}", { size: bytes(need) }) : "") + "  ·  " + shownPath(cur)
    : t("Pick a drive and folder.");
  const title = upd ? t("Choose the update") : pick ? t("Choose a folder") : many ? (kind === "copy" ? plural(many.length, "Copy {n} item", "Copy {n} items") : plural(many.length, "Move {n} item", "Move {n} items"))
    : t(kind === "copy" ? "Copy {name}" : "Move {name}", { name: entry ? entry.name : "" });
  return (
    <Sheet title={title} foot={<>
      <span class={"msg" + (msg.err ? " err" : "")}>{msg.text}</span>
      <button class="btn" onClick={() => closeOverlay(null)}>{t("Cancel")}</button>
      <button class="btn primary" disabled={!data || !cur} onClick={go}>{pick ? t("Use this folder") : kind === "copy" ? t("Copy here") : t("Move here")}</button>
    </>}>
      <div>
        <div class="chips">
          {data ? groups.map((g) => (
            <div class="chipgroup">
              {groups.length > 1 ? <span class="who">{g.who}</span> : null}
              {g.list.map((l) => <button class={"chip" + (cur === l.path ? " on" : "")} title={shownPath(l.path)} onClick={() => load(l.path)}>
                {placeLabel((l.peer ? l.place! : l.label).replace(/ · homebrew.*$/, " · homebrew"))}</button>)}
            </div>
          )) : null}
        </div>
        {data ? <Crumbs path={cur} onPick={load} style="font-size:1rem;margin-bottom:.5rem" /> : <div class="crumbs" style="font-size:1rem;margin-bottom:.5rem" />}
        <div ref={list} class="picker scroll">
          {data && !folders.length ? <div class="empty" style="padding:1.2rem">{cur === TOP ? t("No drives.") : t("No folders here.")}</div> : null}
          {folders.map((f) => f.kind !== "folder" ? (
            // An image or package (update mode): ✕ takes it.
            <div class="row" tabIndex={0} onClick={() => closeOverlay({ folder: f.path, name: "", overwrite: false })}>
              <EntryIco entry={f} />
              <div class="t ellip">{f.name}</div>
            </div>
          ) : (
            <div class="row" tabIndex={0} onClick={() => load(f.path)}>
              <div class="ico folder">{cur === TOP ? ICONS.drive() : ICONS.folder()}</div>
              <div class="t ellip">{cur === TOP ? driveName(f.path) : f.name}</div>
            </div>
          ))}
        </div>
        {pick ? null : (
          <div>
            {many ? null : <>
              <div class="lbl">{t("Name")}</div>
              <input class="input mono" value={name} spellcheck={false} autocapitalize="off" onInput={(e) => setName((e.target as HTMLInputElement).value)} />
            </>}
            <div style="margin-top:.5rem"><SwitchRow label={t("Replace if it already exists")} on={over} onChange={setOver} /></div>
          </div>
        )}
        {upd ? <div class="note" style="margin-top:.5rem">{t("Open the update's folder and choose Use this folder, or choose its image or package.")}</div> : null}
        <div class="muted" style="font-size:.88rem;margin-top:.6rem">{space}</div>
      </div>
    </Sheet>
  );
}
