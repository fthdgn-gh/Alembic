// SPDX-License-Identifier: GPL-3.0-or-later
#include "alembic/fpkg_install.hpp"

#include "alembic/bytes.hpp"
#include "alembic/crypto.hpp"
#include "alembic/fpkg.hpp"
#include "alembic/fpkg_build.hpp"
#include "alembic/json.hpp"

#include <cstdio>
#include <algorithm>
#include <cstring>
#include <iterator>
#include <string_view>

namespace alembic::fpkg::install {
namespace {

Error bad(const std::string& message) { return make_error(Errc::invalid_data, message); }

std::string hex_upper(const std::uint8_t* p, std::size_t n) {
    static const char* digits = "0123456789ABCDEF";
    std::string s;
    for (std::size_t i = 0; i < n; ++i) {
        s.push_back(digits[p[i] >> 4]);
        s.push_back(digits[p[i] & 15]);
    }
    return s;
}

// JSON string contents as the console's installer writes them: '/' escaped too.
std::string json_escape(const std::string& v) {
    std::string out;
    for (char c : v) {
        auto u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\' || c == '/') {
            out.push_back('\\');
            out.push_back(c);
        } else if (u < 0x20) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", u);
            out += b;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

void append(std::vector<std::uint8_t>& out, const std::string& s) { out.insert(out.end(), s.begin(), s.end()); }

// PlayGo's d0.pdb / d1.pdb: u32 1, then records {u32 id, u32 length, u32
// length, value}, then CRC32C of everything before. The two files hold the
// same records in their own fixed orders (the same in every PS5 install
// seen). Values that differ between packages are filled in; the rest are what
// every PS5 install seen holds.
enum class F { raw, content_id, pkg, si, name, url, json, version, states, chunks, languages, task };
struct PdbRecord {
    std::uint32_t id;
    F kind;
    std::string_view raw;
};
#define V(s) std::string_view(s, sizeof(s) - 1)
constexpr PdbRecord kD0[] = {
    {0xf4262, F::raw, V("\x00")},
    {0xf4434, F::raw, V("\x06\x00\x60\x12")},
    {0xf4309, F::raw, V("\x00")},
    {0xf4242, F::raw, V("\xff\xff\xff\xff")},
    {0xf4257, F::si, {}},
    {0xf4308, F::raw, V("\x04\x00\x00\x00")},
    {0xf4435, F::raw, V("\x00")},
    {0xf424d, F::name, {}},
    {0xf425d, F::raw, V("\x01")},
    {0xf4316, F::raw, V("\x00")},
    {0xf4241, F::content_id, {}},
    {0xf4243, F::raw, V("\x00\x00\x00\x00")},
    {0xf424c, F::raw, V("")},
    {0xf430b, F::states, {}},
    {0xf4255, F::raw, V("\x00\x00\x00\x00")},
    {0xf430e, F::languages, {}},
    {0xf42a4, F::raw, V("\x01\x00\x00\x00")},
    {0xf42a5, F::raw, V("\x05\x00\x00\x00")},
    {0xf436d, F::raw, V("\x03\x00\x00\x00")},
    {0xf42a6, F::url, {}},
    {0xf42b0, F::raw, V("\x00")},
    {0xf42b5, F::raw, V("\x00\x00\x00\x00\x00\x00\x00\x00")},
    {0xf42b6, F::raw, V("\x00")},
    {0xf4258, F::si, {}},
    {0xf4370, F::raw, V("\x00")},
    {0xf42ab, F::version, {}},
    {0xf42ba, F::version, {}},
    {0xf4256, F::raw, V("\x00\x00\x00\x00")},
    {0xf42b7, F::raw, V("\x05\x00\x00\x00")},
    {0xf431f, F::raw, V("\x00")},
    {0xf4250, F::raw, V("\x00\x00\x00\x00")},
    {0xf42af, F::raw, V("\x00")},
    {0xf4320, F::raw, V("\x04\x00\x00\x00\x00\x00\x00\x00")},
    {0xf4248, F::pkg, {}},
    {0xf4251, F::raw, V("\x00\x00\x00\x00\x00\x00\x00\x00")},
    {0xf4252, F::raw, V("\x00\x00\x00\x00\x00\x00\x00\x00")},
    {0xf4311, F::raw, V("\x01\x00\x00\x00\x00\x00\x00\x00")},
    {0xf424a, F::raw, V("\x64\x00\x00\x00")},
    {0xf430d, F::raw, V("\x30\x30")},
    {0xf4246, F::pkg, {}},
    {0xf431b, F::task, {}},
    {0xf4240, F::raw, V("\x04\x00\x00\x00")},
    {0xf4245, F::raw, V("\x00\x00\x00\x00")},
    {0xf4244, F::raw, V("\x07\x00\x00\x00")},
    {0xf42a7, F::json, {}},
    {0xf4312, F::raw, V("\xff\xff\xff\xff\xff\xff\xff\xff")},
    {0xf4247, F::pkg, {}},
    {0xf4249, F::pkg, {}},
    {0xf4253, F::raw, V("\x00\x00\x00\x00\x00\x00\x00\x00")},
    {0xf4254, F::raw, V("\x00\x00\x00\x00\x00\x00\x00\x00")},
    {0xf424b, F::raw, V("\x00\x00\x00\x00\x00\x00\x00\x00")},
    {0xf430c, F::chunks, {}},
};
constexpr PdbRecord kD1[] = {
    {0xf4309, F::raw, V("\x00")},
    {0xf4242, F::raw, V("\xff\xff\xff\xff")},
    {0xf4262, F::raw, V("\x00")},
    {0xf4434, F::raw, V("\x06\x00\x60\x12")},
    {0xf4257, F::si, {}},
    {0xf4308, F::raw, V("\x04\x00\x00\x00")},
    {0xf4435, F::raw, V("\x00")},
    {0xf424d, F::name, {}},
    {0xf4316, F::raw, V("\x00")},
    {0xf425d, F::raw, V("\x01")},
    {0xf4241, F::content_id, {}},
    {0xf4243, F::raw, V("\x00\x00\x00\x00")},
    {0xf430b, F::states, {}},
    {0xf424c, F::raw, V("")},
    {0xf430e, F::languages, {}},
    {0xf4255, F::raw, V("\x00\x00\x00\x00")},
    {0xf42a4, F::raw, V("\x01\x00\x00\x00")},
    {0xf42a5, F::raw, V("\x05\x00\x00\x00")},
    {0xf42a6, F::url, {}},
    {0xf436d, F::raw, V("\x03\x00\x00\x00")},
    {0xf42b0, F::raw, V("\x00")},
    {0xf42b5, F::raw, V("\x00\x00\x00\x00\x00\x00\x00\x00")},
    {0xf42b6, F::raw, V("\x00")},
    {0xf4258, F::si, {}},
    {0xf4370, F::raw, V("\x00")},
    {0xf42ab, F::version, {}},
    {0xf42ba, F::version, {}},
    {0xf4256, F::raw, V("\x00\x00\x00\x00")},
    {0xf42b7, F::raw, V("\x05\x00\x00\x00")},
    {0xf4250, F::raw, V("\x00\x00\x00\x00")},
    {0xf431f, F::raw, V("\x00")},
    {0xf4320, F::raw, V("\x04\x00\x00\x00\x00\x00\x00\x00")},
    {0xf42af, F::raw, V("\x00")},
    {0xf4248, F::pkg, {}},
    {0xf4251, F::raw, V("\x00\x00\x00\x00\x00\x00\x00\x00")},
    {0xf4252, F::raw, V("\x00\x00\x00\x00\x00\x00\x00\x00")},
    {0xf424a, F::raw, V("\x64\x00\x00\x00")},
    {0xf4311, F::raw, V("\x01\x00\x00\x00\x00\x00\x00\x00")},
    {0xf4246, F::pkg, {}},
    {0xf430d, F::raw, V("\x30\x30")},
    {0xf431b, F::task, {}},
    {0xf4240, F::raw, V("\x04\x00\x00\x00")},
    {0xf4245, F::raw, V("\x00\x00\x00\x00")},
    {0xf4244, F::raw, V("\x07\x00\x00\x00")},
    {0xf42a7, F::json, {}},
    {0xf4312, F::raw, V("\xff\xff\xff\xff\xff\xff\xff\xff")},
    {0xf4247, F::pkg, {}},
    {0xf4249, F::pkg, {}},
    {0xf4253, F::raw, V("\x00\x00\x00\x00\x00\x00\x00\x00")},
    {0xf4254, F::raw, V("\x00\x00\x00\x00\x00\x00\x00\x00")},
    {0xf430c, F::chunks, {}},
    {0xf424b, F::raw, V("\x00\x00\x00\x00\x00\x00\x00\x00")},
};
#undef V

} // namespace

Result<std::vector<std::pair<std::string, std::vector<std::uint8_t>>>> read_stored_zip(Bytes zip) {
    // The end-of-central-directory record: the last 22 bytes (no comment).
    if (zip.size() < 22) return bad("the SI is too short for a ZIP");
    const std::uint8_t* end = zip.data() + zip.size() - 22;
    if (get_u32(end) != 0x06054b50) return bad("the SI has no ZIP end record");
    std::uint16_t count = get_u16(end + 10);
    std::uint32_t cd_size = get_u32(end + 12), cd_offset = get_u32(end + 16);
    if (static_cast<std::uint64_t>(cd_offset) + cd_size > zip.size() - 22) return bad("the SI's ZIP directory is outside it");
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> members;
    std::size_t at = cd_offset;
    for (std::uint16_t i = 0; i < count; ++i) {
        if (at + 46 > cd_offset + cd_size || get_u32(zip.data() + at) != 0x02014b50) return bad("a broken ZIP directory entry in the SI");
        const std::uint8_t* e = zip.data() + at;
        std::uint16_t method = get_u16(e + 10), name_len = get_u16(e + 28), extra = get_u16(e + 30), comment = get_u16(e + 32);
        std::uint32_t size = get_u32(e + 20), stored = get_u32(e + 24), local = get_u32(e + 42);
        if (method != 0 || size != stored) return bad("the SI has a compressed member");
        if (at + 46 + name_len > cd_offset + cd_size) return bad("a ZIP name is outside the SI's directory");
        std::string name(reinterpret_cast<const char*>(e + 46), name_len);
        if (static_cast<std::uint64_t>(local) + 30 > zip.size() || get_u32(zip.data() + local) != 0x04034b50)
            return bad("a ZIP member of the SI has no local header");
        std::uint64_t data = local + 30ull + get_u16(zip.data() + local + 26) + get_u16(zip.data() + local + 28);
        if (data + size > zip.size()) return bad("a ZIP member is outside the SI");
        members.push_back({std::move(name), std::vector<std::uint8_t>(zip.begin() + static_cast<std::ptrdiff_t>(data),
                                                                       zip.begin() + static_cast<std::ptrdiff_t>(data + size))});
        at += 46u + name_len + extra + comment;
    }
    return members;
}

Result<Inputs> make_inputs(Bytes head, Bytes cnt_header, std::uint64_t app_pkg_size, Bytes param_json, Bytes si) {
    if (head.size() < 0x100 || std::memcmp(head.data(), "\x7F" "FIH", 4) != 0) return bad("app.pkg does not start with a FIH header");
    if (cnt_header.size() < 0x1000 || std::memcmp(cnt_header.data(), "\x7F" "CNT", 4) != 0) return bad("no CNT header");
    Inputs in;
    in.retail_signed = head[5] == 0x80;
    in.app_pkg_size = app_pkg_size;
    in.content_id.assign(reinterpret_cast<const char*>(cnt_header.data() + 0x40), 36);
    if (in.content_id.size() != 36 || in.content_id[6] != '-' || in.content_id[16] != '_')
        return bad("the CNT header's content ID is not one");
    in.title_id = in.content_id.substr(7, 9);
    std::memcpy(in.package_digest, cnt_header.data() + 0xFE0, 32);
    ALEMBIC_ASSIGN(auto props, json::top_level_properties(
                                   std::string_view(reinterpret_cast<const char*>(param_json.data()), param_json.size())));
    std::string content_version;
    for (const auto& p : props) {
        if (p.name == "masterVersion" && p.value) in.master_version = *p.value;
        if (p.name == "contentVersion" && p.value) content_version = *p.value;
    }
    in.content_version = content_version;
    in.si_size = si.size();
    // Without masterVersion: contentVersion's first part ("01.000.002" ->
    // "01.00"; a guess, every package seen has masterVersion).
    if (in.master_version.empty() && content_version.size() >= 5) in.master_version = content_version.substr(0, 5);
    if (in.master_version.size() != 5) return bad("param.json has no masterVersion like 01.00");
    ALEMBIC_ASSIGN(auto members, read_stored_zip(si));
    for (auto& [name, data] : members) {
        if (name == "config/" + in.content_id + "/playgo-chunk.crc") in.playgo_crc = std::move(data);
        else if (name == "common/etc/playgo-chunk.dat") in.playgo_chunk = std::move(data);
    }
    if (in.playgo_crc.empty() || in.playgo_chunk.empty()) return bad("the SI has no playgo-chunk.crc or playgo-chunk.dat");
    return in;
}

namespace {

// Two files read as one.
class Joined final : public RandomAccess {
public:
    Joined(File a, std::uint64_t a_size, File b, std::uint64_t b_size)
        : a_(std::move(a)), b_(std::move(b)), a_size_(a_size), b_size_(b_size) {}
    Result<std::uint64_t> size() const override { return a_size_ + b_size_; }
    Status read_at(std::uint64_t offset, MutableBytes out) const override {
        if (offset + out.size() > a_size_ + b_size_) return make_error(Errc::io, "read past the end of the package");
        std::size_t first = offset < a_size_ ? static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), a_size_ - offset)) : 0;
        if (first) ALEMBIC_TRY(a_.read_at(offset, out.subspan(0, first)));
        if (first < out.size()) ALEMBIC_TRY(b_.read_at(offset + first - a_size_, out.subspan(first)));
        return {};
    }

private:
    File a_, b_;
    std::uint64_t a_size_, b_size_;
};

} // namespace

