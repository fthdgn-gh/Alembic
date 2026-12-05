// SPDX-License-Identifier: GPL-3.0-or-later
// The Images tab's list (src/engine/images.hpp): what the scan finds and how
// a game's AMPR emulator is judged.
#include "images.hpp"
#include "test.hpp"

#include "alembic/io.hpp"

#include <algorithm>
#include <string>

using namespace alembic;
using namespace alembic::engine;

namespace {

void write_text(const std::string& path, const std::string& text) {
    test::write_file(path, std::vector<std::uint8_t>(text.begin(), text.end()));
}

void make_game(const std::string& dir, const char* title_id, bool imports) {
    test::make_dir(dir);
    test::make_dir(dir + "/sce_sys");
    std::vector<std::uint8_t> eboot(5000, 0);
    if (imports) std::copy_n("libSceAmpr", 10, eboot.begin() + 100);
    test::write_file(dir + "/eboot.bin", eboot);
    const std::string param = std::string("{\"titleId\":\"") + title_id + "\",\"contentVersion\":\"01.000.000\"}";
    test::write_file(dir + "/sce_sys/param.json", std::vector<std::uint8_t>(param.begin(), param.end()));
}

bool has(const std::vector<images::Found>& found, const std::string& path) {
    return std::any_of(found.begin(), found.end(), [&](const images::Found& f) { return f.path == path; });
}

} // namespace

TEST_CASE(images_scan_finds_folders_images_and_packages) {
    const std::string root = test::make_temp_dir();
    make_game(root + "/A", "PPSA00001", true);
    test::make_dir(root + "/group");
    make_game(root + "/group/B", "PPSA00002", true);  // one level down
    make_game(root + "/.hidden", "PPSA00003", true);  // hidden from ShadowMount+: listed
    test::make_dir(root + "/.Trashes");
    make_game(root + "/.Trashes/C", "PPSA00005", true); // inside a hidden folder: not searched
    test::make_dir(root + "/backports");
    make_game(root + "/backports/PPSA00004", "PPSA00004", true); // not a game source
    test::write_file(root + "/game.ffpfsc", std::vector<std::uint8_t>(16, 0));
    test::write_file(root + "/game.PKG", std::vector<std::uint8_t>(16, 0));
    test::write_file(root + "/notes.txt", std::vector<std::uint8_t>(4, 0));
    const auto found = images::scan({root});
    CHECK(has(found, root + "/A"));
    CHECK(has(found, root + "/group/B"));
    CHECK(has(found, root + "/.hidden"));
    CHECK(has(found, root + "/game.ffpfsc"));
    CHECK(has(found, root + "/game.PKG"));
    CHECK(!has(found, root + "/.Trashes/C"));
    CHECK(!has(found, root + "/backports/PPSA00004"));
    CHECK(!has(found, root + "/notes.txt"));
    CHECK(found.size() == 5);
    for (const auto& f : found) {
        if (f.path == root + "/game.PKG") CHECK(f.kind == "fpkg");
        if (f.path == root + "/game.ffpfsc") CHECK(f.kind == "ffpfsc" && f.size == 16);
        if (f.path == root + "/group/B") CHECK(f.kind == "folder" && f.folder == root + "/group");
    }
}

TEST_CASE(images_entries_carry_the_ampr_state) {
    const std::string root = test::make_temp_dir();
    EngineConfig config;
    config.state_dir = root + "/state";
    config.roots = {root};
    test::make_dir(config.state_dir);
    make_game(root + "/needs", "PPSA00001", true);
    make_game(root + "/plain", "PPSA00002", false);
    make_game(root + "/custom", "PPSA00003", true);
    test::make_dir(root + "/custom/fakelib");
    test::write_file(root + "/custom/fakelib/libSceAmpr.sprx", std::vector<std::uint8_t>(64, 7));

    auto needs = images::entry_json({root + "/needs", "folder", root, 0, 0, ""}, config);
    CHECK(needs["name"].str() == "needs");
    CHECK(needs["game"].boolean());
    CHECK(!needs["hidden"].boolean());
    CHECK(needs["allowed"].boolean());
    CHECK(needs["ampr"]["status"].str() == "missing");
    CHECK(needs["ampr"]["target"].str() == "ampr_runtime"); // nothing downloaded: ampr_emu

    CHECK(images::ampr_of({root + "/plain", "folder", root, 0, 0, ""}, config)["status"].str() == "none");
    CHECK(images::ampr_of({root + "/x.pkg", "fpkg", root, 0, 0, ""}, config).is_null());

    auto custom = images::ampr_of({root + "/custom", "folder", root, 0, 0, ""}, config);
    CHECK(custom["status"].str() == "unknown");
    CHECK(custom["where"].str() == "game");
    CHECK(custom["emulator"].is_null());
}

