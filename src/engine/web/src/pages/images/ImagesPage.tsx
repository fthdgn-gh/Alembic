// SPDX-License-Identifier: GPL-3.0-or-later
// Images: every image, game folder and package in the folders ShadowMount+
// scans (hidden ones too), grouped by folder, with what Files offers for
// them except moving and renaming (actions.tsx, bulk.tsx with `lib`), and
// each game's AMPR emulator: an update when a newer build of it is out,
// keeping the game's emulator (ampr_emu or ampr-emu-ng).
import { useEffect, useRef, useState } from "preact/hooks";
import { signal } from "@preact/signals";
import type { ImageItem } from "../../api/types";
import { tab, viewModes } from "../../state/view";
import { Tile } from "../../components/Tile";
import { ViewSwitch } from "../../components/ViewSwitch";
import { images, peerImages, loadImages } from "../../state/images";
import { jobs, isActive } from "../../state/jobs";
import { shownPath, folderLabel, hereName } from "../../state/paths";
import { selecting, isSelected, toggleSelected } from "../../state/selection";
import { bytes, date } from "../../lib/format";
import { KIND_LABEL } from "../../lib/kinds";
import { t, plural } from "../../lib/i18n";
import { overlays } from "../../components/Overlay";
import { EntryIco } from "../../components/Icons";
import { PlatformPill } from "../../components/PlatformPill";
import { useMeta } from "../../hooks/useMeta";
import { focusFirst, zoneOf } from "../../input/focus";
import { openActions, openGame } from "../files/actions";
import { amprPending, amprUpdatable, targetName, updateAll } from "./ampr";
import { Games } from "./Games";

export const focusImage = signal<ImageItem | null>(null); // the focused row (for the hints)

// The AMPR states worth a pill: something to do.
const IMAGE_STATE: Record<string, [string, string]> = {
  update: ["running", "update available"], missing: ["failed", "no emulator"],
  unknown: ["queued", "unknown build"], not_downloaded: ["queued", "not downloaded here"],
};
const USES_APR = ["current", "update", "missing", "unknown", "not_downloaded"];

// The AMPR emulator, for the row's second line ("" when the game doesn't use the APR).
function amprText(i: ImageItem): string {
  const a = i.ampr;
  if (!a || USES_APR.indexOf(a.status) < 0) return "";
  if (a.emulator) {
    const next = a.status === "update" || a.status === "not_downloaded" ? " → " + targetName(i) : "";
    return a.emulator.name + " · " + (a.where === "backport" ? t("in its backport") : t("in the game")) + next;
  }
  return a.status === "unknown" ? t("a libSceAmpr.sprx Alembic doesn't know") : t("no AMPR emulator");
}

export function openImage(i: ImageItem) {
  if (selecting.value) return toggleSelected(i);
  openGame(i);
}

function Row(props: { i: ImageItem }) {
  const { i } = props;
  const ref = useRef<HTMLDivElement>(null);
  const m = useMeta(i, ref);
  const queued = amprPending.value.indexOf(i.path) >= 0;
  const st = queued ? ["queued", "queued"] : i.ampr ? IMAGE_STATE[i.ampr.status] : undefined;
  const ampr = amprText(i);
  const sel = selecting.value, ticked = sel && isSelected(i);
  const title = m && m.title ? m.title : i.name;
  return (
    <div ref={ref} class={"row" + (ticked ? " sel" : "")} style={i.hidden ? "opacity:.6" : undefined} tabIndex={0} data-key={"img:" + i.path}
      aria-checked={sel ? ticked : undefined} onClick={() => openImage(i)} onFocus={() => { focusImage.value = i; }}
      onContextMenu={(ev) => { ev.preventDefault(); openActions(i, i); }}>
      {sel ? <span class={"tick" + (ticked ? " on" : "")}>{ticked ? "✓" : ""}</span> : null}
      <EntryIco entry={i} meta={m} />
      <div style="min-width:0">
        <div class="t ellip" title={i.path}>{title}</div>
        <div class="s ellip">
          <PlatformPill meta={m} />
          <span class={"fmt " + (i.game ? "folder" : i.kind)}>{i.game ? t("FOLDER") : KIND_LABEL[i.kind] || ""}</span>
          {m && (m.packs === "lz4" || m.packs === "zstd") ? <span class="fmt packs">{m.packs.toUpperCase()}</span> : null}
          {m && m.update ? <span class="fmt packs">{t("UPDATE")}</span> : null}
          {i.hidden ? <span class="fmt">{t("HIDDEN")}</span> : null}
          {[m && m.title ? i.name : "", ampr || [m && m.version ? "v" + m.version.replace(/^0+(?=\d)/, "") : "", m ? m.title_id : date(i.mtime)].filter(Boolean).join("  ·  ")].filter(Boolean).join("  ·  ")}
        </div>
      </div>
      <div class="sz">{st ? <span class={"state " + st[0]}>{t(st[1])}</span> : i.kind !== "folder" ? bytes(i.size) : ""}</div>
      <button class="more" tabIndex={-1} data-nonav title={t("Options")} onClick={(ev) => { ev.stopPropagation(); openActions(i, i); }}>⋯</button>
    </div>
  );
}

