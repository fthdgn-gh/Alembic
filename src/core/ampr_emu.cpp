// SPDX-License-Identifier: GPL-3.0-or-later
#include "alembic/ampr_emu.hpp"

#include "alembic/exfat.hpp"
#include "alembic/ffpfsc.hpp"
#include "alembic/unicode.hpp"

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace alembic::ampr_emu {

namespace {

const tree::Node* child_dir(const tree::Node& dir, const char* name) {
    const tree::Node* n = tree::find_child_icase(dir, name);
    return n && n->is_directory ? n : nullptr;
}

// Whether `file` contains `needle`, reading it in large pieces.
Result<bool> contains(const RandomAccess& file, std::string_view needle, const ProgressFn& progress) {
    ALEMBIC_ASSIGN(std::uint64_t size, file.size());
    constexpr std::size_t kChunk = 4 << 20;
    const std::size_t keep = needle.size() - 1; // bytes carried over so a match across pieces is found
    std::vector<std::uint8_t> buffer(kChunk + keep);
    std::size_t carried = 0;
    for (std::uint64_t at = 0; at < size;) {
        auto n = static_cast<std::size_t>(std::min<std::uint64_t>(kChunk, size - at));
        ALEMBIC_TRY(file.read_at(at, MutableBytes(buffer.data() + carried, n)));
        at += n;
        std::size_t have = carried + n;
        auto end = buffer.begin() + static_cast<std::ptrdiff_t>(have);
        if (std::search(buffer.begin(), end, needle.begin(), needle.end()) != end) return true;
        carried = std::min(keep, have);
        std::memmove(buffer.data(), buffer.data() + have - carried, carried);
        if (progress && !progress({"Checking eboot.bin", at, size})) return make_error(Errc::cancelled, "cancelled");
    }
    return false;
}

std::uint16_t le16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | p[1] << 8); }
std::uint32_t le32(const std::uint8_t* p) { return le16(p) | static_cast<std::uint32_t>(le16(p + 2)) << 16; }
std::uint64_t le64(const std::uint8_t* p) { return le32(p) | static_cast<std::uint64_t>(le32(p + 4)) << 32; }

