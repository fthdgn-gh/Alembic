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
import { ask } from "../../components/Dialogs";
import { toast } from "../../components/Toasts";
import { getNeeds } from "../../dialogs/getNeeds";

function names(list: Entry[], max = 6) {
  const shown = list.slice(0, max).map((e) => e.name).join("\n");
  return list.length > max ? shown + "\n" + t("and {n} more", { n: list.length - max }) : shown;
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
  try {
    const plan = await api<Plan>("POST", "/api/plan", { kind: "install", input: list[0].path });
    if (!await getNeeds(plan, "Installing needs {name}, which isn't downloaded yet.")) return false;
  } catch (err: any) { toast(tMsg(err.message), "bad"); return false; }
  const body = <div><div class="mono" style="white-space:pre-line">{names(list)}</div>
    <p class="muted">{on
      ? t("This engine builds the package while {name}'s installer reads it over the network: no package file is written. It reads the game three times; keep both engines running until it has finished (the Queue here and on {name}, then Downloads there).", { name: on.name })
      : t("Alembic builds the package while the console's installer reads it: no package file is written, so it takes only the installed game's space. It reads the game three times; keep the engine running until it has finished (Queue, then Downloads).")}</p></div>;
  const title = on ? (list.length === 1 ? t("Install this game on {name}?", { name: on.name }) : t("Install {n} games on {name}?", { n: list.length, name: on.name }))
    : list.length === 1 ? t("Install this game?") : plural(list.length, "Install {n} game?", "Install {n} games?");
  if (!await ask({ title, body, ok: t("Install") })) return false;
  const failed: string[] = [];
  let queued = 0;
  for (const e of list) {
    try { await api("POST", on ? "/api/peers/" + encodeURIComponent(on.id) + "/jobs" : "/api/jobs", { kind: "install", input: e.path }); queued++; }
    catch (err: any) { failed.push(e.name + ": " + tMsg(err.message)); }
  }
  if (queued) { toast(plural(queued, "{n} install queued", "{n} installs queued"), "ok"); refreshJobs(); }
  if (failed.length) toast(failed.length > 1 ? t("{first} (and {n} more)", { first: failed[0], n: failed.length - 1 }) : failed[0], "bad");
  return queued > 0;
}