// A tile of the grid view (the default): the icon with the AMPR pill on it.
function Cell(props: { i: ImageItem }) {
  const { i } = props;
  const ref = useRef<HTMLDivElement>(null);
  const m = useMeta(i, ref);
  const queued = amprPending.value.indexOf(i.path) >= 0;
  const st = queued ? ["queued", "queued"] : i.ampr ? IMAGE_STATE[i.ampr.status] : undefined;
  const sel = selecting.value, ticked = sel && isSelected(i);
  return (
    <Tile tileRef={ref} dataKey={"img:" + i.path} icon={<EntryIco entry={i} meta={m} />} title={m && m.title ? m.title : i.name} name={i.name}
      tip={i.path + (amprText(i) ? "\n" + amprText(i) : "")} dim={i.hidden} selecting={sel} ticked={ticked}
      badge={st ? <span class={"state " + st[0]}>{t(st[1])}</span> : null}
      onClick={() => openImage(i)} onFocus={() => { focusImage.value = i; }} onMore={() => openActions(i, i)}
      pills={[<PlatformPill meta={m} />,
        <span class={"fmt " + (i.game ? "folder" : i.kind)}>{i.game ? t("FOLDER") : KIND_LABEL[i.kind] || ""}</span>,
        m && (m.packs === "lz4" || m.packs === "zstd") ? <span class="fmt packs">{m.packs.toUpperCase()}</span> : null,
        m && m.update ? <span class="fmt packs">{t("UPDATE")}</span> : null,
        i.hidden ? <span class="fmt">{t("HIDDEN")}</span> : null]} />
  );
}