// The libraries an executable imports, from its dynamic table: DT_NEEDED and
// the SCE module and library tags (PS4 numbers, string table in
// PT_SCE_DYNLIBDATA; PS5 numbers, DT_STRTAB at an address). A plain ELF or a
// SELF whose segments are stored as they are (fake-signed, dumped); nullopt
// when the file cannot be read that way (an encrypted SELF, say).
std::optional<std::vector<std::string>> imported_names(const RandomAccess& file) {
    auto size = file.size();
    if (!size.ok() || *size < 64) return std::nullopt;
    std::vector<std::uint8_t> head(static_cast<std::size_t>(std::min<std::uint64_t>(*size, 1u << 16)));
    if (!file.read_at(0, head).ok()) return std::nullopt;
    const std::uint32_t magic = le32(head.data());
    const bool self = magic == 0x1D3D154Fu || magic == 0xEEF51454u;
    const std::size_t blocks = self ? le16(&head[24]) : 0;
    const std::size_t elf = self ? 32 + blocks * 32 : 0;
    if (blocks > 256 || elf + 64 > head.size() || std::memcmp(&head[elf], "\x7F" "ELF", 4) != 0 || head[elf + 4] != 2) return std::nullopt;
    const std::uint64_t phoff = le64(&head[elf + 32]);
    const std::size_t count = le16(&head[elf + 56]);
    if (le16(&head[elf + 54]) != 56 || count == 0 || count > 64 || phoff > head.size() || elf + phoff + count * 56 > head.size())
        return std::nullopt;
    struct Ph { std::uint32_t type; std::uint64_t offset, vaddr, filesz; };
    std::vector<Ph> ph(count);
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint8_t* e = &head[elf + phoff + i * 56];
        ph[i] = {le32(e), le64(e + 8), le64(e + 16), le64(e + 32)};
    }
    // An ELF file range, where it is in this file (a SELF keeps each segment
    // in a data block of its own, flagged 0x800, stored unpacked).
    auto locate = [&](std::uint64_t offset, std::uint64_t length) -> std::optional<std::uint64_t> {
        if (!self) return offset + length <= *size ? std::optional<std::uint64_t>(offset) : std::nullopt;
        for (std::size_t i = 0; i < count; ++i) {
            if (offset < ph[i].offset || offset + length > ph[i].offset + ph[i].filesz) continue;
            for (std::size_t b = 0; b < blocks; ++b) {
                const std::uint8_t* e = &head[32 + b * 32];
                const std::uint64_t flags = le64(e), physical = le64(e + 8), stored = le64(e + 16), unpacked = le64(e + 24);
                if ((flags >> 20) != i || !(flags & 0x800u) || (flags & 0xAu) || stored != unpacked) continue;
                const std::uint64_t at = physical + (offset - ph[i].offset);
                if (at + length <= *size && offset - ph[i].offset + length <= stored) return at;
            }
        }
        return std::nullopt;
    };
    auto read = [&](std::uint64_t offset, std::uint64_t length, std::vector<std::uint8_t>& out) {
        if (length > (16u << 20)) return false;
        auto at = locate(offset, length);
        out.resize(static_cast<std::size_t>(length));
        return at && file.read_at(*at, out).ok();
    };
    const Ph* dynamic = nullptr;
    const Ph* dynlib = nullptr;
    for (const Ph& p : ph) {
        if (p.type == 2) dynamic = &p;
        if (p.type == 0x61000000u) dynlib = &p;
    }
    if (!dynamic) return std::nullopt;
    std::vector<std::uint8_t> table;
    if (!read(dynamic->offset, dynamic->filesz, table)) return std::nullopt;
    std::uint64_t strtab = 0, strsz = 0, sce_strtab = 0, sce_strsz = 0;
    bool have_strtab = false, have_sce = false;
    std::vector<std::uint64_t> names;
    for (std::size_t e = 0; e + 16 <= table.size(); e += 16) {
        const std::uint64_t tag = le64(&table[e]), value = le64(&table[e + 8]);
        if (tag == 0) break;
        if (tag == 5) { strtab = value; have_strtab = true; }        // DT_STRTAB
        else if (tag == 10) strsz = value;                           // DT_STRSZ
        else if (tag == 0x61000035u) { sce_strtab = value; have_sce = true; } // DT_SCE_STRTAB
        else if (tag == 0x61000037u) sce_strsz = value;              // DT_SCE_STRSZ
        else if (tag == 1) names.push_back(value);                   // DT_NEEDED
        else if (tag == 0x6100000Fu || tag == 0x61000015u || tag == 0x61000045u || tag == 0x61000049u)
            names.push_back(value & 0xFFFFFFFFu);                    // SCE needed module / import lib
    }
    // The string table: PS4's inside PT_SCE_DYNLIBDATA, PS5's at an address
    // in a loadable segment.
    std::vector<std::uint8_t> strings;
    if (have_sce && dynlib && sce_strsz) {
        if (!read(dynlib->offset + sce_strtab, sce_strsz, strings)) return std::nullopt;
    } else if (have_strtab && strsz) {
        std::optional<std::uint64_t> offset;
        for (const Ph& p : ph)
            if (p.type == 1 && strtab >= p.vaddr && strtab + strsz <= p.vaddr + p.filesz) offset = p.offset + (strtab - p.vaddr);
        if (!offset || !read(*offset, strsz, strings)) return std::nullopt;
    } else {
        return std::nullopt;
    }
    std::vector<std::string> out;
    for (std::uint64_t at : names) {
        if (at >= strings.size()) continue;
        const auto* begin = reinterpret_cast<const char*>(strings.data() + at);
        out.emplace_back(begin, strnlen(begin, strings.size() - static_cast<std::size_t>(at)));
    }
    return out;
}

