// SPDX-License-Identifier: GPL-3.0-or-later
// One job in the queue: what it converts, how far it is, what happened.
import { useEffect, useState } from "preact/hooks";
import type { Job, Meta } from "../../api/types";
import { getMeta, iconUrl } from "../../api/meta";
import { PlatformPill } from "../../components/PlatformPill";
import { isActive, jobKey, rateOf } from "../../state/jobs";
import { shownPath } from "../../state/paths";
import { CONVERTIBLE, KIND_LABEL } from "../../lib/kinds";
import { base, bytes, date, duration } from "../../lib/format";
import { t, tMsg, tMethod } from "../../lib/i18n";
import { Ico } from "../../components/Icons";
import { isShared, isSharedHere } from "../files/shares";
import { jobText, cpPct, cpText } from "./jobText";
import { jobActions } from "./jobActions";
import { gameInfo, gameInfoVersion, gameIconUrl, versionText } from "../../state/games";

// The game's title, title ID, version and icon, as in the file list: read
// from the input, or from the output once the input is gone.
// A dump's game comes by title ID instead (its input is the game's mounted tree).
function useJobMeta(j: Job): (Meta & { from: string }) | null {
  const [m, setM] = useState<(Meta & { from: string }) | null>(null);
  const dump = !!j.spec.game;
  const out = j.result && j.result.output ? j.result.output : null;
  const second = j.state === "done" && out && out !== j.spec.input ? out : null;
  useEffect(() => {
    let live = true;
    const tryPath = (path: string, next: string | null) => getMeta({ path, mtime: 0, size: 0, name: "", kind: "file" }).then((x) => {
      if (!live) return;
      if (x) setM(Object.assign({ from: path }, x)); else if (next) tryPath(next, null);
    });
    if (!m && !dump) tryPath(j.spec.input, second);
    return () => { live = false; };
  }, [j.spec.input, second]);
  return m;
}

// The job's steps (engines from 0.6.6): done ones ticked, the current one
// with its own percentage, later ones grey; where a failed job stopped.
// A stage whose done/total count files, not bytes (the package build's check
// of every file, minutes for a big compressed game): shown as a count.
const COUNTED_STAGE = "Checking the game's files";
const counted = (j: Job) => j.stage === COUNTED_STAGE && !!j.total;
const countText = (j: Job) => t(j.stage) + ": " + t("{done} of {total} files", { done: String(j.done), total: String(j.total) });

function Steps(props: { j: Job; pct: number }) {
  const j = props.j, list = j.steps || [], at = j.step == null ? -1 : j.step;
  return (
    <div class={"steps" + (j.state === "running" ? "" : " quiet")}>
      {list.map((st, i) => {
        const cls = i < at ? "done" : i === at ? (j.state === "failed" ? "fail" : "cur") : "";
        const mark = i < at ? "✓" : i === at && j.state === "failed" ? "✕" : String(i + 1);
        return (
          <span class={"st " + cls}>
            <span class="m">{mark}</span>{t(st.label)}
            {i === at && j.state === "running" && j.total && !counted(j) ? <span class="p">{t("{n}%", { n: Math.floor(props.pct) })}</span> : null}
          </span>
        );
      })}
    </div>
  );
}

