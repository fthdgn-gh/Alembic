// SPDX-License-Identifier: GPL-3.0-or-later
// PS4 packages: key derivation (vectors from Python's hashlib/hmac), param.sfo,
// a small synthetic package read end to end (CNT, signed and encrypted outer
// PFS, PFSC version 2, inner PFS), and the writer's packages read back.
// Byte parity with LibOrbisPkg is checked by tools/ps4-oracle/compare.sh;
// real packages by tools/pkg-oracle/check_samples.sh.
#include "alembic/bytes.hpp"
#include "alembic/convert.hpp"
#include "alembic/crypto.hpp"
#include "alembic/fpkg.hpp"
#include "alembic/fpkg_ps4.hpp"
#include "alembic/pfs.hpp"
#include "alembic/pfsc.hpp"
#include "alembic/sfo.hpp"
#include "alembic/unicode.hpp"
#include "test.hpp"

#include <algorithm>
#include <cstring>
#include <string>

using namespace alembic;

namespace {

const std::string kContentId = "UP0000-CUSA00000_00-0000000000000000";
const std::string kPasscode(32, '0');
constexpr std::uint64_t kBlock = 0x10000;

std::string to_hex(const std::uint8_t* p, std::size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string s;
    for (std::size_t i = 0; i < n; ++i) {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s;
}

void put_be32(std::uint8_t* p, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (24 - 8 * i));
}
void put_be64(std::uint8_t* p, std::uint64_t v) {
    put_be32(p, static_cast<std::uint32_t>(v >> 32));
    put_be32(p + 4, static_cast<std::uint32_t>(v));
}

std::vector<std::uint8_t> pattern(std::size_t size, std::uint8_t seed) {
    std::vector<std::uint8_t> data(size);
    for (std::size_t i = 0; i < size; ++i) data[i] = static_cast<std::uint8_t>(seed + i * 7 + (i >> 10));
    return data;
}

// A param.sfo with UTF-8 text entries and one number.
std::vector<std::uint8_t> make_sfo(const std::vector<std::pair<std::string, std::string>>& text) {
    std::vector<std::uint8_t> keys, values;
    std::vector<std::uint8_t> rows;
    auto add = [&](const std::string& key, std::uint16_t format, const std::vector<std::uint8_t>& value) {
        std::uint8_t row[16] = {};
        put_u16(row, static_cast<std::uint16_t>(keys.size()));
        put_u16(row + 2, format);
        put_u32(row + 4, static_cast<std::uint32_t>(value.size()));
        put_u32(row + 8, static_cast<std::uint32_t>(value.size()));
        put_u32(row + 12, static_cast<std::uint32_t>(values.size()));
        rows.insert(rows.end(), row, row + 16);
        keys.insert(keys.end(), key.begin(), key.end());
        keys.push_back(0);
        values.insert(values.end(), value.begin(), value.end());
    };
    for (const auto& [k, v] : text) {
        std::vector<std::uint8_t> value(v.begin(), v.end());
        value.push_back(0);
        add(k, 0x0204, value);
    }
    add("APP_TYPE", 0x0404, {1, 0, 0, 0});
    while (keys.size() % 4) keys.push_back(0);
    std::vector<std::uint8_t> out(0x14);
    std::memcpy(out.data(), "\0PSF", 4);
    put_u32(&out[4], 0x101);
    put_u32(&out[8], static_cast<std::uint32_t>(0x14 + rows.size()));
    put_u32(&out[12], static_cast<std::uint32_t>(0x14 + rows.size() + keys.size()));
    put_u32(&out[16], static_cast<std::uint32_t>(rows.size() / 16));
    out.insert(out.end(), rows.begin(), rows.end());
    out.insert(out.end(), keys.begin(), keys.end());
    out.insert(out.end(), values.begin(), values.end());
    return out;
}

// One 0x2C8-byte signed inode with direct block pointers.
void put_inode(std::uint8_t* e, std::uint16_t mode, std::uint64_t size, const std::vector<std::uint32_t>& blocks) {
    put_u16(e, mode);
    put_u64(e + 8, size);
    put_u64(e + 16, size);
    put_u32(e + 0x60, static_cast<std::uint32_t>(blocks.size()));
    for (std::size_t k = 0; k < blocks.size(); ++k) put_u32(e + 0x64 + k * 36 + 32, blocks[k]);
}

std::size_t put_dirent(std::uint8_t* p, std::uint32_t ino, std::uint32_t type, const std::string& name) {
    std::size_t size = (16 + name.size() + 1 + 7) & ~std::size_t(7);
    put_u32(p, ino);
    put_u32(p + 4, type);
    put_u32(p + 8, static_cast<std::uint32_t>(name.size()));
    put_u32(p + 12, static_cast<std::uint32_t>(size));
    std::memcpy(p + 16, name.data(), name.size());
    return size;
}

// Builds a PS4 package holding `game` (a folder) at `path`. Returns its eboot.bin.
// `new_crypt`: the PFS keys come from HMAC(EKPFS, seed), flagged in CNT 0x408.
std::vector<std::uint8_t> make_package(const std::string& tmp, const std::string& path, bool new_crypt = false) {
    std::string game = tmp + "/game";
    test::make_dir(game);
    test::make_dir(game + "/sce_sys");
    std::vector<std::uint8_t> eboot = pattern(150000, 3);
    test::write_file(game + "/eboot.bin", eboot);
    test::write_file(game + "/sce_sys/keystone", pattern(96, 9));

    // Inner PFS, then PFSC with the PS4 version field.
    auto folder = tree::open_folder(game);
    if (!folder.ok()) return {};
    pfs::BuildOptions pfs_options;
    pfs_options.timestamp = 1600000000;
    if (!pfs::write_image(**folder, (*folder)->root(), tmp + "/inner.pfs", pfs_options, true).ok()) return {};
    {
        auto in = File::open(tmp + "/inner.pfs", File::Mode::read);
        auto out = File::open(tmp + "/inner.pfsc", File::Mode::create_new);
        if (!in.ok() || !out.ok() || !pfsc::encode_file(*in, *out, 0).ok()) return {};
    }
    std::vector<std::uint8_t> image = test::read_file(tmp + "/inner.pfsc");
    put_u32(&image[8], pfsc::kVersionFieldPs4);
    std::size_t image_blocks = (image.size() + kBlock - 1) / kBlock;
    if (image_blocks > 12) return {}; // direct pointers only

    // Outer PFS: superblock, inode table, super root, uroot, pfs_image.dat.
    std::uint32_t block_count = static_cast<std::uint32_t>(4 + image_blocks);
    std::vector<std::uint8_t> pfs(block_count * kBlock);
    std::uint8_t* sb = pfs.data();
    put_u64(sb, 1);
    put_u64(sb + 8, 20130315);
    put_u16(sb + 0x1C, 0x0D); // signed | encrypted | case-insensitive
    put_u32(sb + 0x20, kBlock);
    put_u64(sb + 0x28, 1);
    put_u64(sb + 0x30, 4);
    put_u64(sb + 0x38, block_count);
    put_u64(sb + 0x40, 1);
    for (int i = 0; i < 16; ++i) sb[0x370 + i] = static_cast<std::uint8_t>(0xA0 + i);
    std::uint8_t* inodes = pfs.data() + kBlock;
    std::vector<std::uint32_t> data_blocks;
    for (std::uint32_t i = 0; i < image_blocks; ++i) data_blocks.push_back(4 + i);
    std::uint8_t* uroot = pfs.data() + 3 * kBlock;
    std::size_t at = put_dirent(uroot, 2, 4, ".");
    at += put_dirent(uroot + at, 0, 5, "..");
    at += put_dirent(uroot + at, 3, 2, "pfs_image.dat");
    put_inode(inodes, 0x416D, kBlock, {2});
    put_inode(inodes + 0x2C8, 0x816D, 0, {});
    put_inode(inodes + 2 * 0x2C8, 0x416D, at, {3});
    put_inode(inodes + 3 * 0x2C8, 0x816D, image.size(), data_blocks);
    std::memcpy(pfs.data() + 4 * kBlock, image.data(), image.size());

    crypto::Digest ekpfs = fpkg::compute_keys_ps4(kContentId, kPasscode, 1);
    if (new_crypt) ekpfs = crypto::hmac_sha256(Bytes(ekpfs.data(), 32), Bytes(sb + 0x370, 16));
    std::uint8_t message[20] = {1, 0, 0, 0};
    std::memcpy(message + 4, sb + 0x370, 16);
    crypto::Digest keys = crypto::hmac_sha256(Bytes(ekpfs.data(), 32), Bytes(message, 20));
    message[0] = 2;
    crypto::Digest sign = crypto::hmac_sha256(Bytes(ekpfs.data(), 32), Bytes(message, 20));
    crypto::Digest icv = crypto::hmac_sha256(Bytes(sign.data(), 32), Bytes(sb, 0x5A0));
    std::memcpy(sb + 0x380, icv.data(), 32);
    crypto::Aes128 tweak(keys.data()), data(keys.data() + 16);
    for (std::uint64_t sector = kBlock / 0x1000; sector < pfs.size() / 0x1000; ++sector)
        crypto::xts_encrypt(data, tweak, sector, MutableBytes(pfs.data() + sector * 0x1000, 0x1000));

    // CNT: header, entry table at 0x800, entry data from 0x1000, PFS at 0x10000.
    std::vector<std::uint8_t> sfo = make_sfo({{"TITLE", "Synthetic"}, {"TITLE_ID", "CUSA00000"},
                                              {"CONTENT_ID", kContentId}, {"APP_VER", "01.00"}});
    const std::string names("\0param.sfo\0", 11);
    std::vector<std::uint8_t> pkg(kBlock);
    std::memcpy(pkg.data(), "\x7F" "CNT", 4);
    put_be32(&pkg[0x10], 2);
    put_be32(&pkg[0x18], 0x800);
    std::memcpy(&pkg[0x40], kContentId.data(), kContentId.size());
    put_be32(&pkg[0x400], 1);
    put_be64(&pkg[0x408], new_crypt ? 0xA0000000000003CCull : 0x80000000000003CCull);
    put_be64(&pkg[0x410], kBlock);
    put_be64(&pkg[0x418], pfs.size());
    put_be32(&pkg[0x438], kBlock);
    crypto::Digest head = crypto::sha256(Bytes(pfs.data(), kBlock));
    std::memcpy(&pkg[0x460], head.data(), 32);
    auto entry = [&](int row, std::uint32_t id, std::uint32_t name, std::uint32_t offset, std::size_t size) {
        std::uint8_t* r = &pkg[0x800 + row * 0x20];
        put_be32(r, id);
        put_be32(r + 4, name);
        put_be32(r + 16, offset);
        put_be32(r + 20, static_cast<std::uint32_t>(size));
    };
    entry(0, 0x200, 0, 0x1000, names.size());
    entry(1, 0x1000, 1, 0x1100, sfo.size());
    std::memcpy(&pkg[0x1000], names.data(), names.size());
    std::memcpy(&pkg[0x1100], sfo.data(), sfo.size());
    pkg.insert(pkg.end(), pfs.begin(), pfs.end());
    test::write_file(path, pkg);
    return eboot;
}

std::vector<std::uint8_t> read_all(const tree::Source& source, const tree::Node& file) {
    auto in = source.open(file);
    if (!in.ok()) return {};
    std::vector<std::uint8_t> data(static_cast<std::size_t>(file.size));
    if (!data.empty() && !(*in)->read_at(0, data).ok()) return {};
    return data;
}

} // namespace

