// SPDX-License-Identifier: GPL-3.0-or-later
// The package writer's parallel paths give the same bytes as the serial ones.
#include "alembic/fpkg_build.hpp"
#include "alembic/lz4pack.hpp"
#include "alembic/zstdpack.hpp"
#include "test.hpp"

#include <algorithm>
#include <cstdio>
#include <vector>

using namespace alembic;
using namespace alembic::fpkg::build;

namespace {

class VectorSink final : public ByteSink {
public:
    Status write(Bytes data) override {
        bytes.insert(bytes.end(), data.begin(), data.end());
        return {};
    }
    std::vector<std::uint8_t> bytes;
};

struct Built {
    std::vector<std::uint8_t> bytes;
    OuterPfs pfs;
};

// Two files: one of 200.5 blocks (several batches and a partial block), and
// a small signed one, like pfs_image.dat and naps_pkg_layout.dat.
Built build_outer(unsigned threads) {
    OuterOptions o;
    o.content_id = "UP0000-TEST00000_00-0000000000000000";
    o.passcode = std::string(32, '0');
    for (int i = 0; i < 16; ++i) o.seed[i] = static_cast<std::uint8_t>(i * 9);
    o.threads = threads;
    VectorSink sink;
    OuterPfsWriter w(sink, o);
    std::vector<std::uint8_t> data(200 * kInnerBlock + kInnerBlock / 2);
    std::uint32_t x = 7;
    for (auto& b : data) b = static_cast<std::uint8_t>((x = x * 1664525u + 1013904223u) >> 24);
    Built out;
    if (!w.begin_file("pfs_image.dat", false).ok()) return out;
    // Odd write sizes, so blocks are assembled across calls.
    for (std::size_t at = 0; at < data.size();) {
        std::size_t n = std::min<std::size_t>(12345, data.size() - at);
        if (!w.write(Bytes(data.data() + at, n)).ok()) return out;
        at += n;
    }
    if (!w.end_file(data.size()).ok()) return out;
    std::vector<std::uint8_t> small(3000, 0x5A);
    if (!w.begin_file("naps_pkg_layout.dat", true).ok() || !w.write(small).ok() || !w.end_file(small.size()).ok()) return out;
    auto pfs = w.finish();
    if (!pfs.ok()) return out;
    out.pfs = std::move(*pfs);
    out.bytes = std::move(sink.bytes);
    return out;
}

} // namespace

TEST_CASE(fpkg_outer_pfs_threads_match_serial) {
    Built serial = build_outer(1);
    Built parallel = build_outer(4);
    CHECK(!serial.bytes.empty());
    CHECK(serial.bytes.size() == static_cast<std::size_t>(serial.pfs.block_count) * kInnerBlock);
    CHECK(serial.bytes == parallel.bytes);
    CHECK(serial.pfs.block_digests == parallel.pfs.block_digests);
    CHECK(serial.pfs.superblock_plaintext == parallel.pfs.superblock_plaintext);
    CHECK_EQ(serial.pfs.block_count, parallel.pfs.block_count);
}

// ---- package checkpoints ----
#include "alembic/convert.hpp"
#include "alembic/io.hpp"
#include "alembic/resume.hpp"

#include <string>

namespace {

// ProsperoPkgTool's public key moduli, from its checkout when it is there.
std::string keys_folder() {
    std::string k = test::source_dir() + "/.refs/ProsperoPkgTool/ProsperoPkgTool/Keys";
    if (is_regular_file(k + "/passcode.bin") && is_regular_file(k + "/mount_image.bin")) return k;
    return "";
}

std::vector<std::uint8_t> pattern(std::size_t size, std::uint32_t seed) {
    std::vector<std::uint8_t> d(size);
    std::uint32_t x = seed * 2654435761u + 1;
    for (std::size_t i = 0; i < size; ++i) d[i] = i < 4 ? 0 : static_cast<std::uint8_t>((x = x * 1664525u + 1013904223u) >> 24);
    return d;
}

std::string make_package_game(const std::string& parent) {
    std::string root = parent + "/game";
    test::make_dir(root);
    test::make_dir(root + "/sce_sys");
    test::make_dir(root + "/data");
    std::string param = "{\"titleId\":\"TEST00000\",\"contentId\":\"UP0000-TEST00000_00-0000000000000000\","
                        "\"contentVersion\":\"01.000.000\"}";
    test::write_file(root + "/sce_sys/param.json", std::vector<std::uint8_t>(param.begin(), param.end()));
    test::write_file(root + "/sce_sys/keystone", pattern(96, 9));
    test::write_file(root + "/eboot.bin", pattern(700000, 1));
    test::write_file(root + "/data/a.bin", pattern(3 * 1024 * 1024 + 5, 2));
    test::write_file(root + "/data/b.bin", pattern(1500000, 3));
    test::write_file(root + "/data/c.bin", pattern(10, 4));
    // Compressible, so a Kraken build has pieces of every size on disk.
    std::vector<std::uint8_t> text;
    for (std::uint32_t i = 0; text.size() < 2 * 1024 * 1024; ++i) {
        std::string line = "line " + std::to_string(i * 7919 % 100003) + " of the alembic test game\n";
        text.insert(text.end(), line.begin(), line.end());
    }
    test::write_file(root + "/data/t.txt", text);
    return root;
}

convert::Options package_options(const std::string& keys, unsigned threads) {
    convert::Options o;
    o.fpkg.keys_folder = keys;
    std::array<std::uint8_t, 16> seed{};
    for (int i = 0; i < 16; ++i) seed[i] = static_cast<std::uint8_t>(0x10 + i);
    o.fpkg.seed = seed;
    o.fpkg.threads = threads;
    return o;
}

} // namespace

