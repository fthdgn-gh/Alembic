// SPDX-License-Identifier: GPL-3.0-or-later
#include "alembic/convert.hpp"
#include "alembic/io.hpp"
#include "alembic/tree.hpp"
#include "test.hpp"

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <string>

using namespace alembic;

namespace {

std::vector<std::uint8_t> bytes(std::size_t size, std::uint8_t seed) {
    std::vector<std::uint8_t> data(size);
    for (std::size_t i = 0; i < size; ++i) data[i] = static_cast<std::uint8_t>(seed + i * 7 + (i >> 11));
    return data;
}

std::string make_game(const std::string& parent) {
    std::string root = parent + "/game";
    test::make_dir(root);
    test::make_dir(root + "/sce_sys");
    test::make_dir(root + "/Data");
    test::make_dir(root + "/Data/Empty");
    test::write_file(root + "/sce_sys/param.json", {'{', '"', 't', 'i', 't', 'l', 'e', 'I', 'd', '"', ':', '"', 'P', 'P',
                                                    'S', 'A', '0', '1', '2', '3', '4', '"', '}'});
    test::write_file(root + "/eboot.bin", bytes(300000, 1));
    test::write_file(root + "/Data/big.bin", bytes(2 * 1024 * 1024 + 17, 2));
    test::write_file(root + "/Data/\xC3\xA9t\xC3\xA9.txt", bytes(10, 3));
    test::write_file(root + "/Data/empty.bin", {});
    return root;
}

// Compares two folders file by file (names, sizes and contents).
void check_same_tree(const std::string& a, const std::string& b) {
    auto ta = tree::open_folder(a);
    auto tb = tree::open_folder(b);
    REQUIRE_OK(ta);
    REQUIRE_OK(tb);
    std::vector<std::pair<std::string, const tree::Node*>> stack{{"", &(*ta)->root()}};
    while (!stack.empty()) {
        auto [path, node] = stack.back();
        stack.pop_back();
        const tree::Node* other = tree::find((*tb)->root(), path);
        CHECK(other != nullptr);
        if (!other) continue;
        CHECK_EQ(node->children.size(), other->children.size());
        for (const tree::Node& child : node->children) {
            std::string child_path = path.empty() ? child.name : path + "/" + child.name;
            if (child.is_directory) stack.push_back({child_path, &child});
            else CHECK(test::read_file(a + "/" + child_path) == test::read_file(b + "/" + child_path));
        }
    }
}

} // namespace

TEST_CASE(convert_round_trips) {
    std::string tmp = test::make_temp_dir();
    std::string game = make_game(tmp);
    convert::Options options;
    options.ffpfsc.build_timestamp = 1;

    // folder -> ffpfsc -> folder
    auto r1 = convert::run(game, tmp + "/g.ffpfsc", convert::Format::ffpfsc, options);
    REQUIRE_OK(r1);
    CHECK(r1->detail == "PPSA01234.exfat");
    REQUIRE_OK(convert::run(tmp + "/g.ffpfsc", tmp + "/from_ffpfsc", convert::Format::folder, options));
    check_same_tree(game, tmp + "/from_ffpfsc");

    // ffpfsc -> exfat (unwrap) equals folder -> exfat
    REQUIRE_OK(convert::run(tmp + "/g.ffpfsc", tmp + "/unwrapped.exfat", convert::Format::exfat, options));
    REQUIRE_OK(convert::run(game, tmp + "/direct.exfat", convert::Format::exfat, options));
    CHECK(test::read_file(tmp + "/unwrapped.exfat") == test::read_file(tmp + "/direct.exfat"));

    // exfat -> folder, exfat --rebuild -> exfat (same layout, so same bytes)
    REQUIRE_OK(convert::run(tmp + "/direct.exfat", tmp + "/from_exfat", convert::Format::folder, options));
    check_same_tree(game, tmp + "/from_exfat");
#ifndef _WIN32
    // A folder game must keep the execute bit: the PS5 will not start an
    // eboot.bin without it (EACCES), nor load a module.
    CHECK(is_executable(tmp + "/from_exfat/eboot.bin"));
    CHECK(is_executable(tmp + "/from_exfat/sce_sys/param.json"));
#endif
    CHECK(!convert::run(tmp + "/direct.exfat", tmp + "/again.exfat", convert::Format::exfat, options).ok());
    options.rebuild = true;
    REQUIRE_OK(convert::run(tmp + "/direct.exfat", tmp + "/again.exfat", convert::Format::exfat, options));
    CHECK(test::read_file(tmp + "/again.exfat") == test::read_file(tmp + "/direct.exfat"));

    // exfat --rebuild -> ffpfsc names the payload from param.json, like a folder build,
    // and gives the same container.
    REQUIRE_OK(convert::run(tmp + "/direct.exfat", tmp + "/rebuilt.ffpfsc", convert::Format::ffpfsc, options));
    CHECK(test::read_file(tmp + "/rebuilt.ffpfsc") == test::read_file(tmp + "/g.ffpfsc"));

    // exfat -> ffpfsc without --rebuild wraps the image and keeps its file name
    options.rebuild = false;
    auto wrapped = convert::run(tmp + "/direct.exfat", tmp + "/wrapped.ffpfsc", convert::Format::ffpfsc, options);
    REQUIRE_OK(wrapped);
    CHECK(wrapped->detail == "direct.exfat");
}