TEST_CASE(ps4_key_derivation) {
    // SHA-256(SHA-256(BE32(i)) || SHA-256(content id padded to 48) || passcode), from hashlib.
    crypto::Digest ekpfs = fpkg::compute_keys_ps4(kContentId, kPasscode, 1);
    CHECK(to_hex(ekpfs.data(), 32) == "ffa6791ad3fd28c095d099116856cafcaac99119156a81e58f8d0c0d644af14a");
    crypto::Digest key0 = fpkg::compute_keys_ps4(kContentId, kPasscode, 0);
    CHECK(to_hex(key0.data(), 32) == "296df5c438c42227da647834a9c7cdebfea077b2d8df5e2ef864bd4e4a38b6ad");
    // The PFS keys for seed 00..0f, from hmac.
    std::uint8_t message[20] = {1, 0, 0, 0};
    for (int i = 0; i < 16; ++i) message[4 + i] = static_cast<std::uint8_t>(i);
    crypto::Digest keys = crypto::hmac_sha256(Bytes(ekpfs.data(), 32), Bytes(message, 20));
    CHECK(to_hex(keys.data(), 32) == "daaec9b37fb66eabbb4e87028f36fa669c1fb13a6344a0aed8ae0b3688c0e97c");
}

TEST_CASE(sfo_parses_text_and_numbers) {
    auto data = make_sfo({{"TITLE", "A game"}, {"TITLE_ID", "CUSA12345"}});
    auto param = sfo::parse(data);
    REQUIRE_OK(param);
    CHECK(param->get("TITLE") == std::optional<std::string>("A game"));
    CHECK(param->get("TITLE_ID") == std::optional<std::string>("CUSA12345"));
    CHECK_EQ(param->numbers.at("APP_TYPE"), 1u);
    CHECK(!param->get("MISSING"));
    data.resize(0x20);
    CHECK(!sfo::parse(data).ok());
    CHECK(!sfo::parse(std::vector<std::uint8_t>{'{', '}'}).ok());
}