TEST_CASE(fpkg_resume_matches_uninterrupted) {
    std::string keys = keys_folder();
    if (keys.empty()) {
        std::printf("  (skipped: no ProsperoPkgTool key moduli in .refs)\n");
        return;
    }
    std::string tmp = test::make_temp_dir();
    std::string game = make_package_game(tmp);
    for (auto [threads, compression] : {std::pair{1u, fpkg::build::Compression::stored},
                                        std::pair{3u, fpkg::build::Compression::stored},
                                        std::pair{1u, fpkg::build::Compression::kraken},
                                        std::pair{3u, fpkg::build::Compression::kraken}}) {
        const bool kraken = compression == fpkg::build::Compression::kraken;
        std::string reference = tmp + "/ref.pkg", output = tmp + "/out.pkg";
        convert::Options plain = package_options(keys, threads);
        plain.fpkg.compression = compression;
        plain.overwrite = true;
        REQUIRE_OK(convert::run(game, reference, convert::Format::fpkg, plain));
        for (bool latest : {false, true}) {
            std::vector<resume::State> saved;
            resume::Session session;
            session.partial_path = output + ".partial";
            session.interval = 256 * 1024;
            session.save = [&](const resume::State& s) {
                saved.push_back(s);
                return Status{};
            };
            convert::Options o = plain;
            o.resume = &session;
            (void)remove_file(output);
            auto stopped = convert::run(game, output, convert::Format::fpkg, o, [&](const ProgressEvent&) { return saved.size() < 5; });
            CHECK(!stopped.ok());
            CHECK(saved.size() >= 5);
            if (saved.size() < 5) return;
            CHECK(is_regular_file(session.partial_path + ".state"));
            CHECK(is_regular_file(session.partial_path + ".digests"));
            CHECK(is_regular_file(session.partial_path + ".chunks") == kraken);
            // A crash leaves torn data past the checkpoint.
            std::vector<std::uint8_t> partial = test::read_file(session.partial_path);
            partial.insert(partial.end(), 100000, 0xA5);
            test::write_file(session.partial_path, partial);
            session.from = latest ? saved.back() : saved[2];
            // An older checkpoint's side file is gone (it was replaced): only the latest can continue.
            if (!latest) {
                auto stale = convert::run(game, output, convert::Format::fpkg, o);
                CHECK(!stale.ok());
                CHECK(!stale.ok() && stale.error().message.find("checkpoint") != std::string::npos);
                session.from = saved.back();
            }
            std::uint64_t first_done = ~std::uint64_t{0};
            auto resumed = convert::run(game, output, convert::Format::fpkg, o, [&](const ProgressEvent& e) {
                if (first_done == ~std::uint64_t{0} && e.total && e.stage == std::string_view("Building the inner image")) first_done = e.done;
                return true;
            });
            REQUIRE_OK(resumed);
            CHECK(resumed->resumable);
            CHECK(first_done != ~std::uint64_t{0} && first_done > 4 * session.interval); // did not start over
            CHECK(test::read_file(output) == test::read_file(reference));
            CHECK(!path_exists(session.partial_path));
            CHECK(!path_exists(session.partial_path + ".state"));
            CHECK(!path_exists(session.partial_path + ".digests"));
            CHECK(!path_exists(session.partial_path + ".chunks"));
            // A checkpoint is only good for the compression it was made with.
            if (kraken) {
                convert::Options other = o;
                other.fpkg.compression = fpkg::build::Compression::stored;
                session.from = saved.back();
                (void)remove_file(output);
                auto wrong = convert::run(game, output, convert::Format::fpkg, other);
                CHECK(!wrong.ok());
            }
        }
        if (kraken) CHECK(test::read_file(reference).size() < 7 * 1024 * 1024); // the text shrank
    }
}

#include "alembic/crypto.hpp"
#include "alembic/fpkg.hpp"
#include "alembic/fpkg_inner.hpp"
#include "alembic/fpkg_ps4.hpp"
#include "alembic/fpkg_install.hpp"
#include "alembic/bytes.hpp"

#include <cstring>

// The installed form (fpkg_install.hpp): the split writer gives the same bytes
// as the whole package, and the files made from it follow the installer's.
TEST_CASE(fpkg_install_layout) {
    std::string keys = keys_folder();
    if (keys.empty()) {
        std::printf("  (skipped: no ProsperoPkgTool key moduli in .refs)\n");
        return;
    }
    std::string tmp = test::make_temp_dir();
    std::string game = make_package_game(tmp);
    convert::Options o = package_options(keys, 2);
    REQUIRE_OK(convert::run(game, tmp + "/whole.pkg", convert::Format::fpkg, o));
    o.fpkg.si_path = tmp + "/app.si";
    REQUIRE_OK(convert::run(game, tmp + "/app.pkg", convert::Format::fpkg, o));
    std::vector<std::uint8_t> whole = test::read_file(tmp + "/whole.pkg"), app = test::read_file(tmp + "/app.pkg"),
                              si = test::read_file(tmp + "/app.si");
    CHECK_EQ(app.size() + si.size(), whole.size());
    CHECK(std::equal(app.begin(), app.end(), whole.begin()));
    CHECK(std::equal(si.begin(), si.end(), whole.begin() + static_cast<std::ptrdiff_t>(app.size())));

    auto file = File::open(tmp + "/whole.pkg", File::Mode::read);
    REQUIRE_OK(file);
    auto package = fpkg::read_package(*file);
    REQUIRE_OK(package);
    const fpkg::CntEntry* param = nullptr;
    for (const auto& e : package->entries)
        if (e.id == 0x2000) param = &e;
    CHECK(param != nullptr);
    if (!param) return;
    auto param_json = fpkg::read_entry(*file, *package, *param);
    REQUIRE_OK(param_json);
    Bytes head(whole.data(), 0x10000), cnt(whole.data() + package->cnt_offset, 0x1000);
    auto in = fpkg::install::make_inputs(head, cnt, app.size(), *param_json, si);
    REQUIRE_OK(in);
    CHECK(in->title_id == "TEST00000");
    CHECK(in->master_version == "01.00"); // from contentVersion: the test game has no masterVersion
    auto files = fpkg::install::make_files(*in, "/data/x.pkg");
    REQUIRE_OK(files);
    auto from_files = fpkg::install::read_inputs(tmp + "/app.pkg", tmp + "/app.si");
    REQUIRE_OK(from_files);
    auto again = fpkg::install::make_files(*from_files, "/data/x.pkg");
    REQUIRE_OK(again);
    CHECK(again->app_pbm == files->app_pbm && again->app_json == files->app_json && again->d0_pdb == files->d0_pdb);
    auto members = fpkg::install::read_stored_zip(si);
    REQUIRE_OK(members);
    bool found = false;
    for (const auto& [name, data] : *members)
        if (name == "config/UP0000-TEST00000_00-0000000000000000/playgo-chunk.crc") found = data == files->app_crc;
    CHECK(found);

    const std::vector<std::uint8_t>& pbm = files->app_pbm;
    const std::uint64_t blocks = (app.size() + 0xFFFF) / 0x10000, bitmap = (blocks + 7) / 8;
    CHECK_EQ(pbm.size(), 0x100 + bitmap + 32);
    if (pbm.size() != 0x100 + bitmap + 32) return;
    CHECK(std::memcmp(pbm.data(), "pdbmTEST00000\0" "01.00\0", 20) == 0);
    CHECK_EQ(get_u64(&pbm[0x20]), static_cast<std::uint64_t>(app.size()));
    CHECK(std::memcmp(&pbm[0x60], cnt.data() + 0xFE0, 32) == 0);
    CHECK_EQ(get_u32(&pbm[0xAC]), static_cast<std::uint32_t>(bitmap));
    std::uint64_t bits = 0;
    for (std::uint64_t i = 0; i < bitmap; ++i) bits += static_cast<unsigned>(__builtin_popcount(pbm[0x100 + i]));
    CHECK_EQ(bits, blocks);
    crypto::Digest sha = crypto::sha256(Bytes(pbm.data(), pbm.size() - 32));
    CHECK(std::memcmp(sha.data(), pbm.data() + pbm.size() - 32, 32) == 0);

    for (const std::vector<std::uint8_t>* pdb : {&files->d0_pdb, &files->d1_pdb}) {
        CHECK(pdb->size() > 8);
        if (pdb->size() <= 8) return;
        CHECK_EQ(get_u32(pdb->data()), 1u);
        CHECK_EQ(get_u32(pdb->data() + pdb->size() - 4), crypto::crc32c(Bytes(pdb->data(), pdb->size() - 4)));
        std::size_t at = 4, records = 0;
        while (at + 12 <= pdb->size() - 4) {
            CHECK_EQ(get_u32(pdb->data() + at + 4), get_u32(pdb->data() + at + 8));
            at += 12 + get_u32(pdb->data() + at + 4);
            ++records;
        }
        CHECK_EQ(at, pdb->size() - 4);
        CHECK_EQ(records, std::size_t{52});
    }
    CHECK_EQ(files->d0_pdb.size(), files->d1_pdb.size());

    std::string json(files->app_json.begin(), files->app_json.end()), xml(files->app_xml.begin(), files->app_xml.end());
    CHECK(json.find("\"originalFileSize\":" + std::to_string(app.size()) + ",") != std::string::npos);
    CHECK(json.find("\"url\":\"\\/data\\/x.pkg\"") != std::string::npos);
    CHECK(xml.rfind("<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<psproject fmt=\"playgo-status\" version=\"2000\">", 0) == 0);
    CHECK(xml.find("<chunk_status chunk_count=\"1\"><chunks language_mask=\"18446744073709551615\" scenario_mask=\"1\">"
                   "<chunk id=\"0\" locus=\"3\" req_locus=\"3\"/></chunks><scenarios><scenario>0</scenario></scenarios>") !=
          std::string::npos);
}