TEST_CASE(convert_writes_ffpkg) {
    std::string tmp = test::make_temp_dir();
    std::string game = make_game(tmp); // non-ASCII name, empty file and folder
    convert::Options options;
    options.ufs2.timestamp = 1700000000;
    options.ufs2.process_id = 1;

    // folder -> ffpkg -> folder, and the volume name from param.json
    REQUIRE_OK(convert::run(game, tmp + "/g.ffpkg", convert::Format::ffpkg, options));
    REQUIRE_OK(convert::run(tmp + "/g.ffpkg", tmp + "/from_ffpkg", convert::Format::folder, options));
    check_same_tree(game, tmp + "/from_ffpkg");
    std::vector<std::uint8_t> image = test::read_file(tmp + "/g.ffpkg");
    CHECK(image.size() > 65536 + 0x2A8 + 9);
    CHECK(std::string(reinterpret_cast<const char*>(image.data()) + 65536 + 0x2A8, 9) == "PPSA01234");

    // Deterministic for a fixed time stamp and process ID; ffpkg -> ffpkg needs --rebuild.
    CHECK(!convert::run(tmp + "/g.ffpkg", tmp + "/again.ffpkg", convert::Format::ffpkg, options).ok());
    options.rebuild = true;
    REQUIRE_OK(convert::run(tmp + "/g.ffpkg", tmp + "/again.ffpkg", convert::Format::ffpkg, options));
    CHECK(test::read_file(tmp + "/again.ffpkg") == image);

    // ffpkg -> ffpfsc keeps the UFS2 payload; ffpfsc -> ffpkg unwraps it unchanged.
    options.rebuild = false;
    options.ffpfsc.build_timestamp = 1;
    REQUIRE_OK(convert::run(tmp + "/g.ffpkg", tmp + "/g.ffpfsc", convert::Format::ffpfsc, options));
    REQUIRE_OK(convert::run(tmp + "/g.ffpfsc", tmp + "/unwrapped.ffpkg", convert::Format::ffpkg, options));
    CHECK(test::read_file(tmp + "/unwrapped.ffpkg") == image);
}

TEST_CASE(convert_detects_and_refuses) {
    std::string tmp = test::make_temp_dir();
    test::write_file(tmp + "/junk.bin", bytes(5000, 9));
    CHECK(!convert::detect(tmp + "/junk.bin").ok());
    test::write_file(tmp + "/fake.pkg", {0x7F, 'F', 'I', 'H', 0, 0, 0, 0});
    auto fpkg = convert::detect(tmp + "/fake.pkg");
    REQUIRE_OK(fpkg);
    CHECK(*fpkg == convert::Format::fpkg);
    CHECK(!convert::run(tmp + "/fake.pkg", tmp + "/x.exfat", convert::Format::exfat).ok());
    CHECK(convert::guess_output_format("a/b.FFPFSC") == std::optional<convert::Format>(convert::Format::ffpfsc));
    CHECK(convert::guess_output_format("out/") == std::optional<convert::Format>(convert::Format::folder));
    CHECK(!convert::guess_output_format("noext"));
}

// The check before a source is deleted, by digests (each side can be worked
// out on its own engine): the same answers as comparing the files.
TEST_CASE(convert_digests_match_compare) {
    std::string tmp = test::make_temp_dir();
    std::string game = make_game(tmp);
    convert::Options options;
    REQUIRE_OK(convert::run(game, tmp + "/g.exfat", convert::Format::exfat, options));
    auto a = convert::digest_tree(game);
    auto b = convert::digest_tree(tmp + "/g.exfat");
    REQUIRE_OK(a);
    REQUIRE_OK(b);
    CHECK_EQ(a->size(), std::size_t(5));
    convert::Comparison same = convert::compare_digests(*a, *b);
    CHECK(same.same());
    CHECK_EQ(same.files, std::uint64_t(5));
    auto bytewise = convert::compare(game, tmp + "/g.exfat");
    REQUIRE_OK(bytewise);
    CHECK(bytewise->same() && bytewise->files == same.files && bytewise->bytes == same.bytes);
    // A changed file and a missing one.
    REQUIRE_OK(convert::run(tmp + "/g.exfat", tmp + "/changed", convert::Format::folder, options));
    test::write_file(tmp + "/changed/eboot.bin", bytes(300000, 9));
    (void)remove_file(tmp + "/changed/Data/empty.bin");
    auto c = convert::digest_tree(tmp + "/changed");
    REQUIRE_OK(c);
    convert::Comparison diff = convert::compare_digests(*a, *c);
    CHECK(diff.different.size() == 1 && diff.different[0] == "eboot.bin");
    CHECK(diff.only_in_a.size() == 1 && diff.only_in_a[0] == "Data/empty.bin");
    // Text and back, with names that need escaping.
    std::vector<convert::FileDigest> odd = *a;
    odd.push_back({"Data/a%b\nc\rd", 3, {}});
    std::sort(odd.begin(), odd.end(), [](const auto& x, const auto& y) { return x.path < y.path; });
    auto back = convert::digests_from_text(convert::digests_to_text(odd));
    REQUIRE_OK(back);
    CHECK(back->size() == odd.size());
    CHECK(convert::compare_digests(odd, *back).same());
    CHECK(!convert::digests_from_text("not a digest line\n").ok());
}