TEST_CASE(ps4_package_reads_end_to_end) {
    std::string tmp = test::make_temp_dir();
    std::string pkg_path = tmp + "/game.pkg";
    std::vector<std::uint8_t> eboot = make_package(tmp, pkg_path);
    CHECK(!eboot.empty());
    if (eboot.empty()) return;

    auto opened = File::open(pkg_path, File::Mode::read);
    REQUIRE_OK(opened);
    std::shared_ptr<const RandomAccess> file = std::make_shared<File>(std::move(*opened));
    auto package = fpkg::read_package(*file);
    REQUIRE_OK(package);
    CHECK(package->kind == fpkg::Kind::ps4_package);
    CHECK_EQ(package->pfs_offset, kBlock);
    auto digests = fpkg::check_digests(*file, *package);
    REQUIRE_OK(digests);
    CHECK(digests->fih_digest_ok);
    auto outer = fpkg::OuterPfs::open(file, *package);
    REQUIRE_OK(outer);
    CHECK((*outer)->superblock_icv_ok());
    CHECK_EQ((*outer)->files().size(), std::size_t(1));
    // A wrong passcode fails the signature and the root folder.
    auto wrong = fpkg::OuterPfs::open(file, *package, std::string(32, '1'));
    CHECK(!wrong.ok() || !(*wrong)->superblock_icv_ok());

    auto input = convert::open(pkg_path);
    REQUIRE_OK(input);
    const tree::Node& root = input->tree->root();
    const tree::Node* e = tree::find(root, "eboot.bin");
    const tree::Node* sfo = tree::find(root, "sce_sys/param.sfo");
    CHECK(e && sfo && tree::find(root, "sce_sys/keystone"));
    if (e) CHECK(read_all(*input->tree, *e) == eboot);
    CHECK(ffpfsc::is_ps4_game(*input->tree, root));
    CHECK(ffpfsc::read_title_id(*input->tree, root) == std::optional<std::string>("CUSA00000"));

    // Any image out; no PS5 package.
    convert::Options options;
    options.ffpfsc.build_timestamp = 1700000000;
    auto report = convert::run(pkg_path, tmp + "/out.exfat", convert::Format::exfat, options);
    REQUIRE_OK(report);
    CHECK(report->title_id == "CUSA00000");
    CHECK(!report->ampr_emulator_added);
    auto back = convert::compare(pkg_path, tmp + "/out.exfat");
    REQUIRE_OK(back);
    CHECK(back->same());
    CHECK(!convert::run(pkg_path, tmp + "/out.pkg", convert::Format::fpkg, options).ok());
}