Result<Inputs> read_inputs(const std::string& app_pkg_path, const std::string& app_si_path) {
    ALEMBIC_ASSIGN(File a, File::open(app_pkg_path, File::Mode::read));
    ALEMBIC_ASSIGN(File b, File::open(app_si_path, File::Mode::read));
    ALEMBIC_ASSIGN(std::uint64_t a_size, a.size());
    ALEMBIC_ASSIGN(std::uint64_t b_size, b.size());
    Joined whole(std::move(a), a_size, std::move(b), b_size);
    ALEMBIC_ASSIGN(Package package, read_package(whole));
    const Segment* si = nullptr;
    for (const Segment& seg : package.segments)
        if (seg.name == "SI") si = &seg;
    if (!si || si->offset != a_size || si->size != b_size) return bad("app.pkg and app.si are not a package split at its SI");
    const CntEntry* param = nullptr;
    for (const CntEntry& e : package.entries)
        if (e.id == 0x2000) param = &e;
    if (!param) return bad("the package has no param.json");
    ALEMBIC_ASSIGN(std::vector<std::uint8_t> param_json, read_entry(whole, package, *param));
    std::vector<std::uint8_t> head(0x10000), cnt(0x1000), si_bytes(static_cast<std::size_t>(b_size));
    ALEMBIC_TRY(whole.read_at(0, MutableBytes(head.data(), head.size())));
    ALEMBIC_TRY(whole.read_at(package.cnt_offset, MutableBytes(cnt.data(), cnt.size())));
    ALEMBIC_TRY(whole.read_at(a_size, MutableBytes(si_bytes.data(), si_bytes.size())));
    return make_inputs(head, cnt, a_size, param_json, si_bytes);
}