// Issue #7: a package of a game that went through an image or folder with
// the AMPR emulator (or LZ4 or zstd packs) is the package of the game itself,
// byte for byte; --keep-ampr-emu packages it as it is.
TEST_CASE(fpkg_leaves_out_the_ampr_emulator) {
    std::string keys = keys_folder();
    if (keys.empty()) {
        std::printf("  (skipped: no ProsperoPkgTool key moduli in .refs)\n");
        return;
    }
    std::string tmp = test::make_temp_dir();
    std::string game = make_package_game(tmp);
    test::write_file(tmp + "/libSceAmpr.sprx", pattern(12345, 7));
    auto emulator_file = File::open(tmp + "/libSceAmpr.sprx", File::Mode::read);
    REQUIRE_OK(emulator_file);
    std::shared_ptr<const RandomAccess> emulator = std::make_shared<File>(std::move(*emulator_file));
    convert::Options pkg = package_options(keys, 2);
    std::string reference = tmp + "/ref.pkg";
    auto clean = convert::run(game, reference, convert::Format::fpkg, pkg);
    REQUIRE_OK(clean);
    CHECK(clean->ampr_removed.empty());
    const std::vector<std::uint8_t> want = test::read_file(reference);

    // The same game with ampr_emu, LZ4 packs or zstd packs, in a folder.
    convert::Options with_emu;
    with_emu.ampr_emulator = emulator;
    with_emu.ampr_emulator_always = true;
    convert::Options with_lz4;
    {
        auto folder = tree::open_folder(game);
        REQUIRE_OK(folder);
        lz4pack::PackOptions p;
        p.config = lz4pack::automatic_profile((*folder)->root());
        p.config.workers = 2;
        p.timestamp = 1700000000;
        p.runtime_module = emulator;
        with_lz4.lz4 = p;
    }
    convert::Options with_zstd;
    {
        zstdpack::PackOptions p;
        p.timestamp = 1700000000;
        p.workers = 2;
        p.runtime_module = emulator;
        p.spill_path = tmp + "/zstd-frames.tmp";
        with_zstd.zstd = p;
    }
    int n = 0;
    for (const convert::Options* via : {&with_emu, &with_lz4, &with_zstd}) {
        std::string folder = tmp + "/via" + std::to_string(++n) + "/";
        auto made = convert::run(game, folder, convert::Format::folder, *via);
        REQUIRE_OK(made);
        CHECK(is_regular_file(folder + "fakelib/libSceAmpr.sprx"));
        CHECK(is_regular_file(folder + "ampr_emu.index"));

        std::string out = tmp + "/clean" + std::to_string(n) + ".pkg";
        auto r = convert::run(folder, out, convert::Format::fpkg, pkg);
        REQUIRE_OK(r);
        CHECK(std::find(r->ampr_removed.begin(), r->ampr_removed.end(), "fakelib/libSceAmpr.sprx") != r->ampr_removed.end());
        CHECK(std::find(r->ampr_removed.begin(), r->ampr_removed.end(), "ampr_emu.index") != r->ampr_removed.end());
        auto same = convert::compare(reference, out); // a package adds its own sce_sys files
        REQUIRE_OK(same);
        CHECK(same->only_in_a.empty());
        CHECK(same->only_in_b.empty());
        CHECK(same->different.empty());
        CHECK(test::read_file(out) == want);

        // Kept: the emulator goes into the package.
        convert::Options keep = pkg;
        keep.keep_ampr_emulator = true;
        std::string kept = tmp + "/kept" + std::to_string(n) + ".pkg";
        auto k = convert::run(folder, kept, convert::Format::fpkg, keep);
        REQUIRE_OK(k);
        CHECK(k->ampr_removed.empty());
        auto in = convert::open(kept);
        REQUIRE_OK(in);
        CHECK(tree::find(in->tree->root(), "fakelib/libSceAmpr.sprx") != nullptr);
    }
}

namespace {

// A playgo-chunk.dat with `masks.size()` chunks (one extent each, 64 KiB
// apart) and two scenarios, laid out as packages from other tools carry them.
std::vector<std::uint8_t> multi_chunk_playgo(const std::string& content_id, const std::vector<std::uint64_t>& masks) {
    const std::size_t n = masks.size();
    std::vector<std::uint8_t> labels, scen_labels;
    std::vector<std::uint32_t> label_at;
    for (std::size_t i = 0; i < n; ++i) {
        label_at.push_back(static_cast<std::uint32_t>(labels.size()));
        std::string l = "Chunk #" + std::to_string(i);
        labels.insert(labels.end(), l.begin(), l.end());
        labels.push_back(0);
    }
    for (const char* s : {"Scenario #0", "Scenario #1"}) scen_labels.insert(scen_labels.end(), s, s + std::strlen(s) + 1);
    auto align = [](std::size_t v) { return (v + 15) & ~std::size_t(15); };
    const std::size_t attrs = 0x100, ids = align(attrs + n * 0x20), labs = align(ids + n * 4), ext = align(labs + labels.size()),
                      sattrs = align(ext + n * 16), schunks = align(sattrs + 2 * 0x20), slabs = align(schunks + 2 * n * 2),
                      end = align(slabs + scen_labels.size());
    std::vector<std::uint8_t> d(end, 0);
    put_u32(&d[0], 0x78676C70);
    put_u16(&d[4], 0x1000);
    put_u16(&d[8], 1);
    put_u16(&d[0xA], static_cast<std::uint16_t>(n));
    put_u16(&d[0xE], 2);
    put_u32(&d[0x10], static_cast<std::uint32_t>(end));
    put_u16(&d[0x16], 1);
    put_u32(&d[0x30], 0x11);
    std::memcpy(&d[0x40], content_id.data(), content_id.size());
    const std::size_t sec[][2] = {{attrs, n * 0x20}, {ids, n * 4}, {labs, labels.size()}, {ext, n * 16},
                                  {sattrs, 2 * 0x20}, {schunks, 2 * n * 2}, {slabs, scen_labels.size()}};
    for (std::size_t s = 0; s < 7; ++s) {
        put_u32(&d[0xC0 + s * 8], static_cast<std::uint32_t>(sec[s][0]));
        put_u32(&d[0xC4 + s * 8], static_cast<std::uint32_t>(sec[s][1]));
    }
    for (std::size_t i = 0; i < n; ++i) {
        std::uint8_t* c = &d[attrs + i * 0x20];
        put_u32(c, 0x00030080);
        put_u32(c + 4, 1);
        put_u32(c + 8, 0x11);
        put_u64(c + 0x10, masks[i]);
        put_u32(c + 0x18, static_cast<std::uint32_t>(i * 4));
        put_u32(c + 0x1C, label_at[i]);
        put_u32(&d[ids + i * 4], static_cast<std::uint32_t>(i));
        put_u64(&d[ext + i * 16], i * 0x10000);
        put_u64(&d[ext + i * 16 + 8], 0x10000);
    }
    for (std::size_t s = 0; s < 2; ++s) {
        std::uint8_t* a = &d[sattrs + s * 0x20];
        put_u32(a, 0x21);
        put_u16(a + 0x14, 1);
        put_u16(a + 0x16, static_cast<std::uint16_t>(n));
        put_u32(a + 0x18, static_cast<std::uint32_t>(s * n * 2));
        put_u32(a + 0x1C, s ? 12 : 0);
        for (std::size_t i = 0; i < n; ++i) put_u16(&d[schunks + s * n * 2 + i * 2], static_cast<std::uint16_t>(s ? n - 1 - i : i));
    }
    std::memcpy(&d[labs], labels.data(), labels.size());
    std::memcpy(&d[slabs], scen_labels.data(), scen_labels.size());
    return d;
}

} // namespace