namespace {

// Made-up keys of the right shapes (odd moduli); our reader checks no RSA.
fpkg::ps4::Keys test_keys() {
    fpkg::ps4::Keys k;
    auto modulus = [](std::uint8_t seed) {
        std::vector<std::uint8_t> m = pattern(256, seed);
        m[0] = 0xC5;
        m[255] |= 1;
        return m;
    };
    for (std::size_t i = 0; i < 7; ++i) k.package_public[i] = modulus(static_cast<std::uint8_t>(10 + i));
    k.fake_modulus = modulus(20);
    k.rif_modulus = modulus(21);
    k.rif_private_exponent = pattern(256, 22);
    for (int i = 0; i < 16; ++i) k.rif_debug_key[i] = static_cast<std::uint8_t>(i);
    for (int i = 0; i < 32; ++i) k.keystone_hmac_key[i] = static_cast<std::uint8_t>(i * 3);
    for (int i = 0; i < 32; ++i) k.keystone_mac_data[i] = static_cast<std::uint8_t>(i * 5);
    return k;
}

// A trophy file: the TRP signature, then anything.
std::vector<std::uint8_t> trp(std::size_t size, std::uint8_t seed) {
    std::vector<std::uint8_t> t = pattern(size, seed);
    t[0] = 0xDC;
    t[1] = 0xA2;
    t[2] = 0x4D;
    t[3] = 0x00;
    return t;
}

std::string make_ps4_game(const std::string& tmp) {
    std::string game = tmp + "/ps4game";
    for (const char* d : {"", "/sce_sys", "/sce_sys/trophy", "/data", "/data/sub"}) test::make_dir(game + d);
    test::write_file(game + "/eboot.bin", pattern(200000, 1));
    test::write_file(game + "/data/big.bin", pattern(13 * 65536 + 7, 2));
    test::write_file(game + "/data/sub/empty.bin", {});
    test::write_file(game + "/data/sub/Small_File.txt", pattern(10, 3));
    test::write_file(game + "/sce_sys/icon0.png", pattern(5000, 4));
    test::write_file(game + "/sce_sys/nptitle.dat", pattern(160, 5));
    test::write_file(game + "/sce_sys/trophy/trophy00.trp", trp(3000, 6));
    test::write_file(game + "/sce_sys/param.sfo", make_sfo({{"CATEGORY", "gd"},
                                                             {"CONTENT_ID", kContentId},
                                                             {"FORMAT", "obs"},
                                                             {"PUBTOOLINFO", "c_date=20200102,c_time=030405"},
                                                             {"TITLE", "Synthetic"},
                                                             {"TITLE_ID", "CUSA00000"}}));
    return game;
}

} // namespace

// A trophy file without the TRP signature (an update's encrypted one) is
// refused: the console would not start the game (issue #13).
TEST_CASE(ps4_package_refuses_an_encrypted_trophy_file) {
    std::string tmp = test::make_temp_dir();
    std::string game = make_ps4_game(tmp);
    test::write_file(game + "/sce_sys/trophy/trophy01.trp", pattern(3000, 7));
    fpkg::ps4::Keys keys = test_keys();
    fpkg::ps4::PackageOptions o;
    o.keys = &keys;
    auto folder = tree::open_folder(game);
    REQUIRE_OK(folder);
    auto r = fpkg::ps4::write_package(**folder, (*folder)->root(), tmp + "/a.pkg", o);
    CHECK(!r.ok());
    if (!r.ok()) CHECK(r.error().message.find("trophy/trophy01.trp") != std::string::npos);
    o.trophy_entries = false; // LibOrbisPkg's package: still refused
    CHECK(!fpkg::ps4::write_package(**folder, (*folder)->root(), tmp + "/b.pkg", o).ok());
}

