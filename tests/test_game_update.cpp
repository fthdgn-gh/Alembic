// SPDX-License-Identifier: GPL-3.0-or-later
// A PS5 game's update merged into it (game_update.hpp). PS4 updates are
// tested in test_ps4.cpp (they need its keys to build packages).
#include "alembic/convert.hpp"
#include "alembic/game_update.hpp"
#include "alembic/tree.hpp"
#include "test.hpp"

#include <string>

using namespace alembic;

namespace {

std::vector<std::uint8_t> bytes(std::size_t size, std::uint8_t seed) {
    std::vector<std::uint8_t> data(size);
    for (std::size_t i = 0; i < size; ++i) data[i] = static_cast<std::uint8_t>(seed + i * 13 + (i >> 9));
    return data;
}

std::vector<std::uint8_t> text(const std::string& s) { return {s.begin(), s.end()}; }

std::vector<std::uint8_t> param_json(const std::string& title_id, const std::string& version) {
    return text("{\"titleId\":\"" + title_id + "\",\"contentVersion\":\"" + version + "\"}");
}

std::string make_game(const std::string& tmp) {
    std::string g = tmp + "/game";
    for (const char* d : {"", "/sce_sys", "/Data", "/Data/Movies"}) test::make_dir(g + d);
    test::write_file(g + "/sce_sys/param.json", param_json("PPSA01234", "01.000.000"));
    test::write_file(g + "/eboot.bin", bytes(30000, 1));
    test::write_file(g + "/Data/level1.bin", bytes(5000, 2));
    test::write_file(g + "/Data/Movies/intro.bik", bytes(7000, 3));
    test::write_file(g + "/ampr_emu.index", bytes(64, 4));
    return g;
}

// The update's game one folder down, as an unpacked dump may be.
std::string make_update(const std::string& tmp) {
    std::string u = tmp + "/update/PPSA01234-patch";
    for (const char* d : {"/update", "/update/PPSA01234-patch", "/update/PPSA01234-patch/sce_sys",
                          "/update/PPSA01234-patch/data"})
        test::make_dir(tmp + d);
    test::write_file(u + "/sce_sys/param.json", param_json("PPSA01234", "01.004.000"));
    test::write_file(u + "/eboot.bin", bytes(31000, 11));
    test::write_file(u + "/data/level1.bin", bytes(5100, 12)); // other case than the game's Data/
    test::write_file(u + "/data/level2.bin", bytes(600, 13));
    return tmp + "/update";
}

std::vector<std::uint8_t> read(const tree::Source& t, const std::string& path) {
    const tree::Node* n = tree::find(t.root(), path);
    if (!n) return {};
    auto f = t.open(*n);
    if (!f.ok()) return {};
    std::vector<std::uint8_t> out(static_cast<std::size_t>(n->size));
    if (!out.empty() && !(*f)->read_at(0, out).ok()) return {};
    return out;
}

} // namespace

TEST_CASE(ps5_update_laid_over_the_game) {
    std::string tmp = test::make_temp_dir();
    std::string game = make_game(tmp);
    std::string upd = make_update(tmp);
    auto g = tree::open_folder(game);
    auto u = tree::open_folder(upd);
    REQUIRE_OK(g);
    REQUIRE_OK(u);
    auto m = game_update::merge(**g, **u);
    REQUIRE_OK(m);
    CHECK(!m->ps4);
    CHECK(m->title_id == "PPSA01234");
    CHECK(m->base_version == "01.000.000");
    CHECK(m->update_version == "01.004.000");
    CHECK(m->replaced == 3); // param.json, eboot.bin, level1.bin
    CHECK(m->added == 1);
    CHECK(m->left_out == std::vector<std::string>{"ampr_emu.index"});
    CHECK(m->warnings.empty());
    const tree::Source& t = *m->tree;
    CHECK(read(t, "sce_sys/param.json") == param_json("PPSA01234", "01.004.000"));
    CHECK(read(t, "eboot.bin") == bytes(31000, 11));
    // A folder the two name in other letter case is one folder, named as the update has it.
    CHECK(read(t, "data/level1.bin") == bytes(5100, 12));
    CHECK(read(t, "data/level2.bin") == bytes(600, 13));
    CHECK(read(t, "data/Movies/intro.bik") == bytes(7000, 3));
    CHECK(tree::find(t.root(), "ampr_emu.index") == nullptr);
    CHECK(t.real_path(*tree::find(t.root(), "data/Movies/intro.bik")).find("/game/Data/Movies/intro.bik") != std::string::npos);
    CHECK(t.real_path(*tree::find(t.root(), "eboot.bin")).find("/PPSA01234-patch/eboot.bin") != std::string::npos);

    // Through convert: a folder of the merged game.
    convert::Options o;
    o.update = upd;
    auto r = convert::run(game, tmp + "/out/", convert::Format::folder, o);
    REQUIRE_OK(r);
    CHECK(r->update.has_value());
    CHECK(test::read_file(tmp + "/out/data/level2.bin") == bytes(600, 13));
    CHECK(test::read_file(tmp + "/out/data/Movies/intro.bik") == bytes(7000, 3));
}

TEST_CASE(ps5_update_checks_what_it_is_given) {
    std::string tmp = test::make_temp_dir();
    std::string game = make_game(tmp);
    std::string upd = make_update(tmp);
    auto g = tree::open_folder(game);
    REQUIRE_OK(g);
    // Another title's update.
    test::write_file(upd + "/PPSA01234-patch/sce_sys/param.json", param_json("PPSA05678", "01.004.000"));
    auto u = tree::open_folder(upd);
    REQUIRE_OK(u);
    auto m = game_update::merge(**g, **u);
    CHECK(!m.ok());
    if (!m.ok()) CHECK(m.error().message.find("PPSA05678") != std::string::npos);
    // An older one merges, with a warning.
    test::write_file(upd + "/PPSA01234-patch/sce_sys/param.json", param_json("PPSA01234", "00.900.000"));
    auto older = tree::open_folder(upd);
    REQUIRE_OK(older);
    auto m2 = game_update::merge(**g, **older);
    REQUIRE_OK(m2);
    CHECK(m2->warnings.size() == 1);
    // Something that is no game at all.
    test::make_dir(tmp + "/empty");
    auto e = tree::open_folder(tmp + "/empty");
    REQUIRE_OK(e);
    CHECK(!game_update::merge(**g, **e).ok());
}