TEST_CASE(playgo_single_chunk_project_joins_languages) {
    auto parsed = parse_playgo_chunk(multi_chunk_playgo("UP0000-TEST00000_00-0000000000000000", {0xF0, 0x0F, 0x100}));
    REQUIRE_OK(parsed);
    CHECK_EQ(parsed->chunks.size(), 3u);
    CHECK_EQ(parsed->scenarios.size(), 2u);
    PlayGoProject one = single_chunk_project(*parsed);
    CHECK_EQ(one.chunks.size(), 1u);
    CHECK_EQ(one.scenarios.size(), 1u);
    CHECK(one.chunks[0].language_mask == 0x1FFu);
    CHECK(one.scenarios[0].chunks == std::vector<int>{0});
}

// A game's own PlayGo chunks: kept by default in the layout the console's
// installer takes (aligned sections, the extent count at 0x20; NOTES
// 2026-12-04), one chunk with one_playgo_chunk (0.8.0's way, the same package
// as a game without the file), img_create's layout with keep_playgo_chunks.
TEST_CASE(fpkg_playgo_chunks) {
    std::string keys = keys_folder();
    if (keys.empty()) {
        std::printf("  (skipped: no ProsperoPkgTool key moduli in .refs)\n");
        return;
    }
    std::string tmp = test::make_temp_dir();
    std::string game = make_package_game(tmp);
    convert::Options pkg = package_options(keys, 2);
    std::string reference = tmp + "/ref.pkg";
    REQUIRE_OK(convert::run(game, reference, convert::Format::fpkg, pkg));

    // 14 chunks whose languages together are all of them.
    std::vector<std::uint64_t> masks(14, 0);
    masks[0] = 0xFFFFFFFF00000000ULL;
    masks[13] = 0x00000000FFFFFFFFULL;
    test::write_file(game + "/sce_sys/playgo-chunk.dat", multi_chunk_playgo("UP0000-TEST00000_00-0000000000000000", masks));
    auto sce_sys_dat = [](const std::string& package, const std::string& name) -> std::vector<std::uint8_t> {
        auto in = convert::open(package);
        if (!in.ok()) return {};
        const tree::Node* node = tree::find(in->tree->root(), "sce_sys/" + name);
        if (!node) return {};
        auto file = in->tree->open(*node);
        if (!file.ok()) return {};
        std::vector<std::uint8_t> data(static_cast<std::size_t>(node->size));
        if (!(*file)->read_at(0, data).ok()) return {};
        return data;
    };
    auto chunk_dat = [&](const std::string& package) { return sce_sys_dat(package, "playgo-chunk.dat"); };

    convert::Options one = pkg;
    one.one_playgo_chunk = true;
    std::string single = tmp + "/one.pkg";
    REQUIRE_OK(convert::run(game, single, convert::Format::fpkg, one));
    CHECK(test::read_file(single) == test::read_file(reference));

    std::string console = tmp + "/console.pkg";
    REQUIRE_OK(convert::run(game, console, convert::Format::fpkg, pkg));
    {
        auto data = chunk_dat(console);
        CHECK(data.size() >= 0x100);
        if (data.size() < 0x100) return;
        auto parsed = parse_playgo_chunk(data);
        REQUIRE_OK(parsed);
        CHECK_EQ(parsed->chunks.size(), 14u);
        CHECK_EQ(parsed->scenarios.size(), 2u);
        CHECK_EQ(data.size() % 16, 0u);
        CHECK_EQ(get_u32(&data[0x10]), data.size());
        CHECK_EQ(data[0x1E], 0x85);
        CHECK_EQ(get_u32(&data[0x20]), get_u32(&data[0xDC]) / 16); // the extent count
        for (std::size_t at = 0xC0; at < 0xF8; at += 8) CHECK_EQ(get_u32(&data[at]) % 16, 0u);
        // Chunk 0 owns both extents; they cover the package up to the CNT.
        CHECK_EQ(get_u32(&data[0x100 + 4]), 2u);
        CHECK_EQ(get_u32(&data[0x100 + 0x20 + 4]), 0u);
    }

    convert::Options keep = pkg;
    keep.keep_playgo_chunks = true;
    std::string kept = tmp + "/kept.pkg";
    REQUIRE_OK(convert::run(game, kept, convert::Format::fpkg, keep));
    auto parsed = parse_playgo_chunk(chunk_dat(kept));
    REQUIRE_OK(parsed);
    CHECK_EQ(parsed->chunks.size(), 14u);
    CHECK(chunk_dat(kept) != chunk_dat(console));

    // A game whose chunks all name one language: the header (0x38) names
    // that one too, in both layouts, as the console records it as the
    // installed languages (NOTES 2026-12-05).
    test::write_file(game + "/sce_sys/playgo-chunk.dat",
                     multi_chunk_playgo("UP0000-TEST00000_00-0000000000000000", std::vector<std::uint64_t>(14, 1ULL << 62)));
    for (bool single_chunk : {false, true}) {
        convert::Options o = pkg;
        o.one_playgo_chunk = single_chunk;
        std::string out = tmp + (single_chunk ? "/one-language-1.pkg" : "/one-language.pkg");
        REQUIRE_OK(convert::run(game, out, convert::Format::fpkg, o));
        auto data = chunk_dat(out);
        CHECK(data.size() >= 0x120);
        if (data.size() < 0x120) return;
        CHECK(get_u64(&data[0x38]) == 1ULL << 62);
        CHECK(get_u64(&data[0x110]) == 1ULL << 62); // chunk 0
    }

    // The game's own file tables put data/c.bin in chunk 13 and name a file
    // the package does not have: the package's tables keep its chunk, leave
    // the missing file out, and chunk 13 owns a 64 KiB extent before the
    // tail (NOTES 2026-12-05).
    const std::uint64_t c_bin = inner_path_hash("DATA/C.BIN"), eboot = inner_path_hash("EBOOT.BIN"),
                        gone = inner_path_hash("DATA/GONE.BIN");
    std::vector<std::uint64_t> named = {c_bin, eboot, gone};
    std::sort(named.begin(), named.end());
    std::vector<std::uint8_t> hash_table(0x38 + named.size() * 8, 0), ficm(0x10 + named.size() * 2, 0);
    put_u32(&hash_table[0], 1);
    put_u32(&hash_table[8], 0x38);
    put_u32(&hash_table[0x24], static_cast<std::uint32_t>(named.size()));
    put_u32(&ficm[0], 1);
    put_u32(&ficm[8], 0x10);
    for (std::size_t i = 0; i < named.size(); ++i) {
        put_u64(&hash_table[0x38 + i * 8], named[i]);
        put_u16(&ficm[0x10 + i * 2], named[i] == c_bin ? 13 : 0);
    }
    test::write_file(game + "/sce_sys/playgo-hash-table.dat", hash_table);
    test::write_file(game + "/sce_sys/playgo-ficm.dat", ficm);
    std::string owned = tmp + "/owned.pkg";
    REQUIRE_OK(convert::run(game, owned, convert::Format::fpkg, pkg));
    {
        // The package's CNT entries (the game's own copies are in the image).
        auto entry = [&](std::uint32_t id) -> std::vector<std::uint8_t> {
            auto file = File::open(owned, File::Mode::read);
            if (!file.ok()) return {};
            auto package = fpkg::read_package(*file);
            if (!package.ok()) return {};
            for (const auto& e : package->entries)
                if (e.id == id)
                    if (auto data = fpkg::read_entry(*file, *package, e); data.ok()) return *data;
            return {};
        };
        auto map = parse_playgo_files(entry(0x2010), entry(0x2011));
        REQUIRE_OK(map);
        CHECK(map->count(c_bin) == 1 && map->at(c_bin) == 13);
        CHECK(map->count(eboot) == 1 && map->at(eboot) == 0);
        CHECK(map->count(gone) == 0);
        CHECK(map->count(inner_path_hash("DATA/A.BIN")) == 1); // not named: chunk 0
        CHECK(map->count(inner_path_hash("SCE_SYS/PARAM.JSON")) == 0); // not named, in sce_sys: left out
        auto data = entry(0x1001);
        CHECK(data.size() >= 0x100);
        if (data.size() < 0x100) return;
        CHECK_EQ(get_u32(&data[0x20]), 3u);
        const std::uint32_t c0 = get_u32(&data[0xC0]), c8 = get_u32(&data[0xC8]), d8 = get_u32(&data[0xD8]);
        CHECK_EQ(get_u32(&data[c0 + 4]), 2u);             // chunk 0: two extents
        CHECK_EQ(get_u32(&data[c0 + 13 * 0x20 + 4]), 1u); // chunk 13: one
        CHECK_EQ(get_u32(&data[c8 + get_u32(&data[c0 + 13 * 0x20 + 0x18])]), 1u);
        CHECK(get_u64(&data[d8 + 16 + 8]) == 0x10000);
        CHECK(get_u64(&data[d8 + 16]) + 0x10000 == get_u64(&data[d8 + 32])); // just before the tail
    }
}