TEST_CASE(images_downloads_are_searched_for_packages_only) {
    const std::string root = test::make_temp_dir();
    test::make_dir(root + "/app");
    test::make_dir(root + "/app/deep");
    test::make_dir(root + "/app/deep/er");
    test::write_file(root + "/top.pkg", std::vector<std::uint8_t>(8, 0));
    test::write_file(root + "/app/deep/er/game.PKG", std::vector<std::uint8_t>(8, 0));
    test::write_file(root + "/app/image.ffpfsc", std::vector<std::uint8_t>(8, 0)); // not a package: left out
    test::make_dir(root + "/.cache");
    test::write_file(root + "/.cache/hidden.pkg", std::vector<std::uint8_t>(8, 0)); // in a hidden folder: left out
    make_game(root + "/app/Folder", "PPSA00009", true); // a game folder: left out
    const auto found = images::scan_packages(root);
    CHECK(found.size() == 2);
    CHECK(has(found, root + "/top.pkg"));
    CHECK(has(found, root + "/app/deep/er/game.PKG"));
    for (const auto& f : found) CHECK(f.kind == "fpkg");
}

TEST_CASE(images_alembic_app_is_not_an_apr_user) {
    // The app's texts name libSceAmpr; the check must not take it for a game.
    const std::string root = test::make_temp_dir();
    EngineConfig config;
    config.state_dir = root + "/state";
    config.roots = {root};
    test::make_dir(config.state_dir);
    make_game(root + "/PPSA99594", "PPSA99594", true);
    make_game(root + "/PPSA99595", "PPSA99595", true);
    CHECK(images::ampr_of({root + "/PPSA99594", "folder", root, 0, 0, ""}, config)["status"].str() == "none");
    CHECK(images::ampr_of({root + "/PPSA99595", "folder", root, 0, 0, ""}, config)["status"].str() == "none");
    // An "ampr_emu" job on it is refused.
    JobSpec spec;
    spec.kind = "ampr_emu";
    spec.input = root + "/PPSA99594";
    auto r = run_job(spec, config, {});
    CHECK(!r.ok());
}

TEST_CASE(images_repair_alembic_app_removes_only_what_the_job_wrote) {
    const std::string root = test::make_temp_dir();
    EngineConfig config;
    config.state_dir = root + "/state";
    config.backports_root = root + "/data-backports";
    const std::string scan = root + "/homebrew";
    test::make_dir(scan);
    // An image install's backport, as the job wrote it: removed.
    test::make_dir(config.backports_root);
    test::make_dir(config.backports_root + "/PPSA99594");
    test::make_dir(config.backports_root + "/PPSA99594/fakelib");
    test::write_file(config.backports_root + "/PPSA99594/fakelib/libSceAmpr.sprx", std::vector<std::uint8_t>(8, 1));
    test::write_file(config.backports_root + "/PPSA99594/ampr_emu.index", std::vector<std::uint8_t>(8, 2));
    // A scan folder's backport with something else in it: left alone.
    test::make_dir(scan + "/backports");
    test::make_dir(scan + "/backports/PPSA99594");
    test::make_dir(scan + "/backports/PPSA99594/fakelib");
    test::write_file(scan + "/backports/PPSA99594/fakelib/libSceAmpr.sprx", std::vector<std::uint8_t>(8, 1));
    test::write_file(scan + "/backports/PPSA99594/fakelib/other.sprx", std::vector<std::uint8_t>(8, 3));
    // A game's backport: never touched.
    test::make_dir(scan + "/backports/PPSA01234");
    test::make_dir(scan + "/backports/PPSA01234/fakelib");
    test::write_file(scan + "/backports/PPSA01234/fakelib/libSceAmpr.sprx", std::vector<std::uint8_t>(8, 1));
    // The app as a folder, with the two files added: they go, the app stays.
    make_game(scan + "/Alembic", "PPSA99594", true);
    test::make_dir(scan + "/Alembic/fakelib");
    test::write_file(scan + "/Alembic/fakelib/libSceAmpr.sprx", std::vector<std::uint8_t>(8, 1));
    test::write_file(scan + "/Alembic/ampr_emu.index", std::vector<std::uint8_t>(8, 2));

    const auto removed = images::repair_alembic_app(config, {scan});
    CHECK(!path_exists(config.backports_root + "/PPSA99594"));
    CHECK(is_regular_file(scan + "/backports/PPSA99594/fakelib/libSceAmpr.sprx"));
    CHECK(is_regular_file(scan + "/backports/PPSA01234/fakelib/libSceAmpr.sprx"));
    CHECK(!path_exists(scan + "/Alembic/fakelib"));
    CHECK(!path_exists(scan + "/Alembic/ampr_emu.index"));
    CHECK(is_regular_file(scan + "/Alembic/eboot.bin"));
    CHECK(!removed.empty());
}

