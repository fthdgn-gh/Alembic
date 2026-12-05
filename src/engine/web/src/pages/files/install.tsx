// SPDX-License-Identifier: GPL-3.0-or-later
// Install… on images and game folders: each becomes an installed game with no
// package file. The engine builds the package twice for its header and
// digests, then a third time while the console's installer reads it, so the
// only space it takes is the installed game's (engine: run_streamed_install).
// On a PC, "Install on <console>…": this engine builds it (serve_package) while
// a paired console's engine installs it (run_remote_install).
import type { Entry, Peer, Plan } from "../../api/types";
import { api } from "../../api/client";
import { info, peers } from "../../state/engine";
import { refreshJobs } from "../../state/jobs";
import { t, tMsg, plural } from "../../lib/i18n";
import { ask, choose } from "../../components/Dialogs";
import { toast } from "../../components/Toasts";
import { getNeeds } from "../../dialogs/getNeeds";
import { shownPath } from "../../state/paths";

function names(list: Entry[], max = 6) {
  const shown = list.slice(0, max).map((e) => e.name).join("\n");
  return list.length > max ? shown + "\n" + t("and {n} more", { n: list.length - max }) : shown;
}

// ShadowMount+'s backports of games about to be installed: with kstuff running
// next to it, ShadowMount+ lays a backport over the installed game of that
// title too, not only over its image. Asks whether to delete them once
// installed. Resolves with the paths whose jobs get remove_backport (none
// when no game has one), or null when cancelled. `plans`: those already asked for.
export async function backportsToRemove(list: Entry[], plans: Record<string, Plan> = {}): Promise<string[] | null> {
  const found: { path: string; folders: string[] }[] = [];
  for (const e of list) {
    let plan = plans[e.path];
    if (!plan) try { plan = await api<Plan>("POST", "/api/plan", { kind: "install", input: e.path }); } catch (err) { continue; }
    if (plan.backports && plan.backports.length) found.push({ path: e.path, folders: plan.backports });
  }
  if (!found.length) return [];
  const folders: string[] = [];
  for (const f of found) for (const d of f.folders) folders.push(d);
  const one = list.length === 1;
  const answer = await choose<"remove" | "keep">(one ? t("ShadowMount+ backport found")
    : plural(found.length, "{n} game has a backport", "{n} games have backports"), [
    { label: one ? t("Remove it once installed") : t("Remove them once installed"), value: "remove",
      sub: t("With kstuff running next to ShadowMount+, the installed game starts with the backport too. An image of the game that ShadowMount+ still mounts loses it as well.") },
    { label: one ? t("Keep it") : t("Keep them"), value: "keep", sub: t("The installed game may start with it") },
  ], folders.map((d) => shownPath(d)).join("\n"));
  if (answer === null) return null;
  return answer === "remove" ? found.map((f) => f.path) : [];
}

type InstallExtra = { remove_backport?: boolean; hide_source?: boolean; keep_ampr_emu?: boolean };