namespace {

class MemorySink final : public ByteSink {
public:
    Status write(Bytes data) override {
        bytes.insert(bytes.end(), data.begin(), data.end());
        return {};
    }
    std::vector<std::uint8_t> bytes;
};

} // namespace

// A package served while it is built (three runs of the same build) is the
// package write_package writes, byte for byte.
TEST_CASE(fpkg_streamed_package_is_the_written_one) {
    std::string keys = keys_folder();
    if (keys.empty()) {
        std::printf("  (skipped: no ProsperoPkgTool key moduli in .refs)\n");
        return;
    }
    std::string tmp = test::make_temp_dir();
    std::string game = make_package_game(tmp);
    auto folder = tree::open_folder(game);
    REQUIRE_OK(folder);
    for (bool kraken : {false, true}) {
        PackageOptions o;
        o.keys_folder = keys;
        o.plaintext_outer = true;
        o.console_naps = true;
        o.single_playgo_chunk = true;
        o.threads = 2;
        o.compression = kraken ? Compression::kraken : Compression::stored;
        const std::string path = tmp + (kraken ? "/k.pkg" : "/s.pkg");
        REQUIRE_OK(write_package(**folder, (*folder)->root(), path, o));
        const std::vector<std::uint8_t> want = test::read_file(path);

        // Only the first run reads every file's first bytes; the others reuse it.
        int checks[3] = {0, 0, 0};
        auto counting = [&](int run) {
            return ProgressFn([&checks, run](const ProgressEvent& e) {
                if (e.stage == std::string_view("Checking the game's files")) ++checks[run];
                return true;
            });
        };
        auto plan = plan_streamed_package(**folder, (*folder)->root(), o, counting(0), counting(1));
        REQUIRE_OK(plan);
        CHECK_EQ(plan->length(), static_cast<std::uint64_t>(want.size()));
        MemorySink pfs;
        REQUIRE_OK(stream_package_pfs(**folder, (*folder)->root(), o, *plan, pfs, counting(2)));
        CHECK(checks[0] > 0);
        CHECK_EQ(checks[1], 0);
        CHECK_EQ(checks[2], 0);
        // ...and leaves every file's SHA3 for them.
        CHECK(plan->known_files && !plan->known_files->sha3.empty());
        std::vector<std::uint8_t> got = plan->header;
        got.insert(got.end(), pfs.bytes.begin(), pfs.bytes.end());
        got.insert(got.end(), plan->cnt.begin(), plan->cnt.end());
        got.insert(got.end(), plan->si.begin(), plan->si.end());
        CHECK(got == want);
    }
    // A random seed cannot be streamed: every run would differ.
    PackageOptions random;
    random.keys_folder = keys;
    CHECK(!plan_streamed_package(**folder, (*folder)->root(), random).ok());
}