Result<Files> make_files(const Inputs& in, const std::string& url) {
    Files f;
    f.app_crc = in.playgo_crc;
    const crypto::Digest crc_sha = crypto::sha256(Bytes(in.playgo_crc.data(), in.playgo_crc.size()));
    const std::string size = std::to_string(in.app_pkg_size);

    // app.json: the keys in the order the installer writes them.
    std::string j = std::string("{\"fake\":true,\"numberOfSplitFiles\":1,\"originalFileSize\":") + size +
                    ",\"packageDigest\":\"" + hex_upper(in.package_digest, 32) + "\",\"pieces\":[{\"fileOffset\":0,\"fileSize\":" +
                    size + ",\"url\":\"" + json_escape(url) + "\"}],\"playgoChunkCrcHashValue\":\"" +
                    hex_upper(crc_sha.data(), crc_sha.size()) + "\"}";
    append(f.app_json, j);

    // app.pbm: a 0x100-byte header, one bit per 64 KiB block of app.pkg (all
    // there, most significant bit first), then SHA-256 of all before it.
    const std::uint64_t blocks = div_round_up(in.app_pkg_size, 0x10000);
    const std::uint64_t bitmap = div_round_up(blocks, 8);
    if (bitmap > 0xFFFFFFFFull) return bad("app.pkg is too large");
    std::vector<std::uint8_t> pbm(0x100 + bitmap, 0);
    std::memcpy(pbm.data(), "pdbm", 4);
    std::memcpy(pbm.data() + 4, in.title_id.data(), 9);       // NUL ended at 0x0D
    std::memcpy(pbm.data() + 0x0E, in.master_version.data(), 5); // NUL ended at 0x13
    put_u32(&pbm[0x14], 0x990);
    put_u32(&pbm[0x18], 0x10000);
    put_u32(&pbm[0x1C], in.retail_signed ? 0x310000 : 0x110000);
    put_u64(&pbm[0x20], in.app_pkg_size);
    std::memcpy(&pbm[0x60], in.package_digest, 32);
    put_u32(&pbm[0xA0], 1);
    put_u32(&pbm[0xA8], 0x100);
    put_u32(&pbm[0xAC], static_cast<std::uint32_t>(bitmap));
    std::memset(&pbm[0x100], 0xFF, static_cast<std::size_t>(bitmap));
    if (unsigned rest = static_cast<unsigned>(blocks % 8)) pbm[0x100 + bitmap - 1] = static_cast<std::uint8_t>(0xFF00u >> rest);
    const crypto::Digest pbm_sha = crypto::sha256(Bytes(pbm.data(), pbm.size()));
    pbm.insert(pbm.end(), pbm_sha.begin(), pbm_sha.end());
    f.app_pbm = std::move(pbm);

    // app.xml: every chunk there (locus 3). Consecutive chunks of the same
    // scenarios share one <chunks> element; its language_mask is the union of
    // the language-specific chunks' masks (those that are not all ones), or
    // all ones when every chunk is for every language. Seen: a package whose
    // chunks each name one of 31 languages, plus two for all, gets
    // 0xfffffffe00000000; one-chunk packages get all ones. The grouping by
    // scenario is a guess: every package seen has a single scenario.
    ALEMBIC_ASSIGN(build::PlayGoProject project, build::parse_playgo_chunk(in.playgo_chunk));
    std::vector<std::uint64_t> scenario_mask(project.chunks.size(), 0);
    for (std::size_t s = 0; s < project.scenarios.size() && s < 64; ++s)
        for (int c : project.scenarios[s].chunks)
            if (c >= 0 && static_cast<std::size_t>(c) < scenario_mask.size()) scenario_mask[c] |= 1ull << s;
    // Every chunk with the same mask (our single-chunk packages, or a game
    // whose 100 chunks all name one language): the installer writes all ones
    // (NOTES 2026-11-30: with the one bit, a title registered by us did not
    // mount where the installer's own copy did).
    bool uniform = true;
    for (const auto& c : project.chunks) uniform = uniform && c.language_mask == project.chunks.front().language_mask;
    auto languages = [&](std::size_t from, std::size_t to) {
        if (uniform) return ~0ull;
        std::uint64_t mask = 0;
        for (std::size_t i = from; i < to; ++i)
            if (project.chunks[i].language_mask != ~0ull) mask |= project.chunks[i].language_mask;
        return mask ? mask : ~0ull;
    };
    std::string x = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<psproject fmt=\"playgo-status\" version=\"2000\"><chunk_status chunk_count=\"" +
                    std::to_string(project.chunks.size()) + "\">";
    const std::uint64_t all_languages = languages(0, project.chunks.size());
    for (std::size_t i = 0; i < project.chunks.size(); ++i) {
        if (i == 0 || scenario_mask[i] != scenario_mask[i - 1]) {
            std::size_t end = i;
            while (end < project.chunks.size() && scenario_mask[end] == scenario_mask[i]) ++end;
            if (i) x += "</chunks>";
            x += "<chunks language_mask=\"" + std::to_string(languages(i, end)) + "\" scenario_mask=\"" +
                 std::to_string(scenario_mask[i]) + "\">";
        }
        x += "<chunk id=\"" + std::to_string(i) + "\" locus=\"3\" req_locus=\"3\"/>";
    }
    x += "</chunks><scenarios>";
    for (const auto& s : project.scenarios) {
        x += "<scenario>";
        for (std::size_t k = 0; k < s.chunks.size(); ++k) x += (k ? " " : "") + std::to_string(s.chunks[k]);
        x += "</scenario>";
    }
    x += "</scenarios></chunk_status></psproject>";
    append(f.app_xml, x);

    auto pdb = [&](const PdbRecord* records, std::size_t count) {
        std::vector<std::uint8_t> out(4, 0);
        put_u32(out.data(), 1);
        auto u64 = [](std::uint64_t v) {
            std::string s(8, '\0');
            put_u64(reinterpret_cast<std::uint8_t*>(s.data()), v);
            return s;
        };
        for (std::size_t r = 0; r < count; ++r) {
            std::string v;
            switch (records[r].kind) {
            case F::raw: v = std::string(records[r].raw); break;
            case F::content_id: v = in.content_id; break;
            case F::pkg: v = u64(in.app_pkg_size); break;
            case F::si: v = u64(in.si_size); break;
            case F::name: v = in.title_name; break;
            case F::url: v = url; break;
            case F::json: v = j; break;
            case F::version: v = in.content_version; break;
            case F::states: v = std::string(project.chunks.size(), '\x03'); break;
            case F::chunks:
                for (std::size_t c = 0; c < project.chunks.size(); ++c) {
                    v.push_back(static_cast<char>(c & 0xFF));
                    v.push_back(static_cast<char>((c >> 8) & 0xFF));
                    v += std::string("\x03\x00", 2);
                }
                break;
            case F::languages: v = u64(all_languages); break;
            case F::task: break; // empty, as an install from a file leaves it (the console empties it at boot anyway)
            }
            std::uint8_t h[12];
            put_u32(h, records[r].id);
            put_u32(h + 4, static_cast<std::uint32_t>(v.size()));
            put_u32(h + 8, static_cast<std::uint32_t>(v.size()));
            out.insert(out.end(), h, h + 12);
            append(out, v);
        }
        std::uint8_t crc[4];
        put_u32(crc, crypto::crc32c(Bytes(out.data(), out.size())));
        out.insert(out.end(), crc, crc + 4);
        return out;
    };
    f.d0_pdb = pdb(kD0, std::size(kD0));
    f.d1_pdb = pdb(kD1, std::size(kD1));
    return f;
}

} // namespace alembic::fpkg::install