// Whether eboot.bin imports libSceAmpr: by its import table when it can be
// read, else (an encrypted executable, say) by the name appearing in it.
Result<bool> imports_ampr(const RandomAccess& file, const ProgressFn& progress) {
    if (auto names = imported_names(file)) {
        for (const std::string& name : *names)
            if (name == "libSceAmpr" || name.rfind("libSceAmpr.", 0) == 0) return true;
        return false;
    }
    return contains(file, "libSceAmpr", progress);
}

class Memory final : public RandomAccess {
public:
    explicit Memory(const std::vector<std::uint8_t>& data) : data_(data) {}
    Result<std::uint64_t> size() const override { return static_cast<std::uint64_t>(data_.size()); }
    bool concurrent_reads() const override { return true; }
    Status read_at(std::uint64_t offset, MutableBytes out) const override {
        if (offset > data_.size() || out.size() > data_.size() - offset)
            return make_error(Errc::invalid_argument, "read past the end of ampr_emu.index");
        if (!out.empty()) std::memcpy(out.data(), data_.data() + offset, out.size());
        return {};
    }

private:
    const std::vector<std::uint8_t>& data_;
};

// The input tree plus the emulator, and ampr_emu.index when it has none.
class WithEmulator final : public tree::Source {
public:
    WithEmulator(const tree::Source& base, std::shared_ptr<const RandomAccess> emulator)
        : base_(base), emulator_(std::move(emulator)) {}

    Status build(const Check& check, std::int64_t mtime) {
        ALEMBIC_ASSIGN(std::uint64_t size, emulator_->size());
        root_ = copy(base_.root());
        tree::Node* dir = nullptr;
        for (tree::Node& c : root_.children)
            if (c.is_directory && unicode::ascii_iequals(c.name, check.fakelib)) dir = &c;
        if (!dir) {
            tree::Node d;
            d.name = check.fakelib;
            d.is_directory = true;
            d.mtime = mtime;
            root_.children.push_back(std::move(d));
            dir = &root_.children.back();
        }
        std::string name = kFileName;
        for (const tree::Node& c : dir->children)
            if (!c.is_directory && unicode::ascii_iequals(c.name, kFileName)) name = c.name;
        std::erase_if(dir->children, [](const tree::Node& n) { return !n.is_directory && unicode::ascii_iequals(n.name, kFileName); });
        tree::Node file;
        file.name = name;
        file.size = size;
        file.mtime = mtime;
        file.id = kEmulatorId;
        dir->children.push_back(std::move(file));

        // The emulator cannot save an index it builds itself into a read-only
        // image, so one comes with it, as the image writers would make it.
        // An LZ4- or zstd-packed game keeps the index its packs came with.
        auto root_file = [&](const char* n) {
            const tree::Node* f = tree::find_child_icase(root_, n);
            return f && !f->is_directory;
        };
        if (!root_file("ampr_emu.index") && !root_file("ampr_assets.index") && !root_file("ampr_zstd.index")) {
            ALEMBIC_ASSIGN(index_, exfat::build_ampr_index(*this, root_, ampr::Scheme::ampr_emu));
            if (!index_.empty()) {
                tree::Node node;
                node.name = "ampr_emu.index";
                node.size = index_.size();
                node.mtime = mtime;
                node.id = kIndexId;
                root_.children.push_back(std::move(node));
            }
        }
        return {};
    }

    const tree::Node& root() const override { return root_; }
    const std::string& label() const override { return base_.label(); }
    bool concurrent_reads() const override { return base_.concurrent_reads() && emulator_->concurrent_reads(); }
    Result<std::shared_ptr<const RandomAccess>> open(const tree::Node& file) const override {
        if (file.is_directory) return make_error(Errc::invalid_argument, "not a file");
        if (file.id == kEmulatorId) return emulator_;
        if (file.id == kIndexId)
            return std::shared_ptr<const RandomAccess>(std::make_shared<Memory>(index_));
        if (file.id >= nodes_.size()) return make_error(Errc::invalid_argument, "not a file of this tree");
        return base_.open(*nodes_[file.id]);
    }

private:
    static constexpr std::uint64_t kEmulatorId = UINT64_MAX;
    static constexpr std::uint64_t kIndexId = UINT64_MAX - 1;