// convert's package_writer gets the tree prepared as for a package (the
// emulator left out): streamed through it, the package is convert's file.
TEST_CASE(fpkg_convert_streams_through_package_writer) {
    std::string keys = keys_folder();
    if (keys.empty()) {
        std::printf("  (skipped: no ProsperoPkgTool key moduli in .refs)\n");
        return;
    }
    std::string tmp = test::make_temp_dir();
    std::string game = make_package_game(tmp);
    test::write_file(tmp + "/libSceAmpr.sprx", pattern(12345, 7));
    auto emulator_file = File::open(tmp + "/libSceAmpr.sprx", File::Mode::read);
    REQUIRE_OK(emulator_file);
    convert::Options with_emu;
    with_emu.ampr_emulator = std::make_shared<File>(std::move(*emulator_file));
    with_emu.ampr_emulator_always = true;
    const std::string folder = tmp + "/with-emu/";
    REQUIRE_OK(convert::run(game, folder, convert::Format::folder, with_emu));

    convert::Options pkg = package_options(keys, 2);
    const std::string file = tmp + "/file.pkg";
    auto written = convert::run(folder, file, convert::Format::fpkg, pkg);
    REQUIRE_OK(written);
    CHECK(!written->ampr_removed.empty());

    std::vector<std::uint8_t> got;
    convert::Options streamed = pkg;
    streamed.package_writer = [&](const tree::Source& source, const tree::Node& root, const PackageOptions& o,
                                  const ProgressFn& progress) -> Result<PackageResult> {
        ALEMBIC_ASSIGN(StreamedPackage plan, plan_streamed_package(source, root, o, progress));
        MemorySink pfs;
        ALEMBIC_TRY(stream_package_pfs(source, root, o, plan, pfs, progress));
        got = plan.header;
        got.insert(got.end(), pfs.bytes.begin(), pfs.bytes.end());
        got.insert(got.end(), plan.cnt.begin(), plan.cnt.end());
        got.insert(got.end(), plan.si.begin(), plan.si.end());
        return plan.result;
    };
    const std::string nowhere = tmp + "/never-written.pkg";
    auto r = convert::run(folder, nowhere, convert::Format::fpkg, streamed);
    REQUIRE_OK(r);
    CHECK(!is_regular_file(nowhere));
    CHECK(r->ampr_removed == written->ampr_removed);
    CHECK(got == test::read_file(file));
}

// A folder with more than 64 KiB of entries: every file is in the package
// (the console read only a folder's first block when entries ran across
// it), and no entry crosses a block.
TEST_CASE(fpkg_big_folder_entries_stay_in_their_blocks) {
    std::string keys = keys_folder();
    if (keys.empty()) {
        std::puts("  (skipped: no ProsperoPkgTool keys in .refs)");
        return;
    }
    std::string tmp = test::make_temp_dir();
    std::string game = make_package_game(tmp);
    test::make_dir(game + "/data/many");
    const int count = 3000; // about 190 KiB of entries: three blocks
    for (int i = 0; i < count; ++i) {
        char name[96];
        std::snprintf(name, sizeof name, "/data/many/a_rather_long_file_name_for_the_folder_test_%05d.bin", i);
        test::write_file(game + name, {static_cast<std::uint8_t>(i), 1, 2});
    }
    // A folder listed after them: reached only through a later block.
    test::make_dir(game + "/data/many/zz_last");
    test::write_file(game + "/data/many/zz_last/end.bin", {9});
    convert::Options o = package_options(keys, 2);
    REQUIRE_OK(convert::run(game, tmp + "/big.pkg", convert::Format::fpkg, o));

    auto in = convert::open(tmp + "/big.pkg");
    REQUIRE_OK(in);
    const tree::Node* many = tree::find(in->tree->root(), "data/many");
    CHECK(many);
    if (!many) return;
    std::size_t files = 0;
    for (const tree::Node& c : many->children) files += c.is_directory ? 0 : 1;
    CHECK_EQ(files, std::size_t(count));
    CHECK(tree::find(in->tree->root(), "data/many/zz_last/end.bin") != nullptr);
    // Its entries as the console reads them: block by block, none running
    // across a 64 KiB boundary, a zero record ending a block.
    {
        auto file = File::open(tmp + "/big.pkg", File::Mode::read);
        REQUIRE_OK(file);
        auto opened = fpkg::open_package(std::make_shared<File>(std::move(*file)));
        REQUIRE_OK(opened);
        auto entries = fpkg::list_inner_pfs(*opened->mount);
        REQUIRE_OK(entries);
        const fpkg::InnerEntry* dir = nullptr;
        for (const auto& e : *entries)
            if (e.is_directory && e.path.size() >= 10 && e.path.compare(e.path.size() - 10, 10, "/data/many") == 0) dir = &e;
        CHECK(dir);
        if (!dir) return;
        CHECK(dir->size > 2 * 0x10000);
        std::vector<std::uint8_t> raw(static_cast<std::size_t>(dir->size));
        REQUIRE_OK(opened->mount->read_at(dir->offset, raw));
        std::size_t records = 0, crossing = 0;
        for (std::size_t block = 0; block < raw.size(); block += 0x10000) {
            const std::size_t end = std::min(raw.size(), block + 0x10000);
            for (std::size_t at = block; at + 16 <= end;) {
                const std::uint32_t record = get_u32(&raw[at + 12]);
                if (record == 0) break;
                if (at + record > end) ++crossing;
                ++records;
                at += record;
            }
        }
        CHECK_EQ(crossing, std::size_t(0));
        CHECK_EQ(records, std::size_t(count + 3)); // ".", "..", the files and zz_last
    }
    // The folder's files, byte for byte (the build adds PlayGo files to sce_sys).
    auto same = convert::compare(game, tmp + "/big.pkg");
    REQUIRE_OK(same);
    CHECK(same->only_in_a.empty());
    CHECK(same->different.empty());
    for (const auto& p : same->only_in_b) CHECK(p.rfind("sce_sys/", 0) == 0);
}

// trophy2/ and uds/ stay inside the game's file system as well (a retail
// install's /app0/sce_sys has them); img_create's way leaves them out.
TEST_CASE(fpkg_keeps_trophy_and_uds_inside) {
    std::string keys = keys_folder();
    if (keys.empty()) {
        std::puts("  (skipped: no ProsperoPkgTool keys in .refs)");
        return;
    }
    std::string tmp = test::make_temp_dir();
    std::string game = make_package_game(tmp);
    test::make_dir(game + "/sce_sys/trophy2");
    test::make_dir(game + "/sce_sys/uds");
    test::write_file(game + "/sce_sys/trophy2/trophy00.ucp", pattern(5000, 11));
    test::write_file(game + "/sce_sys/uds/uds00.ucp", pattern(3000, 12));
    auto inner_paths = [&](const std::string& pkg) {
        std::vector<std::string> out;
        auto file = File::open(pkg, File::Mode::read);
        if (!file.ok()) return out;
        auto opened = fpkg::open_package(std::make_shared<File>(std::move(*file)));
        if (!opened.ok()) return out;
        auto entries = fpkg::list_inner_pfs(*opened->mount);
        if (!entries.ok()) return out;
        for (const auto& e : *entries) out.push_back(e.path);
        return out;
    };
    auto has = [](const std::vector<std::string>& paths, const std::string& tail) {
        return std::any_of(paths.begin(), paths.end(), [&](const std::string& p) {
            return p.size() >= tail.size() && p.compare(p.size() - tail.size(), tail.size(), tail) == 0;
        });
    };
    convert::Options o = package_options(keys, 2); // convert: the console's way
    REQUIRE_OK(convert::run(game, tmp + "/console.pkg", convert::Format::fpkg, o));
    auto inside = inner_paths(tmp + "/console.pkg");
    CHECK(has(inside, "/sce_sys/trophy2/trophy00.ucp"));
    CHECK(has(inside, "/sce_sys/uds/uds00.ucp"));
    CHECK(!has(inside, "/sce_sys/param.json")); // the display files stay outer only
    // The outer entries are still there: the package's tree has them.
    auto in = convert::open(tmp + "/console.pkg");
    REQUIRE_OK(in);
    CHECK(tree::find(in->tree->root(), "sce_sys/trophy2/trophy00.ucp") != nullptr);

    o.encrypt_outer_pfs = true; // img_create's layout
    o.keep_playgo_chunks = true;
    REQUIRE_OK(convert::run(game, tmp + "/img_create.pkg", convert::Format::fpkg, o));
    auto plain = inner_paths(tmp + "/img_create.pkg");
    CHECK(!plain.empty());
    CHECK(!has(plain, "/sce_sys/trophy2/trophy00.ucp"));
}