// What Install… asks after its confirmation, each only where it applies (○
// cancels the install): the game's ShadowMount+ backport (backportsToRemove);
// hiding an image ShadowMount+ mounts from where it is, which it otherwise
// keeps mounting over the installed game (on by default); and keeping the
// AMPR emulator the game carries, left out by default (issue #7). `on`: a
// paired console installs it, so neither its backports nor its ShadowMount+
// are known here. Resolves with each path's job fields, or null.
// Its plans read the games' emulators, so they come after the confirmation.
async function installOptions(list: Entry[], on?: Peer): Promise<Record<string, InstallExtra> | null> {
  // With "ampr": reading the game's emulator takes seconds on a big compressed image.
  toast(list.length === 1 ? t("Checking…") : t("Checking {n} games…", { n: list.length }));
  await Promise.all(list.map((e) => api<Plan>("POST", "/api/plan", { kind: "install", input: e.path, ampr: true })
    .then((p) => { plans[e.path] = p; }, () => { /* asked about nothing */ })));
  const plans: Record<string, Plan> = {};
  const extra: Record<string, InstallExtra> = {};
  const set = (path: string, f: InstallExtra) => { extra[path] = { ...(extra[path] || {}), ...f }; };
  const one = list.length === 1;
  if (!on) {
    const drop = await backportsToRemove(list, plans);
    if (drop === null) return null;
    for (const p of drop) set(p, { remove_backport: true });
    const seen = list.filter((e) => plans[e.path] && plans[e.path].shadowmount_sees);
    if (seen.length) {
      const answer = await choose<"hide" | "keep">(one ? t("ShadowMount+ mounts this image") : plural(seen.length, "ShadowMount+ mounts {n} image", "ShadowMount+ mounts {n} images"), [
        { label: one ? t("Hide it once installed") : t("Hide them once installed"), value: "hide",
          sub: t("Renames it to .name, so ShadowMount+ stops mounting it over the installed game. Show it again from Files.") },
        { label: one ? t("Leave it as it is") : t("Leave them as they are"), value: "keep", sub: t("ShadowMount+ may start the image instead of the installed game") },
      ], seen.map((e) => shownPath(e.path)).join("\n"));
      if (answer === null) return null;
      if (answer === "hide") for (const e of seen) set(e.path, { hide_source: true });
    }
  }
  const carry = list.filter((e) => plans[e.path] && (plans[e.path].ships_emulator || plans[e.path].lz4_packs || plans[e.path].zstd_packs));
  if (carry.length) {
    const answer = await choose<"drop" | "keep">(one ? t("The game's AMPR emulator") : plural(carry.length, "AMPR emulator in {n} game", "AMPR emulator in {n} games"), [
      { label: t("Leave it out"), value: "drop", sub: t("An installed game reads with the console's own APR: the emulator is left out and its asset packs unpacked") },
      { label: t("Keep it"), value: "keep", sub: t("Only for a game that needs it installed") },
    ], carry.map((e) => shownPath(e.path)).join("\n"));
    if (answer === null) return null;
    if (answer === "keep") for (const e of carry) set(e.path, { keep_ampr_emu: true });
  }
  return extra;
}

// Paired consoles that can install a game of this engine's (not when this is one).
export function installConsoles(): Peer[] {
  if (!info.value || info.value.platform === "ps5" || !peers.value) return [];
  return peers.value.engines.filter((e) => e.paired && !e.offline && e.platform === "ps5");
}

// True when at least one was queued. `on`: a paired console (this engine builds the package).
export async function installGames(list: Entry[], on?: Peer): Promise<boolean> {
  if (!on && (!info.value || info.value.platform !== "ps5")) { toast(t("Installing needs the engine running on a PS5"), "bad"); return false; }
  if (!list.length) return false;
  // The package keys, as for a conversion to FPKG (asked for once; this engine's
  // also when a console installs it, since this one builds the package).
  let first: Plan;
  try {
    first = await api<Plan>("POST", "/api/plan", { kind: "install", input: list[0].path });
    if (!await getNeeds(first, "Installing needs {name}, which isn't downloaded yet.")) return false;
  } catch (err: any) { toast(tMsg(err.message), "bad"); return false; }
  const body = <div><div class="mono" style="white-space:pre-line">{names(list)}</div>
    <p class="muted">{on
      ? t("This engine builds the package while {name}'s installer reads it over the network: no package file is written. It reads the game three times; keep both engines running until it has finished (the Queue here and on {name}, then Downloads there).", { name: on.name })
      : t("Alembic builds the package while the console's installer reads it: no package file is written, so it takes only the installed game's space. It reads the game three times; keep the engine running until it has finished (Queue, then Downloads).")}</p></div>;
  const title = on ? (list.length === 1 ? t("Install this game on {name}?", { name: on.name }) : t("Install {n} games on {name}?", { n: list.length, name: on.name }))
    : list.length === 1 ? t("Install this game?") : plural(list.length, "Install {n} game?", "Install {n} games?");
  if (!await ask({ title, body, ok: t("Install") })) return false;
  const extra = await installOptions(list, on);
  if (extra === null) return false;
  const failed: string[] = [];
  let queued = 0;
  for (const e of list) {
    const job = { kind: "install", input: e.path, ...(extra[e.path] || {}) };
    try { await api("POST", on ? "/api/peers/" + encodeURIComponent(on.id) + "/jobs" : "/api/jobs", job); queued++; }
    catch (err: any) { failed.push(e.name + ": " + tMsg(err.message)); }
  }
  if (queued) { toast(plural(queued, "{n} install queued", "{n} installs queued"), "ok"); refreshJobs(); }
  if (failed.length) toast(failed.length > 1 ? t("{first} (and {n} more)", { first: failed[0], n: failed.length - 1 }) : failed[0], "bad");
  return queued > 0;
}