    // Our ids index nodes_, which point into the base tree.
    tree::Node copy(const tree::Node& in) {
        tree::Node out;
        out.name = in.name;
        out.is_directory = in.is_directory;
        out.size = in.size;
        out.mtime = in.mtime;
        if (in.is_directory) {
            out.children.reserve(in.children.size() + 1);
            for (const tree::Node& c : in.children) out.children.push_back(copy(c));
        } else {
            nodes_.push_back(&in);
            out.id = nodes_.size() - 1;
        }
        return out;
    }

    const tree::Source& base_;
    std::shared_ptr<const RandomAccess> emulator_;
    tree::Node root_;
    std::vector<const tree::Node*> nodes_;
    std::vector<std::uint8_t> index_;
};

} // namespace

Result<Check> check(const tree::Source& source, const ProgressFn& progress) {
    Check result;
    const tree::Node& root = source.root();
    const tree::Node* dir = child_dir(root, "fakelib2");
    if (!dir) dir = child_dir(root, "fakelib");
    if (dir) {
        result.fakelib = dir->name;
        result.has_fakelib = true;
        const tree::Node* sprx = tree::find_child_icase(*dir, kFileName);
        result.ships_emulator = sprx && !sprx->is_directory;
    }
    const tree::Node* eboot = tree::find_child_icase(root, "eboot.bin");
    if (eboot && !eboot->is_directory) {
        // By the executable's import table: a text that merely names
        // libSceAmpr (Alembic's own app has some) is not an import.
        ALEMBIC_ASSIGN(auto file, source.open(*eboot));
        ALEMBIC_ASSIGN(result.imports_ampr, imports_ampr(*file, progress));
    }
    return result;
}

Result<std::unique_ptr<tree::Source>> add(const tree::Source& source, const Check& check,
                                          std::shared_ptr<const RandomAccess> emulator, std::int64_t mtime) {
    if (!emulator) return make_error(Errc::invalid_argument, "no emulator file");
    auto tree = std::make_unique<WithEmulator>(source, std::move(emulator));
    ALEMBIC_TRY(tree->build(check, mtime));
    return std::unique_ptr<tree::Source>(std::move(tree));
}

namespace {

// The emulators' own files at the game's root (ampr.cpp and zstdpack's
// always_loose name the same ones).
bool emulator_root_file(std::string_view name) {
    for (const char* n : {"ampr_emu.index", "ampr_emu.index.tmp", "ampr_emu.index.bak", "ampr_commands.bin", "ampr_emu.log",
                          "apr_emu.log"})
        if (unicode::ascii_iequals(name, n)) return true;
    return false;
}

bool is_fakelib(std::string_view name) {
    return unicode::ascii_iequals(name, "fakelib") || unicode::ascii_iequals(name, "fakelib2");
}

// The input tree without some of its files; our ids index nodes_, which
// point into the base tree.
class Stripped final : public tree::Source {
public:
    explicit Stripped(const tree::Source& base) : base_(base) {}

    // Copies the base tree, leaving the emulator's files out.
    void build(std::vector<std::string>& removed) {
        const tree::Node& in = base_.root();
        root_.name = in.name;
        root_.is_directory = true;
        root_.mtime = in.mtime;
        for (const tree::Node& c : in.children) {
            if (!c.is_directory && emulator_root_file(c.name)) {
                removed.push_back(c.name);
                continue;
            }
            if (c.is_directory && is_fakelib(c.name)) {
                tree::Node dir = copy(c, true, c.name, removed);
                // A fakelib folder that held only the emulator is not the game's.
                if (dir.children.empty() && !c.children.empty()) continue;
                root_.children.push_back(std::move(dir));
                continue;
            }
            root_.children.push_back(copy(c, false, c.name, removed));
        }
    }