export function ImagesPage(props: { hidden: boolean }) {
  const data = images.value;
  const [busy, setBusy] = useState(false);
  // Read again each time the tab opens (the engine reads the folders again
  // when its list is older than ten minutes).
  useEffect(() => { if (tab.value === "images") loadImages(); }, [tab.value]);
  // While the engine reads the folders, look again every second and a half.
  useEffect(() => {
    if (!data || !(data.refreshing || peerImages.value.some((p) => p.refreshing)) || tab.value !== "images") return;
    const id = setTimeout(() => loadImages(), 1500);
    return () => clearTimeout(id);
  }, [data, tab.value]);
  // A job ended (a conversion's output, an emulator put in place): read the
  // folders again. AMPR jobs queued from here stop showing "queued" then.
  const active = jobs.value.filter(isActive).length;
  const before = useRef(active);
  useEffect(() => {
    const ended = active < before.current;
    before.current = active;
    const waiting = jobs.value.some((j) => isActive(j) && j.spec.kind === "ampr_emu" && amprPending.value.indexOf(j.spec.input) >= 0);
    if (amprPending.value.length && !waiting) amprPending.value = [];
    if (ended && tab.value === "images") loadImages(true);
  }, [active]);
  useEffect(() => {
    if (tab.value === "images" && data && !overlays.value.length && zoneOf(document.activeElement) !== "images") setTimeout(focusFirst, 0);
  }, [data && data.updated]);
  const sorted = (l: ImageItem[]) => l.slice().sort((a, b) => a.folder.localeCompare(b.folder) || a.name.replace(/^\./, "").localeCompare(b.name.replace(/^\./, "")));
  const list = data ? sorted(data.images) : [];
  const peers = peerImages.value;
  const todo = list.filter(amprUpdatable).length;
  const total = list.length + peers.reduce((n, p) => n + (p.images ? p.images.length : 0), 0);
  async function again() { setBusy(true); await loadImages(true); setBusy(false); }
  const grid = viewModes.value.images === "grid";
  const rows: any[] = [];
  // Folder by folder: its heading, then its rows or tiles.
  const add = (items: ImageItem[]) => {
    let folder = "";
    for (const i of sorted(items)) {
      if (i.folder !== folder) {
        folder = i.folder;
        rows.push(<div class="sect" style="margin:1rem .3rem .3rem">{folderLabel(folder)}</div>);
      }
      rows.push(grid ? <Cell key={i.path} i={i} /> : <Row key={i.path} i={i} />);
    }
  };
  // With paired engines, a section per engine: this one first.
  if (peers.length) rows.push(<div class="esect">{hereName()}</div>);
  if (data && !list.length && !data.refreshing) rows.push(<div class="empty">{t("No images, game folders or packages in ShadowMount+'s folders.")}</div>);
  add(list);
  for (const p of peers) {
    rows.push(<div class="esect">{p.engine.name}</div>);
    if (p.state === "offline") rows.push(<div class="empty">{t("{engine} is offline", { engine: p.engine.name })}</div>);
    else if (p.state === "old") rows.push(<div class="empty">{t("Update {engine} to see its images here", { engine: p.engine.name })}</div>);
    else if (p.state === "error") rows.push(<div class="empty">{p.error || t("{engine} did not answer", { engine: p.engine.name })}</div>);
    else if (!p.images || !p.images.length) rows.push(<div class="empty">{p.refreshing ? t("Reading the games…") : t("No images, game folders or packages in ShadowMount+'s folders.")}</div>);
    else add(p.images);
  }
  return (
    <section class="view scroll" id="view-images" hidden={props.hidden}>
      <div class="page">
        {/* As Files' bar: what is here on the left, the tools on the right
            (a zone of their own: the tab opens on the first game). */}
        <div class="bar1" data-zone="images-tools">
          <div class="where">
            <div class="crumbs"><span style="padding:.1rem .35rem">{t("Images")}</span></div>
            <div class="summary">
              {!data ? t("Looking for images…") : data.refreshing && !list.length ? t("Reading the games…")
                : [plural(total, "{n} item", "{n} items"), todo ? plural(todo, "{n} AMPR emulator to update", "{n} AMPR emulators to update") : "",
                  data.refreshing ? t("Reading the games…") : ""].filter(Boolean).join("  ·  ")}
            </div>
          </div>
          <div class="tools">
            {todo ? <button class="btn sm" data-key="images:all" onClick={updateAll}>{t("Update AMPR emulators ({n})", { n: todo })}</button> : null}
            <button class="btn sm ghost" data-key="images:again" disabled={busy || !data || data.refreshing} onClick={again}>{t("Refresh")}</button>
            <ViewSwitch which="images" />
          </div>
        </div>
        {data && data.smp_update_emulators && todo ? <div class="note" style="margin:.8rem 0 0">{t("ShadowMount+'s “update emulators” is on: when a game starts, it puts its own copy in place of a matching emulator. Turn it off in ShadowMount+ for games that should keep the one shown here.")}</div> : null}
        <Games />
        <div class={"list" + (grid ? " grid" : "")} data-zone="images" data-column={grid ? undefined : true}>
          {rows}
        </div>
        {data && data.dirs.length ? <p class="muted" style="margin:1rem .2rem">{t("Folders searched: {list}", { list: data.dirs.concat(...peers.map((p) => p.dirs || [])).map(shownPath).join(", ") })}</p> : null}
      </div>
    </section>
  );
}
