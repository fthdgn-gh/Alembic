// SPDX-License-Identifier: GPL-3.0-or-later
// A game's update merged into the game: the update's files laid over the base
// game's, as the console's own union of app0 and patch0 shows them, served as
// one tree at the update's version. Any output can be written from it (a PS4
// package of category gd, an image, a folder), so a dumped update needs no
// update package of its own.
//
// PS4 (issue #12, a reporter's recipe tested on a PS5 Pro with two games):
// what belongs only to the update or to the dumper is left out
// (sce_sys/app/, sce_sys/changeinfo/, sce_discmap.plt, sce_discmap_patch.plt,
// decrypted/), and the game keeps the base's param.sfo with only APP_VER
// taken from the update's. An update's sce_sys/trophy/trophyNN.trp can be
// encrypted (no TRP signature); the console then refuses to start the game
// (issue #13), so the base's plain one is kept instead.
//
// PS5: the update's files win, nothing else changes (param.json is the
// update's, as in the console's union). Not yet tried on a console.
//
// Both: ampr_emu.index is left out (it lists the base's files; outputs make
// one again). LZ4- or zstd-packed inputs must be unpacked first (packed()).
#pragma once

#include "alembic/tree.hpp"

#include <memory>
#include <string>
#include <vector>

namespace alembic::game_update {

struct Merged {
    std::unique_ptr<tree::Source> tree; // reads from the two sources given to merge(): keep them open
    bool ps4 = false;
    std::string title_id;
    std::string base_version;   // PS4: APP_VER; PS5: param.json contentVersion
    std::string update_version;
    std::uint64_t replaced = 0; // update files that took the place of the game's
    std::uint64_t added = 0;    // update files the game did not have
    std::vector<std::string> left_out;  // paths left out of the merged game
    std::vector<std::string> kept_base; // the game's files kept over the update's (encrypted trophy files)
    std::vector<std::string> warnings;
};

// The update (its game root: a dump folder, image or package of the update)
// over the game. Fails when either has no game, when they are for different
// consoles or titles, or when a PS4 game has no param.sfo.
Result<Merged> merge(const tree::Source& base, const tree::Source& update);

// True when the tree holds LZ4 or zstd asset packs (unpack it before merge()).
bool packed(const tree::Source& source);

} // namespace alembic::game_update
