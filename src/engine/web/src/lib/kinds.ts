// SPDX-License-Identifier: GPL-3.0-or-later
// What kinds of entries there are, and what can be converted.
import type { Entry } from "../api/types";
import { cachedMeta } from "../api/meta";

export const CONVERTIBLE = ["fpkg", "exfat", "ffpfsc", "ffpkg", "ffpfs"];
export const KIND_LABEL: Record<string, string> = { fpkg: "PKG", exfat: "EXFAT", ffpfsc: "FFPFSC", ffpkg: "FFPKG", ffpfs: "FFPFS", folder: "FOLDER", file: "FILE" };
export const isConvertible = (e: Entry) => CONVERTIBLE.indexOf(e.kind) >= 0 || !!e.game;
// A PS5 update package: installed as it is, never converted (its files need
// the game it updates). Known once its game info has come.
export const isUpdatePackage = (e: Entry) => e.kind === "fpkg" && !!(cachedMeta(e) || { update: false }).update;

// ShadowMount+ skips names that start with "." and keeps one source per
// game while that source exists: hiding the old one makes it switch.
// Alembic's own app and its Probe Bench: never given the AMPR emulator (their
// texts name libSceAmpr; adding it kept the app from starting, 0.6.0).
export const isAlembicTitle = (titleId: string | null | undefined) => titleId === "PPSA99594" || titleId === "PPSA99595";
export const isHiddenName = (name: string) => name.length > 1 && name[0] === ".";