// An app of our own: no keystone (made from the passcode with LibProsperoPKG's
// keys) and only icon0.png (icon0.dds made from it).
TEST_CASE(fpkg_app_without_keystone_or_dds) {
    std::string keys = keys_folder();
    const std::string keystone_keys = test::source_dir() + "/.refs/LibProsperoPKG-sven/src/LibProsperoPkg/Util/Keys.cs";
    if (keys.empty() || !is_regular_file(keystone_keys)) {
        std::puts("  (skipped: no ProsperoPkgTool keys or LibProsperoPKG Keys.cs in .refs)");
        return;
    }
    // The keystone: "keystone", version 3, then two HMACs; the same every time.
    auto ks = fpkg::ps4::create_keystone_ps5(keystone_keys, std::string(32, '0'));
    REQUIRE_OK(ks);
    CHECK_EQ(ks->size(), std::size_t(96));
    CHECK(std::memcmp(ks->data(), "keystone\x03\x00\x01", 11) == 0);
    auto again = fpkg::ps4::create_keystone_ps5(keystone_keys, std::string(32, '0'));
    REQUIRE_OK(again);
    CHECK(*ks == *again);
    auto other = fpkg::ps4::create_keystone_ps5(keystone_keys, std::string(32, '1'));
    REQUIRE_OK(other);
    CHECK(*ks != *other);
    // Another file than the pinned one is refused.
    CHECK(!fpkg::ps4::create_keystone_ps5(keys + "/passcode.bin", std::string(32, '0')).ok());

    std::string tmp = test::make_temp_dir();
    std::string game = make_package_game(tmp);
    std::remove((game + "/sce_sys/keystone").c_str());
    // A 4x4 PNG (RGB, no filter): the smallest the DDS encoder takes.
    const std::vector<std::uint8_t> png = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x04,
        0x00, 0x00, 0x00, 0x04, 0x08, 0x02, 0x00, 0x00, 0x00, 0x26, 0x93, 0x09, 0x29, 0x00, 0x00, 0x00, 0x10, 0x49, 0x44, 0x41,
        0x54, 0x78, 0x9C, 0x63, 0x38, 0xA1, 0xA1, 0x01, 0x47, 0x0C, 0xC4, 0x71, 0x00, 0xD1, 0x43, 0x11, 0x81, 0x48, 0xD2, 0xC1,
        0xEB, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};
    test::write_file(game + "/sce_sys/icon0.png", png);
    convert::Options o = package_options(keys, 2);
    // Without the keystone keys: refused, saying how to get one.
    CHECK(!convert::run(game, tmp + "/app.pkg", convert::Format::fpkg, o).ok());
    o.fpkg.keystone_keys_file = keystone_keys;
    auto report = convert::run(game, tmp + "/app.pkg", convert::Format::fpkg, o);
    REQUIRE_OK(report);
    auto in = convert::open(tmp + "/app.pkg");
    REQUIRE_OK(in);
    CHECK(tree::find(in->tree->root(), "sce_sys/keystone") != nullptr);
    CHECK(tree::find(in->tree->root(), "sce_sys/icon0.dds") != nullptr);
}

// What an Unreal game writes at run time into its Saved/ folder (config/ whole,
// logs, crash reports...) stays out of a package (the console hangs in the
// game's unlink() of them, NOTES 2026-12-03); anything else there stays, with
// a warning; other folders named saved, and every other output, keep it all.
TEST_CASE(fpkg_leaves_out_unreal_saved_folders) {
    std::string keys = keys_folder();
    if (keys.empty()) {
        std::puts("  (skipped: no ProsperoPkgTool keys in .refs)");
        return;
    }
    std::string tmp = test::make_temp_dir();
    std::string game = make_package_game(tmp);
    for (const char* d : {"/proj", "/proj/content", "/proj/Saved", "/proj/Saved/config", "/proj/Saved/config/crashreportclient",
                          "/proj/Saved/Logs", "/proj/Saved/Paks", "/other", "/other/saved", "/proj/content/saved"})
        test::make_dir(game + d);
    test::write_file(game + "/proj/content/data.pak", pattern(4000, 21));
    test::write_file(game + "/proj/Saved/config/crashreportclient/crashreportclient.ini", pattern(107, 22));
    test::write_file(game + "/proj/Saved/config/manifest.ini", pattern(22, 23));
    test::write_file(game + "/proj/Saved/Logs/game.log", pattern(50, 26));
    test::write_file(game + "/proj/Saved/old.log", pattern(40, 27));
    test::write_file(game + "/proj/Saved/Paks/extra.pak", pattern(500, 28)); // unknown: kept
    test::write_file(game + "/proj/Saved/notes.txt", pattern(30, 29));       // unknown: kept
    test::write_file(game + "/other/saved/keep.bin", pattern(300, 24));       // no content/ beside it
    test::write_file(game + "/proj/content/saved/keep.bin", pattern(300, 25)); // deeper: the game's own

    convert::Options o = package_options(keys, 2);
    auto r = convert::run(game, tmp + "/game.pkg", convert::Format::fpkg, o);
    REQUIRE_OK(r);
    std::vector<std::string> removed = r->runtime_removed;
    std::sort(removed.begin(), removed.end());
    CHECK(removed == (std::vector<std::string>{"proj/Saved/Logs/game.log", "proj/Saved/config/crashreportclient/crashreportclient.ini",
                                               "proj/Saved/config/manifest.ini", "proj/Saved/old.log"}));
    bool warned = false;
    for (const auto& w : r->warnings)
        warned = warned || (w.find("proj/Saved/Paks/") != std::string::npos && w.find("proj/Saved/notes.txt") != std::string::npos);
    CHECK(warned);
    auto in = convert::open(tmp + "/game.pkg");
    REQUIRE_OK(in);
    CHECK(tree::find(in->tree->root(), "proj/Saved/config") == nullptr);
    CHECK(tree::find(in->tree->root(), "proj/Saved/Logs") == nullptr);
    CHECK(tree::find(in->tree->root(), "proj/Saved/Paks/extra.pak") != nullptr);
    CHECK(tree::find(in->tree->root(), "proj/Saved/notes.txt") != nullptr);
    CHECK(tree::find(in->tree->root(), "proj/content/data.pak") != nullptr);
    CHECK(tree::find(in->tree->root(), "other/saved/keep.bin") != nullptr);
    CHECK(tree::find(in->tree->root(), "proj/content/saved/keep.bin") != nullptr);

    // An image keeps them (it is writable).
    auto img = convert::run(game, tmp + "/game.ffpfsc", convert::Format::ffpfsc, convert::Options{});
    REQUIRE_OK(img);
    CHECK(img->runtime_removed.empty());
}