    const tree::Node& root() const override { return root_; }
    const std::string& label() const override { return base_.label(); }
    bool concurrent_reads() const override { return base_.concurrent_reads(); }
    std::string real_path(const tree::Node& file) const override {
        return !file.is_directory && file.id < nodes_.size() ? base_.real_path(*nodes_[file.id]) : std::string();
    }
    Result<std::shared_ptr<const RandomAccess>> open(const tree::Node& file) const override {
        if (file.is_directory) return make_error(Errc::invalid_argument, "not a file");
        if (file.id >= nodes_.size()) return make_error(Errc::invalid_argument, "not a file of this tree");
        return base_.open(*nodes_[file.id]);
    }

private:
    // `fakelib`: directly inside a fakelib folder, where libSceAmpr.sprx goes.
    tree::Node copy(const tree::Node& in, bool fakelib, const std::string& path, std::vector<std::string>& removed) {
        tree::Node out;
        out.name = in.name;
        out.is_directory = in.is_directory;
        out.size = in.size;
        out.mtime = in.mtime;
        if (in.is_directory) {
            out.children.reserve(in.children.size());
            for (const tree::Node& c : in.children) {
                if (fakelib && !c.is_directory && unicode::ascii_iequals(c.name, kFileName)) {
                    removed.push_back(path + "/" + c.name);
                    continue;
                }
                out.children.push_back(copy(c, false, path + "/" + c.name, removed));
            }
        } else {
            nodes_.push_back(&in);
            out.id = nodes_.size() - 1;
        }
        return out;
    }

    const tree::Source& base_;
    tree::Node root_;
    std::vector<const tree::Node*> nodes_;
};

} // namespace

Result<StripResult> strip(const tree::Source& source) {
    StripResult result;
    // Nothing to take out: the tree serves as it is (a package rebuilt from
    // it stays byte for byte what it was).
    bool any = false;
    for (const tree::Node& c : source.root().children) {
        if (!c.is_directory && emulator_root_file(c.name)) any = true;
        if (c.is_directory && is_fakelib(c.name))
            for (const tree::Node& f : c.children)
                if (!f.is_directory && unicode::ascii_iequals(f.name, kFileName)) any = true;
    }
    if (!any) return result;
    auto tree = std::make_unique<Stripped>(source);
    tree->build(result.removed);
    result.tree = std::move(tree);
    return result;
}

namespace {

// Writes `data` to a new file at `path` (over an existing one only with `overwrite`).
Status write_copy(const RandomAccess& data, const std::string& path, bool overwrite = false) {
    ALEMBIC_ASSIGN(std::uint64_t size, data.size());
    ALEMBIC_ASSIGN(AtomicOutput out, AtomicOutput::create(path, overwrite));
    std::vector<std::uint8_t> buffer(1 << 20);
    for (std::uint64_t at = 0; at < size;) {
        auto n = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), size - at));
        ALEMBIC_TRY(data.read_at(at, MutableBytes(buffer.data(), n)));
        ALEMBIC_TRY(out.file().write_at(at, Bytes(buffer.data(), n)));
        at += n;
    }
    ALEMBIC_TRY(out.commit());
    (void)make_executable(path); // a module in a game folder: the console loads it only with the execute bit
    return {};
}

Status write_bytes(const std::vector<std::uint8_t>& data, const std::string& path) {
    ALEMBIC_ASSIGN(AtomicOutput out, AtomicOutput::create(path, false));
    ALEMBIC_TRY(out.file().write_at(0, Bytes(data.data(), data.size())));
    return out.commit();
}

// A non-owning view, for add().
class Borrowed final : public RandomAccess {
public:
    explicit Borrowed(const RandomAccess& base) : base_(base) {}
    Result<std::uint64_t> size() const override { return base_.size(); }
    Status read_at(std::uint64_t offset, MutableBytes out) const override { return base_.read_at(offset, out); }

private:
    const RandomAccess& base_;
};

// Whether `a` and `b` hold the same bytes.
Result<bool> same_content(const RandomAccess& a, const RandomAccess& b) {
    ALEMBIC_ASSIGN(std::uint64_t size, a.size());
    ALEMBIC_ASSIGN(std::uint64_t other, b.size());
    if (size != other) return false;
    std::vector<std::uint8_t> x(1 << 20), y(1 << 20);
    for (std::uint64_t at = 0; at < size;) {
        auto n = static_cast<std::size_t>(std::min<std::uint64_t>(x.size(), size - at));
        ALEMBIC_TRY(a.read_at(at, MutableBytes(x.data(), n)));
        ALEMBIC_TRY(b.read_at(at, MutableBytes(y.data(), n)));
        if (std::memcmp(x.data(), y.data(), n) != 0) return false;
        at += n;
    }
    return true;
}