TEST_CASE(ps4_package_writes_and_reads_back) {
    std::string tmp = test::make_temp_dir();
    std::string game = make_ps4_game(tmp);
    fpkg::ps4::Keys keys = test_keys();
    fpkg::ps4::PackageOptions o;
    o.keys = &keys;
    auto folder = tree::open_folder(game);
    REQUIRE_OK(folder);
    auto r = fpkg::ps4::write_package(**folder, (*folder)->root(), tmp + "/a.pkg", o);
    REQUIRE_OK(r);
    CHECK(r->generated_license);
    CHECK(r->generated_keystone);
    CHECK(r->content_id == kContentId);
    // The same bytes again.
    REQUIRE_OK(fpkg::ps4::write_package(**folder, (*folder)->root(), tmp + "/b.pkg", o));
    CHECK(test::read_file(tmp + "/a.pkg") == test::read_file(tmp + "/b.pkg"));

    // Our reader: digests, the superblock signature, every file.
    auto opened = File::open(tmp + "/a.pkg", File::Mode::read);
    REQUIRE_OK(opened);
    std::shared_ptr<const RandomAccess> file = std::make_shared<File>(std::move(*opened));
    auto package = fpkg::read_package(*file);
    REQUIRE_OK(package);
    CHECK(package->kind == fpkg::Kind::ps4_package);
    // A trophy file is an entry as well as a file of the image (issue #9).
    CHECK(std::count_if(package->entries.begin(), package->entries.end(),
                        [](const fpkg::CntEntry& e) { return e.id == 0x1400 && e.name == "trophy/trophy00.trp"; }) == 1);
    auto digests = fpkg::check_digests(*file, *package);
    REQUIRE_OK(digests);
    CHECK(digests->fih_digest_ok);
    CHECK(digests->entry_digests_ok);
    auto outer = fpkg::OuterPfs::open(file, *package);
    REQUIRE_OK(outer);
    CHECK((*outer)->superblock_icv_ok());
    auto input = convert::open(tmp + "/a.pkg");
    REQUIRE_OK(input);
    const tree::Node& root = input->tree->root();
    for (const char* path : {"eboot.bin", "data/big.bin", "data/sub/empty.bin", "data/sub/Small_File.txt", "sce_sys/icon0.png",
                             "sce_sys/nptitle.dat", "sce_sys/trophy/trophy00.trp"}) {
        const tree::Node* a = tree::find(root, path);
        const tree::Node* b = tree::find((*folder)->root(), path);
        CHECK(a != nullptr);
        if (!a || !b) continue;
        CHECK(read_all(*input->tree, *a) == read_all(**folder, *b));
    }
    const tree::Node* keystone = tree::find(root, "sce_sys/keystone");
    CHECK(keystone && read_all(*input->tree, *keystone) == fpkg::ps4::create_keystone(keys, o.passcode));
    // The licence decrypts to a debug RIF for this content ID.
    const tree::Node* license = tree::find(root, "sce_sys/license.dat");
    CHECK(license != nullptr);
    if (license) {
        std::vector<std::uint8_t> rif = read_all(*input->tree, *license);
        CHECK(rif.size() == 0x400 && std::memcmp(rif.data(), "RIF\0", 4) == 0 &&
              std::memcmp(rif.data() + 0x20, kContentId.data(), 36) == 0);
    }
    // param.sfo gains PUBTOOLINFO's sizes and PUBTOOLVER; its date stays.
    const tree::Node* sfo_node = tree::find(root, "sce_sys/param.sfo");
    CHECK(sfo_node != nullptr);
    if (sfo_node) {
        auto sfo = sfo::Document::read(read_all(*input->tree, *sfo_node));
        REQUIRE_OK(sfo);
        CHECK(sfo->display("PUBTOOLINFO").rfind("c_date=20200102,c_time=030405,img0_l0_size=", 0) == 0);
        CHECK(sfo->display("PUBTOOLVER") == "0x02890000");
    }
    // Every time stamp is the creation date (2020-01-02 03:04:05 UTC).
    const tree::Node* eboot = tree::find(root, "eboot.bin");
    CHECK(eboot && eboot->mtime == 1577934245);

    // A rebuild from the package gives the same package.
    auto again = fpkg::ps4::write_package(*input->tree, root, tmp + "/c.pkg", o);
    REQUIRE_OK(again);
    CHECK(!again->generated_license && !again->generated_keystone);
    CHECK(test::read_file(tmp + "/a.pkg") == test::read_file(tmp + "/c.pkg"));
}

TEST_CASE(ps4_package_rules) {
    // sce_sys names that become entries; others stay files.
    CHECK(fpkg::ps4::entry_id_for_name("icon0.png") == std::optional<std::uint32_t>(0x1200));
    CHECK(fpkg::ps4::entry_id_for_name("pic1_07.dds") == std::optional<std::uint32_t>(0x12C8));
    CHECK(!fpkg::ps4::entry_id_for_name("pic1_31.dds"));
    CHECK(!fpkg::ps4::entry_id_for_name("keystone"));
    CHECK(fpkg::ps4::entry_id_for_path("trophy/trophy07.trp") == std::optional<std::uint32_t>(0x1407));
    CHECK(fpkg::ps4::entry_id_for_path("changeinfo/changeinfo_30.xml") == std::optional<std::uint32_t>(0x127F));
    CHECK(fpkg::ps4::entry_id_for_path("keymap_rp/010.png") == std::optional<std::uint32_t>(0x1609));
    CHECK(fpkg::ps4::entry_id_for_path("keymap_rp/02/003.png") == std::optional<std::uint32_t>(0x1632));
    CHECK(fpkg::ps4::entry_id_for_path("app/playgo-chunk.sha") == std::optional<std::uint32_t>(0x1009));
    CHECK(!fpkg::ps4::entry_id_for_path("about/right.sprx"));
    // .NET's string order (checked against .NET 10).
    CHECK(unicode::dotnet_compare("ATTRIBUTE_INTERNAL", "ATTRIBUTE2") < 0);
    CHECK(unicode::dotnet_compare("pic1_00.png", "pic1.png") < 0);
    CHECK(unicode::dotnet_compare("/a", "/A") < 0);
    CHECK(unicode::dotnet_compare("/aB", "/Ab") < 0);
    CHECK(unicode::dotnet_compare("a-b", "ab") < 0);
    CHECK(unicode::dotnet_compare("co_op", "co-op") < 0);
    // param.sfo written back keeps a LibOrbisPkg-style layout.
    auto doc = sfo::Document::read(make_sfo({{"TITLE", "x"}, {"ATTRIBUTE2", "y"}}));
    REQUIRE_OK(doc);
    doc->set_number("ATTRIBUTE_INTERNAL", 7);
    std::vector<std::uint8_t> out = doc->serialize();
    auto back = sfo::Document::read(out);
    REQUIRE_OK(back);
    CHECK(back->values().front().key == "APP_TYPE");
    CHECK(back->values()[1].key == "ATTRIBUTE_INTERNAL");
    CHECK(back->display("ATTRIBUTE_INTERNAL") == "0x00000007");
    // Not a game application: refused.
    std::string tmp = test::make_temp_dir();
    std::string game = make_ps4_game(tmp);
    test::write_file(game + "/sce_sys/param.sfo", make_sfo({{"CATEGORY", "gp"}, {"CONTENT_ID", kContentId}}));
    fpkg::ps4::Keys keys = test_keys();
    fpkg::ps4::PackageOptions o;
    o.keys = &keys;
    auto folder = tree::open_folder(game);
    REQUIRE_OK(folder);
    CHECK(!fpkg::ps4::write_package(**folder, (*folder)->root(), tmp + "/x.pkg", o).ok());
}