// A dump without PlayGo files whose Unreal paks are pakchunk0..N: the package
// declares chunks 0..N (Unreal mounts pakchunk<N> only when chunk N is there).
TEST_CASE(fpkg_playgo_unreal_pak_chunks) {
    {
        auto node = [](const char* name, bool dir) {
            tree::Node n;
            n.name = name;
            n.is_directory = dir;
            return n;
        };
        tree::Node root = node("", true), game = node("Game", true), content = node("Content", true), paks = node("Paks", true);
        for (const char* n : {"pakchunk0-PS5.pak", "pakchunk0-ps5.utoc", "PakChunk12-ps5.ucas", "pakchunk3optional-ps5.pak",
                              "pakchunk7.txt", "global.utoc", "pakchunk-ps5.pak"})
            paks.children.push_back(node(n, false));
        content.children.push_back(paks);
        game.children.push_back(content);
        root.children.push_back(game);
        CHECK(fpkg::build::unreal_pak_chunk_count(root) == 13);
        CHECK(fpkg::build::unreal_pak_chunk_count(tree::Node{}) == 0);
        auto p = fpkg::build::declared_chunks_project(13);
        CHECK(p.chunks.size() == 13);
        CHECK(p.scenarios.size() == 1 && p.scenarios[0].initial_chunk_count == 13 && p.scenarios[0].chunks.size() == 13);
        CHECK(fpkg::build::declared_chunks_project(1).chunks.size() == 1);
    }
    std::string keys = keys_folder();
    if (keys.empty()) {
        std::printf("  (skipped: no ProsperoPkgTool key moduli in .refs)\n");
        return;
    }
    std::string tmp = test::make_temp_dir();
    std::string game = make_package_game(tmp);
    test::make_dir(game + "/proj");
    test::make_dir(game + "/proj/content");
    test::make_dir(game + "/proj/content/paks");
    for (const char* n : {"pakchunk0-ps5.pak", "pakchunk1-ps5.pak", "pakchunk2-ps5.utoc"})
        test::write_file(game + "/proj/content/paks/" + n, std::vector<std::uint8_t>(100, 7));
    auto chunks_of = [](const std::string& package) -> int {
        auto in = convert::open(package);
        if (!in.ok()) return -1;
        const tree::Node* node = tree::find(in->tree->root(), "sce_sys/playgo-chunk.dat");
        if (!node) return -1;
        auto file = in->tree->open(*node);
        if (!file.ok()) return -1;
        std::vector<std::uint8_t> data(static_cast<std::size_t>(node->size));
        if (!(*file)->read_at(0, data).ok()) return -1;
        auto p = fpkg::build::parse_playgo_chunk(data);
        return p.ok() ? static_cast<int>(p->chunks.size()) : -1;
    };
    convert::Options pkg = package_options(keys, 2);
    REQUIRE_OK(convert::run(game, tmp + "/console.pkg", convert::Format::fpkg, pkg));
    CHECK(chunks_of(tmp + "/console.pkg") == 3);
    convert::Options one = pkg;
    one.one_playgo_chunk = true;
    REQUIRE_OK(convert::run(game, tmp + "/one.pkg", convert::Format::fpkg, one));
    CHECK(chunks_of(tmp + "/one.pkg") == 1);
    convert::Options keep = pkg;
    keep.keep_playgo_chunks = true; // img_create's bytes: unchanged
    REQUIRE_OK(convert::run(game, tmp + "/keep.pkg", convert::Format::fpkg, keep));
    CHECK(chunks_of(tmp + "/keep.pkg") == 1);
}

// A PS5 update package (an LIH region before an FIH package): detected as a
// package, its param.json and icon0.png read from its own entries, and
// refused by open() (its files need the game it updates).
TEST_CASE(fpkg_update_package_is_recognised) {
    std::string keys = keys_folder();
    if (keys.empty()) {
        std::printf("  (skipped: no ProsperoPkgTool key moduli in .refs)\n");
        return;
    }
    std::string tmp = test::make_temp_dir();
    std::string game = make_package_game(tmp);
    // A 4x4 PNG.
    const std::vector<std::uint8_t> png = {0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x08, 0x02, 0x00, 0x00, 0x00, 0x26, 0x93, 0x09, 0x29, 0x00, 0x00, 0x00, 0x10, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x38, 0x91, 0x62, 0x04, 0x47, 0x0c, 0xc4, 0x71, 0x00, 0x42, 0x72, 0x15, 0xe1, 0x21, 0x1b, 0x13, 0x6b, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};
    test::write_file(game + "/sce_sys/icon0.png", png);
    REQUIRE_OK(convert::run(game, tmp + "/whole.pkg", convert::Format::fpkg, package_options(keys, 2)));
    std::vector<std::uint8_t> whole = test::read_file(tmp + "/whole.pkg");
    auto file = File::open(tmp + "/whole.pkg", File::Mode::read);
    REQUIRE_OK(file);
    auto package = fpkg::read_package(*file);
    REQUIRE_OK(package);
    const fpkg::Segment* sc = nullptr;
    for (const auto& s : package->segments)
        if (s.name == "SC") sc = &s;
    CHECK(sc != nullptr);
    if (!sc) return;

    // The LIH: format version 1, the FIH right after its 64 KiB, then SC and SI.
    const std::uint64_t lih = 0x10000;
    std::vector<std::uint8_t> update(lih, 0);
    auto put32 = [&](std::size_t at, std::uint32_t v) { for (int i = 0; i < 4; ++i) update[at + i] = static_cast<std::uint8_t>(v >> (8 * i)); };
    auto put64 = [&](std::size_t at, std::uint64_t v) { for (int i = 0; i < 8; ++i) update[at + i] = static_cast<std::uint8_t>(v >> (8 * i)); };
    std::memcpy(update.data(), "\x7F" "LIH", 4);
    update[6] = 1;
    put32(0x10, static_cast<std::uint32_t>(lih));
    put32(0x14, static_cast<std::uint32_t>(lih));
    put64(0x18, lih + whole.size());
    put64(0x20, lih);
    put64(0x28, lih);
    put64(0x30, lih + sc->offset);
    put64(0x38, sc->size);
    put64(0x40, lih + sc->offset + sc->size);
    put64(0x48, whole.size() - sc->offset - sc->size);
    update.insert(update.end(), whole.begin(), whole.end());
    const std::string path = tmp + "/update.pkg";
    test::write_file(path, update);

    CHECK(convert::is_update_package(path));
    CHECK(!convert::is_update_package(tmp + "/whole.pkg"));
    CHECK(!convert::is_update_package(game));
    auto format = convert::detect(path);
    REQUIRE_OK(format);
    CHECK(*format == convert::Format::fpkg);
    auto param = convert::update_package_entry(path, "param.json", 1 << 20);
    REQUIRE_OK(param);
    CHECK(std::string(param->begin(), param->end()).find("\"titleId\":\"TEST00000\"") != std::string::npos);
    auto icon = convert::update_package_entry(path, "icon0.png", 1 << 20);
    REQUIRE_OK(icon);
    CHECK(*icon == png);
    CHECK(!convert::update_package_entry(path, "param.json", 16).ok());
    CHECK(!convert::update_package_entry(tmp + "/whole.pkg", "param.json", 1 << 20).ok());
    auto opened = convert::open(path);
    CHECK(!opened.ok());
    if (!opened.ok()) CHECK(opened.error().message.find("update package") != std::string::npos);
}