export function JobCard(props: { j: Job }) {
  const j = props.j, s = j.spec, r = j.result || {}, jt = jobText(j);
  const m = useJobMeta(j);
  // A dump: its game by title ID (this engine's games only), or the next-game placeholder.
  gameInfoVersion.value;
  const next = s.game === "next";
  const g = s.game && !next && !j.engine ? gameInfo(s.game) : null;
  const pct = j.total ? Math.min(100, 100 * j.done / j.total) : 0;
  // The bar is the whole job when the engine says how far (every step an equal share).
  const overall = j.overall != null && j.steps && j.steps.length ? j.overall / 10 : null;
  const barPct = overall != null ? overall : pct;
  // Steps worth listing: more than one, while it waits or runs, or the step a job failed in.
  const showSteps = !!j.steps && j.steps.length > 1 && (isActive(j) || (j.state === "failed" && j.step != null && j.step >= 0));
  let detail = "";
  if (j.state === "running") {
    const rate = rateOf(j);
    // With the steps listed, the current one names the stage and its own %:
    // the line keeps the whole job's figure, next to the bar it matches.
    detail = counted(j) ? [countText(j), j.elapsed != null ? t("{time} so far", { time: duration(j.elapsed) }) : ""].filter(Boolean).join("  ·  ")
      : [showSteps ? "" : t(j.stage), overall != null ? t("{n}%", { n: overall.toFixed(1) }) : j.total ? t("{n}%", { n: pct.toFixed(1) }) : "", rate > 1 ? bytes(rate) + "/s" : "",
      rate > 1 && j.total ? t("{time} left", { time: duration((j.total - j.done) / rate) }) : "", j.elapsed != null ? t("{time} so far", { time: duration(j.elapsed) }) : ""].filter(Boolean).join("  ·  ");
  } else if (j.state === "done") {
    detail = [tMethod(r.method), r.output_bytes ? bytes(r.output_bytes) : "", j.elapsed != null ? duration(j.elapsed) : "", r.source_deleted ? t("source deleted") : ""].filter(Boolean).join("  ·  ");
  } else if (j.state === "queued" && s.game && j.stage) {
    // A dump waits for its game (or its game closed): the engine says which.
    detail = [t(j.stage), cpText(j) ? t("Continues from {p}", { p: cpText(j) }) : ""].filter(Boolean).join("  ·  ");
  } else if (j.state === "queued") detail = cpText(j) ? t("Waiting · continues from {p}", { p: cpText(j) }) : t("Waiting for the job before it");
  else if (j.state === "paused") detail = cpText(j) ? t("Paused at {p} · resume to continue", { p: cpText(j) }) : t(j.stage || "Paused");
  else detail = j.finished ? date(j.finished) : "";
  const tags: string[] = [];
  if (j.engine) tags.push(t("on {engine}", { engine: j.engine.name }));
  if (s.kind === "convert") {
    tags.push(s.to);
    if (s.to === "ffpfsc") tags.push(t("level {n}", { n: s.level }));
    if (s.lz4) tags.push("LZ4 · " + s.lz4_profile);
    if (s.zstd) tags.push("zstd · " + t("level {n}", { n: s.zstd_level || 5 }));
    if (s.delete_source) tags.push(s.verify ? t("check, then delete source") : t("delete source"));
  }
  const notes = r.lz4 && r.lz4.profile && r.lz4.profile.notes ? r.lz4.profile.notes : [];
  const kind = s.kind === "convert" ? s.to : s.kind;
  const conv = CONVERTIBLE.indexOf(kind) >= 0;
  const sub = s.game ? (next ? "" : [g && g.version ? "v" + versionText(g.version) : "", s.game].filter(Boolean).join("  ·  "))
    : m ? [base(s.input), m.version ? "v" + m.version.replace(/^0+(?=\d)/, "") : "", m.title_id].filter(Boolean).join("  ·  ") : "";
  const icon = s.game ? (g && g.icon ? gameIconUrl(s.game) : null) : m && m.icon ? iconUrl({ path: m.from, mtime: 0 }) : null;
  return (
    <div class="card click" tabIndex={0} data-key={"j" + jobKey(j)} onClick={() => jobActions(j)}>
      <div class="hd">
        <Ico kind={s.game ? "game" : conv ? kind : "folder"} label={s.game ? t("GAME") : KIND_LABEL[kind]} icon={icon} />
        <div style="min-width:0;flex:1">
          <div class="ttl ellip">{!s.game && m && m.title ? m.title : jt.title}</div>
          {s.game ? (sub ? <div class="s ellip">{sub}</div> : null) : m ? <div class="s ellip"><PlatformPill meta={m} />{sub}</div> : null}
          <div class="to mono ellip">{jt.to}</div>
        </div>
        <span class={"state " + j.state}>{t(j.state)}</span>
      </div>
      {j.state === "running" ? <div class={"pbar" + (j.total || overall != null ? "" : " indet")}><div style={"width:" + barPct + "%"} /></div>
        : cpText(j) && isActive(j) ? <div class="pbar" style="opacity:.5"><div style={"width:" + cpPct(j) + "%"} /></div> : null}
      {showSteps ? <Steps j={j} pct={pct} /> : null}
      <div class="line"><span>{detail}</span><span>{tags.map((x) => <span class="tag">{x}</span>)}</span></div>
      {s.update ? <div class="line">{r.update ? t("Update merged: {from} → {to}", { from: versionText(r.update.base_version || "?"), to: versionText(r.update.update_version || "?") })
        : t("Update: {name}", { name: base(s.update) })}</div> : null}
      {r.update && r.update.kept_base && r.update.kept_base.length ? <div class="note">{t("Kept the game's {list}: the update's are not plain trophy files", { list: r.update.kept_base.map(base).join(", ") })}</div> : null}
      {r.ampr_emulator ? <div class="line">{t("AMPR emulator added: {path}", { path: shownPath(r.ampr_emulator) })}</div> : null}
      {r.ampr_removed && r.ampr_removed.length ? <div class="line">{t("AMPR emulator left out: {list}", { list: r.ampr_removed.join(", ") })}</div> : null}
      {r.backports_removed && r.backports_removed.length ? <div class="line">{t("ShadowMount+ backport removed: {list}", { list: r.backports_removed.map((p) => shownPath(p)).join(", ") })}</div> : null}
      {r.source_hidden ? <div class="line">{t("Source hidden from ShadowMount+ as {name}", { name: base(r.source_hidden) })}</div> : null}
      {isShared(s.input) && isActive(j) && !isSharedHere(s.input)
        ? <div class="note">{t("Reads {name} from a computer: keep Alembic open there, or pick the file again with From this computer…", { name: base(s.input) })}</div> : null}
      {r.smp_source ? <div class="note">{t("ShadowMount+ still uses {path} for this game. Hide it (⋯ on this job) to switch to the new one.", { path: shownPath(r.smp_source) })}</div> : null}
      {r.lz4 ? <div class="line">{t("LZ4: {a} of {b} files packed", { a: r.lz4.files_packed, b: r.lz4.files_total }) + " · " + bytes(r.lz4.packed_bytes) + " → " + bytes(r.lz4.volume_bytes)}</div> : null}
      {r.zstd ? <div class="line">{t("zstd: {a} of {b} files packed", { a: r.zstd.files_packed, b: r.zstd.files_total }) + " · " + bytes(r.zstd.packed_bytes) + " → " + bytes(r.zstd.volume_bytes)}</div> : null}
      {r.source_kept ? <div class="note">{t("Source kept: {why}", { why: t(r.source_kept) })}</div> : null}
      {notes.length ? <div class="note">{notes.map(tMsg).join(" ")}</div> : null}
      {r.warnings && r.warnings.length ? <div class="note">{r.warnings.map(tMsg).join(" ")}</div> : null}
      {j.error && j.state !== "cancelled" ? <div class="err">{tMsg(j.error)}</div> : null}
    </div>
  );
}