// The game's own <fakelib>/libSceAmpr.sprx (check.ships_emulator), in its spelling.
const tree::Node* shipped_emulator(const tree::Source& game, const Check& check) {
    const tree::Node* dir = child_dir(game.root(), check.fakelib.c_str());
    const tree::Node* sprx = dir ? tree::find_child_icase(*dir, kFileName) : nullptr;
    return sprx && !sprx->is_directory ? sprx : nullptr;
}

// Whether the game's own libSceAmpr.sprx is `emulator`.
Result<bool> ships_this(const tree::Source& game, const Check& check, const RandomAccess& emulator) {
    const tree::Node* sprx = shipped_emulator(game, check);
    if (!sprx) return false;
    ALEMBIC_ASSIGN(auto file, game.open(*sprx));
    return same_content(*file, emulator);
}

bool has_root_file(const tree::Node& root, const char* name) {
    const tree::Node* n = tree::find_child_icase(root, name);
    return n && !n->is_directory;
}

// ampr_emu.index for `game` as it will look with the emulator in place.
Result<std::vector<std::uint8_t>> index_with_emulator(const tree::Source& game, const Check& check,
                                                       const RandomAccess& emulator) {
    ALEMBIC_ASSIGN(auto with, add(game, check, std::make_shared<Borrowed>(emulator), game.root().mtime));
    const tree::Node* node = tree::find_child_icase(with->root(), "ampr_emu.index");
    if (!node || node->is_directory) return make_error(Errc::invalid_argument, "the game has no files to index");
    ALEMBIC_ASSIGN(auto file, with->open(*node));
    std::vector<std::uint8_t> data(static_cast<std::size_t>(node->size));
    ALEMBIC_TRY(file->read_at(0, MutableBytes(data.data(), data.size())));
    return data;
}

} // namespace

namespace {

Status refuse_ps4(const tree::Source& game) {
    auto root = ffpfsc::resolve_game_root(game.root());
    if (root.ok() && ffpfsc::is_ps4_game(game, **root))
        return make_error(Errc::invalid_argument, "this is a PS4 game: PS4 games do not use APR and need no emulator");
    return {};
}

} // namespace

Result<AttachResult> attach_to_folder(const std::string& folder, const RandomAccess& emulator, bool replace,
                                      const ProgressFn& progress) {
    ALEMBIC_ASSIGN(auto game, tree::open_folder(folder));
    ALEMBIC_TRY(refuse_ps4(*game));
    AttachResult r;
    ALEMBIC_ASSIGN(r.check, check(*game, progress));
    r.folder = folder;
    std::string rel = r.check.fakelib + "/" + kFileName;
    if (r.check.ships_emulator) {
        const std::string own = r.check.fakelib + "/" + shipped_emulator(*game, r.check)->name;
        ALEMBIC_ASSIGN(bool same, ships_this(*game, r.check, emulator));
        if (!replace || same) {
            r.already_there = true;
            r.notes.push_back(same ? "the game already has this emulator in " + own : "the game already has " + own);
            return r;
        }
        if (progress && !progress({"Writing the emulator", 0, 0})) return make_error(Errc::cancelled, "cancelled");
        ALEMBIC_TRY(write_copy(emulator, folder + "/" + own, true));
        r.written.push_back(own);
        r.replaced = true;
        return r;
    }
    if (!r.check.imports_ampr) r.notes.push_back("eboot.bin does not name libSceAmpr; the emulator was added anyway");
    if (progress && !progress({"Writing the emulator", 0, 0})) return make_error(Errc::cancelled, "cancelled");
    if (!has_root_file(game->root(), "ampr_emu.index")) {
        ALEMBIC_ASSIGN(std::vector<std::uint8_t> index, index_with_emulator(*game, r.check, emulator));
        ALEMBIC_TRY(write_bytes(index, folder + "/ampr_emu.index"));
        r.written.push_back("ampr_emu.index");
    }
    ALEMBIC_TRY(write_copy(emulator, folder + "/" + rel));
    r.written.push_back(rel);
    return r;
}