TEST_CASE(images_backports_of_a_title_are_found_and_removed) {
    const std::string root = test::make_temp_dir();
    EngineConfig config;
    config.state_dir = root + "/state";
    config.backports_root = root + "/data-backports";
    const std::string scan = root + "/homebrew";
    test::make_dir(scan);
    test::make_dir(scan + "/games");
    // The title's backports: in the fallback folder and below a scan folder.
    test::make_dir(config.backports_root);
    test::make_dir(config.backports_root + "/PPSA01234");
    test::make_dir(config.backports_root + "/PPSA01234/fakelib");
    test::write_file(config.backports_root + "/PPSA01234/fakelib/libSceAmpr.sprx", std::vector<std::uint8_t>(8, 1));
    test::make_dir(scan + "/games/backports");
    test::make_dir(scan + "/games/backports/PPSA01234");
    test::write_file(scan + "/games/backports/PPSA01234/eboot.bin", std::vector<std::uint8_t>(8, 2));
    // Another title's: stays.
    test::make_dir(config.backports_root + "/PPSA05678");
    test::write_file(config.backports_root + "/PPSA05678/x.bin", std::vector<std::uint8_t>(8, 3));

    CHECK(images::backports_of("PPSA01234", config, {scan}).size() == 2);
    // A malformed title ID never names a whole backports folder (or anything else).
    for (const char* bad : {"", ".", "..", "PPSA0123", "ppsa01234", "PPSA0123/", "../PPSA01"})
        CHECK(images::backports_of(bad, config, {scan}).empty());
    std::string error;
    CHECK(images::remove_backports("", config, {scan}, &error).empty());
    CHECK(path_exists(config.backports_root + "/PPSA01234"));

    const auto removed = images::remove_backports("PPSA01234", config, {scan}, &error);
    CHECK(removed.size() == 2);
    CHECK(error.empty());
    CHECK(!path_exists(config.backports_root + "/PPSA01234"));
    CHECK(!path_exists(scan + "/games/backports/PPSA01234"));
    CHECK(is_directory(scan + "/games/backports"));
    CHECK(is_regular_file(config.backports_root + "/PPSA05678/x.bin"));
}

TEST_CASE(install_job_keeps_the_backport_when_the_install_fails) {
    const std::string root = test::make_temp_dir();
    EngineConfig config;
    config.state_dir = root + "/state";
    config.backports_root = root + "/state/backports";
    test::make_dir(config.state_dir);
    test::make_dir(config.state_dir + "/homebrew");
    make_game(config.state_dir + "/homebrew/Game", "PPSA01234", true);
    test::make_dir(config.backports_root);
    test::make_dir(config.backports_root + "/PPSA01234");
    test::write_file(config.backports_root + "/PPSA01234/x.bin", std::vector<std::uint8_t>(8, 1));
    config.roots = {root};
    JobSpec spec;
    spec.kind = "install";
    spec.input = config.state_dir + "/homebrew/Game";
    spec.remove_backport = true;
    spec.hide_source = true;
    spec.keep_ampr_emu = true;
    // No package keys here (and no installer off the console): the install fails.
    auto r = run_job(spec, config, {});
    CHECK(!r.ok());
    CHECK(is_regular_file(config.backports_root + "/PPSA01234/x.bin"));
    // Nor is the game hidden from ShadowMount+.
    CHECK(is_directory(config.state_dir + "/homebrew/Game"));
    CHECK(!path_exists(config.state_dir + "/homebrew/.Game"));
    // The spec keeps the choices through the queue's JSON.
    auto back = JobSpec::from_json(spec.to_json());
    CHECK(back.ok() && back->remove_backport && back->hide_source && back->keep_ampr_emu);
}