TEST_CASE(convert_running_game_tree_is_read_briefly) {
    // A running game's tree: each read opens and closes its file, and once the
    // game closes nothing is read any more (the conversion stops).
    std::string tmp = test::make_temp_dir();
    std::string game = make_game(tmp);
    auto closing = std::make_shared<std::atomic<bool>>(false);
    auto tree = tree::open_folder(game, closing);
    REQUIRE_OK(tree);
    const tree::Node* eboot = tree::find((*tree)->root(), "eboot.bin");
    CHECK(eboot != nullptr);
    if (!eboot) return;
    auto file = (*tree)->open(*eboot);
    REQUIRE_OK(file);
    std::vector<std::uint8_t> head(16);
    REQUIRE_OK((*file)->read_at(0, MutableBytes(head.data(), head.size())));
    std::vector<std::uint8_t> whole = test::read_file(game + "/eboot.bin");
    CHECK(head == std::vector<std::uint8_t>(whole.begin(), whole.begin() + 16));
    closing->store(true);
    CHECK(!(*file)->read_at(0, MutableBytes(head.data(), head.size())).ok());
    CHECK(!(*tree)->open(*eboot).ok());

    // A conversion of it stops instead of finishing.
    convert::Options options;
    options.input_closing = closing;
    CHECK(!convert::run(game, tmp + "/out.exfat", convert::Format::exfat, options).ok());
    closing->store(false);
    REQUIRE_OK(convert::run(game, tmp + "/out.exfat", convert::Format::exfat, options));
}

// Paths the executables name that exist only with other letter case.
TEST_CASE(convert_case_scan) {
    std::string tmp = test::make_temp_dir();
    std::string root = tmp + "/game";
    for (const char* d : {"", "/sce_sys", "/data", "/data/textures", "/movies", "/Audio"}) test::make_dir(root + d);
    test::write_file(root + "/sce_sys/param.json", {'{', '}'});
    for (const char* f : {"/data/Foo.pak", "/data/textures/bar.dds", "/movies/intro.mp4", "/Audio/music.bnk"})
        test::write_file(root + f, {1, 2, 3});
    std::string ascii;
    for (const char* s : {"/app0/Data/Foo.pak",       // folder differs
                          "data/Foo.pak",             // exact
                          "Textures\\BAR.dds",        // relative to a folder, file differs
                          "app0:/sce_sys/param.json", // exact
                          "audio/%s.bnk",             // a folder of a path made at run time
                          "Audio/music.bnk",          // exact
                          "nothing/here.dat"})        // not in the game at all
        ascii += std::string(s) + '\0';
    std::vector<std::uint8_t> eboot(ascii.begin(), ascii.end());
    for (char c : std::string("Movies/Intro.mp4")) { // UTF-16
        eboot.push_back(static_cast<std::uint8_t>(c));
        eboot.push_back(0);
    }
    eboot.insert(eboot.end(), {0, 0});
    test::write_file(root + "/eboot.bin", eboot);
    test::write_file(root + "/data/levels.json", {'"', 'D', 'A', 'T', 'A', '/', 'f', 'o', 'o', '.', 'p', 'a', 'k', '"'});

    auto scan = convert::case_scan(root);
    REQUIRE_OK(scan);
    std::map<std::string, std::string> got;
    for (const auto& m : scan->mismatches) got[m.wanted] = m.found;
    CHECK_EQ(got.size(), std::size_t(5));
    CHECK(got["Data/Foo.pak"] == "data/Foo.pak");
    CHECK(got["Textures/BAR.dds"] == "data/textures/bar.dds");
    CHECK(got["audio/"] == "Audio/");
    CHECK(got["Movies/Intro.mp4"] == "movies/intro.mp4");
    CHECK(got["DATA/foo.pak"] == "data/Foo.pak");
    CHECK_EQ(scan->files_read, std::uint64_t(3)); // eboot.bin and the two .json
    CHECK(scan->exact >= 3);
}