Result<AttachResult> attach_backport(const tree::Source& game, const std::string& backports_root,
                                     const RandomAccess& emulator, bool replace, const ProgressFn& progress) {
    ALEMBIC_TRY(refuse_ps4(game));
    AttachResult r;
    ALEMBIC_ASSIGN(r.check, check(game, progress));
    if (r.check.ships_emulator) {
        ALEMBIC_ASSIGN(bool same, replace ? ships_this(game, r.check, emulator) : Result<bool>(false));
        if (!replace || same) {
            r.already_there = true;
            r.notes.push_back((same ? "the game already has this emulator in " : "the game already has ") +
                              r.check.fakelib + "/" + kFileName);
            return r;
        }
    }
    std::optional<std::string> title_id = ffpfsc::read_title_id(game, game.root());
    if (!title_id) return make_error(Errc::invalid_argument, "the game has no title ID in sce_sys/param.json or param.sfo");
    r.folder = backports_root + "/" + *title_id;
    if (!r.check.imports_ampr) r.notes.push_back("eboot.bin does not name libSceAmpr; the emulator was added anyway");
    if (progress && !progress({"Writing the emulator", 0, 0})) return make_error(Errc::cancelled, "cancelled");

    // An existing backport keeps its own fakelib; the emulator joins it.
    std::string target;
    bool fresh = true;
    for (const char* name : {"fakelib2", "fakelib"})
        if (target.empty() && is_directory(r.folder + "/" + name)) {
            target = name;
            fresh = false;
        }
    if (target.empty()) target = r.check.fakelib;
    std::string rel = target + "/" + kFileName;
    if (path_exists(r.folder + "/" + rel)) {
        bool same = false;
        { // closed before the copy replaces it: Windows can't rename over an open file
            ALEMBIC_ASSIGN(File existing, File::open(r.folder + "/" + rel, File::Mode::read));
            ALEMBIC_ASSIGN(same, same_content(existing, emulator));
        }
        if (!replace || same) {
            r.already_there = true;
            r.notes.push_back((same ? "the backport folder already has this emulator in " : "the backport folder already has ") + rel);
            return r;
        }
        ALEMBIC_TRY(write_copy(emulator, r.folder + "/" + rel, true));
        r.written.push_back(rel);
        r.replaced = true;
        return r;
    }
    if (!fresh) {
        r.notes.push_back("added to the existing backport folder's " + target + "/");
    } else if (r.check.has_fakelib) {
        const tree::Node* own = tree::find_child_icase(game.root(), r.check.fakelib);
        for (const tree::Node& f : own->children) {
            if (f.is_directory) {
                r.notes.push_back("skipped the folder " + r.check.fakelib + "/" + f.name);
                continue;
            }
            if (unicode::ascii_iequals(f.name, "libkernel.sprx") || unicode::ascii_iequals(f.name, kFileName) ||
                tree::is_os_junk(f.name))
                continue;
            ALEMBIC_ASSIGN(auto data, game.open(f));
            ALEMBIC_TRY(write_copy(*data, r.folder + "/" + target + "/" + f.name));
            r.written.push_back(target + "/" + f.name);
        }
    }
    if (!has_root_file(game.root(), "ampr_emu.index") && !path_exists(r.folder + "/ampr_emu.index")) {
        ALEMBIC_ASSIGN(std::vector<std::uint8_t> index, index_with_emulator(game, r.check, emulator));
        ALEMBIC_TRY(write_bytes(index, r.folder + "/ampr_emu.index"));
        r.written.push_back("ampr_emu.index");
    }
    ALEMBIC_TRY(write_copy(emulator, r.folder + "/" + rel));
    r.written.push_back(rel);
    r.replaced = r.check.ships_emulator; // laid over the game's own
    return r;
}

} // namespace alembic::ampr_emu