TEST_CASE(shadowmount_sees_images_and_game_folders_in_its_scan_folders) {
    const std::string root = test::make_temp_dir();
    const std::string scan = root + "/homebrew";
    test::make_dir(scan);
    test::make_dir(scan + "/games");
    test::make_dir(scan + "/.old");
    test::make_dir(scan + "/backports");
    make_game(scan + "/games/Game", "PPSA01234", false);
    make_game(scan + "/.Hidden", "PPSA01235", false);
    test::make_dir(scan + "/games/NotAGame");
    for (const char* f : {"/a.ffpfsc", "/games/b.exfat", "/c.pkg", "/.d.ffpkg", "/.old/e.ffpfs", "/backports/f.ffpfsc", "/g.txt"})
        test::write_file(scan + f, std::vector<std::uint8_t>(8, 1));
    test::write_file(root + "/h.ffpfsc", std::vector<std::uint8_t>(8, 1));
    const std::vector<std::string> dirs = {scan + "/"};
    // ShadowMount+'s default depth: right in a scan folder only.
    CHECK(images::shadowmount_sees(scan + "/a.ffpfsc", dirs, 1));
    CHECK(!images::shadowmount_sees(scan + "/games/b.exfat", dirs, 1));
    CHECK(!images::shadowmount_sees(scan + "/games/Game", dirs, 1));
    // scan_depth = 2: one folder below too.
    CHECK(images::shadowmount_sees(scan + "/games/b.exfat", dirs, 2));
    CHECK(images::shadowmount_sees(scan + "/games/Game/", dirs, 2));
    CHECK(!images::shadowmount_sees(scan + "/games/NotAGame", dirs, 2)); // no eboot.bin, no param.json
    CHECK(!images::shadowmount_sees(scan + "/c.pkg", dirs, 2));          // packages are never mounted
    CHECK(!images::shadowmount_sees(scan + "/.d.ffpkg", dirs, 2));       // hidden
    CHECK(!images::shadowmount_sees(scan + "/.Hidden", dirs, 2));
    CHECK(!images::shadowmount_sees(scan + "/.old/e.ffpfs", dirs, 2));   // in a hidden folder
    CHECK(!images::shadowmount_sees(scan + "/backports/f.ffpfsc", dirs, 2));
    CHECK(!images::shadowmount_sees(scan + "/g.txt", dirs, 2));
    CHECK(!images::shadowmount_sees(root + "/h.ffpfsc", dirs, 2));       // not in a scan folder
    CHECK(!images::shadowmount_sees(scan, dirs, 2));
    CHECK(!images::shadowmount_sees(root + "/homebrewx/a.ffpfsc", dirs, 2));

    // The depth from config.ini: flat, in its [scan] section, or the default.
    EngineConfig config;
    config.shadowmount_config = root + "/config.ini";
    CHECK(images::scan_depth(config) == 1); // no file
    write_text(config.shadowmount_config, "scanpath=/data/homebrew\nscan_depth=3\n");
    CHECK(images::scan_depth(config) == 3);
    write_text(config.shadowmount_config, "[general]\ndepth=7\n[scan]\ndepth = 2\n");
    CHECK(images::scan_depth(config) == 2);
    write_text(config.shadowmount_config, "scan_depth=0\n");
    CHECK(images::scan_depth(config) == 1);
}

TEST_CASE(ampr_emu_job_refuses_titles_that_do_not_use_the_apr) {
    const std::string root = test::make_temp_dir();
    EngineConfig config;
    config.state_dir = root + "/state";
    config.roots = {root};
    test::make_dir(config.state_dir);
    test::make_dir(config.state_dir + "/runtime");
    test::write_file(config.state_dir + "/runtime/libSceAmpr.sprx", std::vector<std::uint8_t>(32, 9)); // an emulator to add
    make_game(root + "/plain", "PPSA00002", false);
    JobSpec spec;
    spec.kind = "ampr_emu";
    spec.input = root + "/plain";
    auto r = run_job(spec, config, {});
    CHECK(!r.ok());
    if (!r.ok()) CHECK(r.error().message.find("does not use the console's APR") != std::string::npos);
    CHECK(!path_exists(root + "/plain/fakelib"));
    // A game that uses it still gets it.
    make_game(root + "/needs", "PPSA00001", true);
    spec.input = root + "/needs";
    CHECK(run_job(spec, config, {}).ok());
    CHECK(is_regular_file(root + "/needs/fakelib/libSceAmpr.sprx"));
}