TEST_CASE(ps4_param_json_for_images) {
    // As SadykovIV/PS4pkg_to_ffpfsc writes it (json.dumps, sort_keys, indent 2).
    auto doc = sfo::Document::read(make_sfo({{"TITLE", "Synthetic"}, {"TITLE_00", "Japanese"},
                                             {"TITLE_01", " English Name "}, {"TITLE_ID", "CUSA00000"}}));
    REQUIRE_OK(doc);
    doc->set_number("USER_DEFINED_PARAM_1", 3);
    doc->set_number("USER_DEFINED_PARAM_2", 0);
    CHECK(sfo::ps4_param_json(*doc, "CUSA00000") ==
          "{\n"
          "  \"localizedParameters\": {\n"
          "    \"defaultLanguage\": \"en-US\",\n"
          "    \"en-US\": {\n"
          "      \"titleName\": \"English Name\"\n"
          "    },\n"
          "    \"ja-JP\": {\n"
          "      \"titleName\": \"Japanese\"\n"
          "    }\n"
          "  },\n"
          "  \"titleId\": \"CUSA00000\",\n"
          "  \"titleName\": \"Synthetic\",\n"
          "  \"userDefinedParam1\": 3\n"
          "}\n");

    // A PS4 package converted to an image gets one; the image is still a PS4 game.
    std::string tmp = test::make_temp_dir();
    std::string pkg_path = tmp + "/game.pkg";
    CHECK(!make_package(tmp, pkg_path).empty());
    convert::Options options;
    options.ffpfsc.build_timestamp = 1700000000;
    REQUIRE_OK(convert::run(pkg_path, tmp + "/out.exfat", convert::Format::exfat, options));
    auto image = convert::open(tmp + "/out.exfat");
    REQUIRE_OK(image);
    const tree::Node* json = tree::find(image->tree->root(), "sce_sys/param.json");
    CHECK(json != nullptr);
    if (json) {
        auto bytes = read_all(*image->tree, *json);
        std::string text(bytes.begin(), bytes.end());
        CHECK(text.find("\"titleId\": \"CUSA00000\"") != std::string::npos);
        CHECK(text.find("contentId") == std::string::npos);
    }
    CHECK(ffpfsc::is_ps4_game(*image->tree, image->tree->root()));
    // A package has none: converting it again adds nothing more.
    auto again = ffpfsc::with_ps4_param_json(*image->tree);
    REQUIRE_OK(again);
    CHECK(!*again);
}

namespace {

// The smallest ELF with process parameters: version 1 holds a PS4 SDK only;
// later versions a 64-bit field, the PS5 SDK in its high half (0 on PS4).
std::vector<std::uint8_t> elf_with_procparam(std::uint32_t version, std::uint32_t ps5_sdk = 0) {
    std::vector<std::uint8_t> e(0x118, 0);
    std::memcpy(e.data(), "\x7F" "ELF", 4);
    e[4] = 2; // 64-bit
    e[5] = 1; // little-endian
    e[6] = 1;
    put_u16(&e[18], 62); // x86-64
    put_u64(&e[32], 64); // program headers
    put_u16(&e[54], 56);
    put_u16(&e[56], 1);
    put_u32(&e[64], 0x61000001); // PT_SCE_PROCPARAM
    put_u64(&e[64 + 8], 0x100);
    put_u64(&e[64 + 32], 24);
    put_u64(&e[0x100], 24);
    put_u32(&e[0x108], 0x4942524F); // "ORBI"
    put_u32(&e[0x10C], version);
    put_u32(&e[0x110], 0x11008001); // a PS4 SDK (11.00)
    if (version > 1) put_u32(&e[0x114], ps5_sdk);
    return e;
}

class Buffer final : public RandomAccess {
public:
    explicit Buffer(std::vector<std::uint8_t> d) : d_(std::move(d)) {}
    Result<std::uint64_t> size() const override { return d_.size(); }
    Status read_at(std::uint64_t offset, MutableBytes out) const override {
        if (offset + out.size() > d_.size()) return make_error(Errc::invalid_argument, "past the end");
        std::memcpy(out.data(), d_.data() + offset, out.size());
        return {};
    }

private:
    std::vector<std::uint8_t> d_;
};

ffpfsc::Platform platform_of(const std::string& game) {
    auto folder = tree::open_folder(game);
    return folder.ok() ? ffpfsc::game_platform(**folder, (*folder)->root()) : ffpfsc::Platform::unknown;
}

} // namespace

TEST_CASE(game_platform_rules) {
    // As seen in real executables: an old PS4 one (version 1), a new PS4 one
    // (version 5, no PS5 SDK) and a PS5 one (version 5, PS5 SDK 4.00).
    CHECK(ffpfsc::executable_process_params(Buffer(elf_with_procparam(1))).platform() == ffpfsc::Platform::ps4);
    CHECK(ffpfsc::executable_process_params(Buffer(elf_with_procparam(5))).platform() == ffpfsc::Platform::ps4);
    auto ps5 = ffpfsc::executable_process_params(Buffer(elf_with_procparam(5, 0x04000031)));
    CHECK(ps5.platform() == ffpfsc::Platform::ps5);
    CHECK_EQ(ps5.ps5_sdk, 0x04000031u);
    CHECK(ffpfsc::executable_process_params(Buffer(std::vector<std::uint8_t>(0x200, 0))).platform() ==
          ffpfsc::Platform::unknown);

    std::string tmp = test::make_temp_dir();
    // eboot: 4 = a PS4 executable, 5 = a PS5 one, 0 = none readable.
    auto game = [&](const std::string& name, const std::string& title_id, int eboot, bool json, bool content_id) {
        std::string root = tmp + "/" + name;
        test::make_dir(root);
        test::make_dir(root + "/sce_sys");
        test::write_file(root + "/eboot.bin", eboot == 5   ? elf_with_procparam(5, 0x04000031)
                                              : eboot == 4 ? elf_with_procparam(5)
                                                           : std::vector<std::uint8_t>(64, 0));
        test::write_file(root + "/sce_sys/param.sfo", make_sfo({{"CATEGORY", "gd"}, {"TITLE_ID", title_id}}));
        if (json) {
            std::string text = "{\"titleId\": \"" + title_id + "\"" +
                               (content_id ? ", \"contentId\": \"UP0000-" + title_id + "_00-0000000000000000\"" : "") + "}";
            test::write_file(root + "/sce_sys/param.json", std::vector<std::uint8_t>(text.begin(), text.end()));
        }
        return root;
    };
    // The title ID decides first, whatever the rest says.
    CHECK(platform_of(game("a", "CUSA00001", 5, true, true)) == ffpfsc::Platform::ps4);
    CHECK(platform_of(game("b", "PPSA00001", 4, false, false)) == ffpfsc::Platform::ps5);
    // Homebrew IDs: the executable decides.
    CHECK(platform_of(game("c", "LAPY00001", 4, true, true)) == ffpfsc::Platform::ps4);
    CHECK(platform_of(game("d", "LAPY00002", 5, false, false)) == ffpfsc::Platform::ps5);
    // Neither: the metadata (param.sfo without a contentId'd param.json is PS4).
    CHECK(platform_of(game("e", "FAKE00001", 0, false, false)) == ffpfsc::Platform::ps4);
    CHECK(platform_of(game("f", "FAKE00002", 0, true, false)) == ffpfsc::Platform::ps4);
    CHECK(platform_of(game("g", "FAKE00003", 0, true, true)) == ffpfsc::Platform::ps5);
}

TEST_CASE(ps4_package_new_crypt_reads) {
    // Packages from newer tools key their PFS with HMAC(EKPFS, seed).
    std::string tmp = test::make_temp_dir();
    std::vector<std::uint8_t> eboot = make_package(tmp, tmp + "/new.pkg", true);
    CHECK(!eboot.empty());
    auto opened = File::open(tmp + "/new.pkg", File::Mode::read);
    REQUIRE_OK(opened);
    std::shared_ptr<const RandomAccess> file = std::make_shared<File>(std::move(*opened));
    auto package = fpkg::read_package(*file);
    REQUIRE_OK(package);
    CHECK(package->ps4_new_crypt());
    auto outer = fpkg::OuterPfs::open(file, *package);
    REQUIRE_OK(outer);
    CHECK((*outer)->superblock_icv_ok());
    auto input = convert::open(tmp + "/new.pkg");
    REQUIRE_OK(input);
    const tree::Node* e = tree::find(input->tree->root(), "eboot.bin");
    CHECK(e && read_all(*input->tree, *e) == eboot);
}


namespace {

std::vector<std::uint8_t> ps4_sfo(const std::string& category, const std::string& version) {
    return make_sfo({{"APP_VER", version},
                     {"CATEGORY", category},
                     {"CONTENT_ID", kContentId},
                     {"FORMAT", "obs"},
                     {"PUBTOOLINFO", "c_date=20200102,c_time=030405"},
                     {"TITLE", "Synthetic"},
                     {"TITLE_ID", "CUSA00000"}});
}

// A PS4 update dump (patch0) for make_ps4_game's game: a new eboot, a new
// data file, its own param.sfo (category gp), what only updates and dumpers
// carry, and trophy01.trp encrypted.
std::string make_ps4_update(const std::string& tmp) {
    std::string upd = tmp + "/ps4patch";
    for (const char* d : {"", "/sce_sys", "/sce_sys/trophy", "/sce_sys/app", "/sce_sys/changeinfo", "/data", "/decrypted"})
        test::make_dir(upd + d);
    test::write_file(upd + "/eboot.bin", pattern(210000, 31));
    test::write_file(upd + "/data/new.bin", pattern(70000, 32));
    test::write_file(upd + "/sce_sys/param.sfo", ps4_sfo("gp", "01.03"));
    test::write_file(upd + "/sce_sys/trophy/trophy00.trp", trp(3100, 33));
    test::write_file(upd + "/sce_sys/trophy/trophy01.trp", pattern(2900, 34)); // encrypted: no signature
    test::write_file(upd + "/sce_sys/app/playgo-chunk.dat", pattern(100, 35));
    test::write_file(upd + "/sce_sys/changeinfo/changeinfo.xml", pattern(50, 36));
    test::write_file(upd + "/sce_discmap_patch.plt", pattern(40, 37));
    test::write_file(upd + "/decrypted/eboot.bin", pattern(10, 38));
    return upd;
}

} // namespace

// An update merged into its game (issues #12 and #13): the reporter's recipe
// done by hand on disk and by --update give the same package, from an update
// folder or an image of it.
TEST_CASE(ps4_update_merges_into_the_game) {
    std::string tmp = test::make_temp_dir();
    std::string game = make_ps4_game(tmp);
    test::write_file(game + "/sce_sys/param.sfo", ps4_sfo("gd", "01.00"));
    test::write_file(game + "/sce_sys/trophy/trophy01.trp", trp(3200, 40));
    test::write_file(game + "/sce_discmap.plt", pattern(40, 41));
    std::string upd = make_ps4_update(tmp);

    // By hand: the update's files over the game's, the update-only ones left
    // out, the game's param.sfo at the update's version, its plain trophy01.
    std::string hand = tmp + "/hand";
    for (const char* d : {"", "/sce_sys", "/sce_sys/trophy", "/data", "/data/sub"}) test::make_dir(hand + d);
    for (const char* f : {"/data/big.bin", "/data/sub/empty.bin", "/data/sub/Small_File.txt", "/sce_sys/icon0.png",
                          "/sce_sys/nptitle.dat", "/sce_sys/trophy/trophy01.trp"})
        test::write_file(hand + f, test::read_file(game + f));
    for (const char* f : {"/eboot.bin", "/data/new.bin", "/sce_sys/trophy/trophy00.trp"})
        test::write_file(hand + f, test::read_file(upd + f));
    test::write_file(hand + "/sce_sys/param.sfo", ps4_sfo("gd", "01.03"));

    fpkg::ps4::Keys keys = test_keys();
    convert::Options o;
    o.fpkg_ps4.keys = &keys;
    auto by_hand = convert::run(hand, tmp + "/hand.pkg", convert::Format::fpkg, o);
    REQUIRE_OK(by_hand);
    o.update = upd;
    auto merged = convert::run(game, tmp + "/merged.pkg", convert::Format::fpkg, o);
    REQUIRE_OK(merged);
    CHECK(test::read_file(tmp + "/merged.pkg") == test::read_file(tmp + "/hand.pkg"));
    CHECK(merged->update.has_value());
    if (!merged->update) return;
    CHECK(merged->update->base_version == "01.00");
    CHECK(merged->update->update_version == "01.03");
    CHECK(merged->update->replaced == 4); // eboot.bin, param.sfo, trophy00.trp, trophy01.trp
    CHECK(merged->update->added == 1); // data/new.bin
    CHECK(merged->update->kept_base == std::vector<std::string>{"sce_sys/trophy/trophy01.trp"});
    std::vector<std::string> left = merged->update->left_out;
    std::sort(left.begin(), left.end());
    CHECK(left == (std::vector<std::string>{"decrypted/eboot.bin", "sce_discmap.plt", "sce_discmap_patch.plt",
                                            "sce_sys/app/playgo-chunk.dat", "sce_sys/changeinfo/changeinfo.xml"}));

    // The update as an exFAT image (which gains a param.json): the same package.
    convert::Options plain;
    REQUIRE_OK(convert::run(upd, tmp + "/patch.exfat", convert::Format::exfat, plain));
    o.update = tmp + "/patch.exfat";
    REQUIRE_OK(convert::run(game, tmp + "/merged2.pkg", convert::Format::fpkg, o));
    CHECK(test::read_file(tmp + "/merged2.pkg") == test::read_file(tmp + "/hand.pkg"));

    // Without the game's plain trophy01, the encrypted one stays, with a warning,
    // and the package refuses it.
    std::remove((game + "/sce_sys/trophy/trophy01.trp").c_str());
    o.update = upd;
    auto refused = convert::run(game, tmp + "/merged3.pkg", convert::Format::fpkg, o);
    CHECK(!refused.ok());
}

// The update of another game, or of a game for the other console, is refused.
TEST_CASE(ps4_update_of_another_game_is_refused) {
    std::string tmp = test::make_temp_dir();
    std::string game = make_ps4_game(tmp);
    std::string upd = make_ps4_update(tmp);
    test::write_file(upd + "/sce_sys/param.sfo", make_sfo({{"APP_VER", "01.03"},
                                                            {"CATEGORY", "gp"},
                                                            {"CONTENT_ID", "UP0000-CUSA00001_00-0000000000000000"},
                                                            {"TITLE_ID", "CUSA00001"}}));
    convert::Options o;
    o.update = upd;
    auto r = convert::run(game, tmp + "/out.exfat", convert::Format::exfat, o);
    CHECK(!r.ok());
    if (!r.ok()) CHECK(r.error().message.find("CUSA00001") != std::string::npos);
}
