// SPDX-License-Identifier: GPL-3.0-or-later
#include "alembic/convert.hpp"
#include "alembic/sha256.hpp"

#include "alembic/bytes.hpp"
#include "alembic/dds.hpp"
#include "alembic/self_extract.hpp"
#include "alembic/exfat_reader.hpp"
#include "alembic/fpkg_inner.hpp"
#include "alembic/fself.hpp"
#include "alembic/resume.hpp"
#include "alembic/pfs.hpp"
#include "alembic/ufs2.hpp"
#include "alembic/unicode.hpp"
#include "alembic/thread_pool.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace alembic::convert {

namespace {

// The input tree with extra files added (or replaced) under the game's
// sce_sys/ -- a running-game dump's param.json, icon and pics from
// /user/appmeta, which the mounted tree lacks (convert::Options::sce_sys_files).
class WithSceSysFiles final : public tree::Source {
public:
    using Files = std::vector<std::pair<std::string, std::shared_ptr<const RandomAccess>>>;
    WithSceSysFiles(const tree::Source& base, const std::string& game_rel, const Files& files, std::int64_t mtime,
                    std::vector<std::string>* added)
        : base_(base) {
        root_ = copy(base_.root());
        tree::Node* dir = &root_;
        for (std::size_t at = 0; dir && at < game_rel.size();) { // walk game_rel to the game root
            std::size_t slash = game_rel.find('/', at);
            if (slash == std::string::npos) slash = game_rel.size();
            dir = child_dir(dir, game_rel.substr(at, slash - at), mtime);
            at = slash + 1;
        }
        tree::Node* sce = dir ? child_dir(dir, "sce_sys", mtime) : nullptr;
        if (!sce) return;
        for (const auto& [name, content] : files) {
            if (!content) continue;
            std::erase_if(sce->children, [&](const tree::Node& n) { return !n.is_directory && unicode::ascii_iequals(n.name, name); });
            tree::Node f;
            f.name = name;
            f.mtime = mtime;
            if (auto sz = content->size(); sz.ok()) f.size = *sz;
            f.id = kOverlayBase + overlays_.size();
            overlays_.push_back(content);
            sce->children.push_back(std::move(f));
            if (added) added->push_back((game_rel.empty() ? "" : game_rel + "/") + "sce_sys/" + name);
        }
    }
    const tree::Node& root() const override { return root_; }
    const std::string& label() const override { return base_.label(); }
    bool concurrent_reads() const override {
        return base_.concurrent_reads() &&
               std::all_of(overlays_.begin(), overlays_.end(), [](const auto& f) { return f->concurrent_reads(); });
    }
    Result<std::shared_ptr<const RandomAccess>> open(const tree::Node& file) const override {
        if (file.is_directory) return make_error(Errc::invalid_argument, "not a file");
        if (file.id >= kOverlayBase) return overlays_[static_cast<std::size_t>(file.id - kOverlayBase)];
        if (file.id >= nodes_.size()) return make_error(Errc::invalid_argument, "not a file of this tree");
        return base_.open(*nodes_[static_cast<std::size_t>(file.id)]);
    }

private:
    static constexpr std::uint64_t kOverlayBase = std::uint64_t{1} << 48;
    tree::Node* child_dir(tree::Node* parent, const std::string& name, std::int64_t mtime) {
        for (tree::Node& c : parent->children)
            if (c.is_directory && unicode::ascii_iequals(c.name, name)) return &c;
        tree::Node d;
        d.name = name;
        d.is_directory = true;
        d.mtime = mtime;
        parent->children.push_back(std::move(d));
        return &parent->children.back();
    }
    tree::Node copy(const tree::Node& in) {
        tree::Node out;
        out.name = in.name;
        out.is_directory = in.is_directory;
        out.size = in.size;
        out.mtime = in.mtime;
        if (in.is_directory) {
            out.children.reserve(in.children.size());
            for (const tree::Node& c : in.children) out.children.push_back(copy(c));
        } else {
            nodes_.push_back(&in);
            out.id = nodes_.size() - 1;
        }
        return out;
    }
    const tree::Source& base_;
    tree::Node root_;
    std::vector<const tree::Node*> nodes_;
    std::vector<std::shared_ptr<const RandomAccess>> overlays_;
};

constexpr std::uint64_t kPfsMagic = 20130315;

bool ends_with_icase(const std::string& s, const char* suffix) {
    std::size_t n = std::strlen(suffix);
    return s.size() >= n && unicode::ascii_iequals(std::string_view(s).substr(s.size() - n), suffix);
}

std::string stem(const std::string& path) {
    std::string base = base_name(path);
    std::size_t dot = base.rfind('.');
    return dot == std::string::npos || dot == 0 ? base : base.substr(0, dot);
}

Error unsupported(Format from, Format to, const std::string& hint = "") {
    std::string message = std::string("converting ") + name(from) + " to " + name(to) + " is not supported";
    return make_error(Errc::unsupported, hint.empty() ? message : message + "; " + hint);
}

Status copy_image(const RandomAccess& image, const std::string& output, bool overwrite, const ProgressFn& progress,
                  resume::Session* session) {
    ALEMBIC_ASSIGN(std::uint64_t length, image.size());
    ALEMBIC_ASSIGN(std::uint64_t start, resume::sequential_start(session, length));
    ALEMBIC_ASSIGN(AtomicOutput out, session ? AtomicOutput::create_partial(output, session->partial_path, session->from.has_value(), overwrite)
                                             : AtomicOutput::create(output, overwrite));
    if (session) ALEMBIC_TRY(out.file().truncate(start)); // drop what came after the checkpoint
    resume::CheckpointSink sink(out.file(), start, length, session);
    std::vector<std::uint8_t> buffer(1 << 20);
    for (std::uint64_t done = start; done < length;) {
        auto n = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), length - done));
        Status s = image.read_at(done, MutableBytes(buffer.data(), n));
        if (s.ok()) s = sink.write(Bytes(buffer.data(), n));
        done += n;
        if (s.ok() && progress && !progress({"Copying image", done, length})) s = make_error(Errc::cancelled, "cancelled");
        if (!s.ok()) {
            (void)sink.save_now(); // a pause loses nothing already written
            return s;
        }
    }
    return out.commit();
}

} // namespace

namespace {

OutputProvider& out_provider(); // below

// A stream into a provided output (an FTP upload), copying a whole source.
Status stream_copy(const RandomAccess& source, OutputStream& out, const char* stage, const ProgressFn& progress) {
    ALEMBIC_ASSIGN(std::uint64_t length, source.size());
    std::vector<std::uint8_t> buffer(4 << 20);
    for (std::uint64_t done = 0; done < length;) {
        auto n = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), length - done));
        ALEMBIC_TRY(source.read_at(done, MutableBytes(buffer.data(), n)));
        ALEMBIC_TRY(out.write(Bytes(buffer.data(), n)));
        done += n;
        if (progress && !progress({stage, done, length})) return make_error(Errc::cancelled, "cancelled");
    }
    return {};
}

// A tree as a folder on a provided output: folders first made, files streamed.
Status upload_tree(const tree::Source& source, const tree::Node& dir, const std::string& target, bool overwrite,
                   std::uint64_t& done, std::uint64_t total, const ProgressFn& progress) {
    ALEMBIC_TRY(out_provider().make_directory(target));
    std::vector<std::uint8_t> buffer(4 << 20);
    for (const tree::Node& child : dir.children) {
        if (tree::is_os_junk(child.name)) continue;
        std::string path = target + "/" + child.name;
        if (child.is_directory) {
            ALEMBIC_TRY(upload_tree(source, child, path, overwrite, done, total, progress));
            continue;
        }
        ALEMBIC_ASSIGN(std::shared_ptr<const RandomAccess> in, source.open(child));
        ALEMBIC_ASSIGN(std::unique_ptr<OutputStream> out, out_provider().create(path, overwrite));
        for (std::uint64_t at = 0; at < child.size;) {
            auto n = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), child.size - at));
            ALEMBIC_TRY(in->read_at(at, MutableBytes(buffer.data(), n)));
            ALEMBIC_TRY(out->write(Bytes(buffer.data(), n)));
            at += n;
            done += n;
            if (progress && !progress({"Uploading", done, total})) return make_error(Errc::cancelled, "cancelled");
        }
        ALEMBIC_TRY(out->commit());
    }
    return {};
}

// A planned image (exFAT, UFS2 or PFS builder) streamed into a provided output.
template <class Builder>
Status upload_image(const Builder& builder, const std::string& output, bool overwrite, const ProgressFn& progress) {
    ALEMBIC_ASSIGN(std::unique_ptr<OutputStream> out, out_provider().create(output, overwrite));
    ALEMBIC_TRY(builder.write(*out, progress));
    return out->commit();
}

} // namespace

const char* name(Format format) {
    switch (format) {
    case Format::folder: return "folder";
    case Format::exfat: return "exFAT";
    case Format::ffpfsc: return "FFPFSC";
    case Format::fpkg: return "FPKG";
    case Format::ffpkg: return "FFPKG (UFS2)";
    case Format::ffpfs: return "FFPFS (PFS)";
    }
    return "?";
}

std::optional<Format> parse_format(const std::string& text) {
    if (unicode::ascii_iequals(text, "folder") || unicode::ascii_iequals(text, "dir")) return Format::folder;
    if (unicode::ascii_iequals(text, "exfat")) return Format::exfat;
    if (unicode::ascii_iequals(text, "ffpfsc")) return Format::ffpfsc;
    if (unicode::ascii_iequals(text, "fpkg") || unicode::ascii_iequals(text, "pkg")) return Format::fpkg;
    if (unicode::ascii_iequals(text, "ffpkg") || unicode::ascii_iequals(text, "ufs2")) return Format::ffpkg;
    if (unicode::ascii_iequals(text, "ffpfs") || unicode::ascii_iequals(text, "pfs")) return Format::ffpfs;
    return std::nullopt;
}

std::optional<Format> guess_output_format(const std::string& path) {
    if (!path.empty() && path.back() == '/') return Format::folder;
    if (ends_with_icase(path, ".exfat") || ends_with_icase(path, ".img")) return Format::exfat;
    if (ends_with_icase(path, ".ffpfsc")) return Format::ffpfsc;
    if (ends_with_icase(path, ".ffpkg")) return Format::ffpkg;
    if (ends_with_icase(path, ".ffpfs")) return Format::ffpfs;
    if (ends_with_icase(path, ".pkg")) return Format::fpkg;
    if (is_directory(path)) return Format::folder;
    return std::nullopt;
}

namespace {

FileProvider& provider() {
    static FileProvider p;
    return p;
}

// A file input: one the provider has for this path, else the file on disk.
Result<std::shared_ptr<const RandomAccess>> open_input_file(const std::string& path) {
    if (provider())
        if (std::shared_ptr<const RandomAccess> f = provider()(path)) return f;
    ALEMBIC_ASSIGN(File file, File::open(path, File::Mode::read));
    return std::shared_ptr<const RandomAccess>(std::make_shared<File>(std::move(file)));
}

} // namespace

std::function<bool(const std::string&)>& provider_handles() {
    static std::function<bool(const std::string&)> h;
    return h;
}

void set_file_provider(FileProvider p, std::function<bool(const std::string&)> handles) {
    provider() = std::move(p);
    provider_handles() = std::move(handles);
}

namespace {
OutputProvider& out_provider() {
    static OutputProvider p;
    return p;
}
} // namespace

void set_output_provider(OutputProvider p) { out_provider() = std::move(p); }
bool is_output_provided(const std::string& path) { return out_provider().handles && out_provider().handles(path); }
bool output_exists(const std::string& path) {
    if (is_output_provided(path)) return out_provider().exists && out_provider().exists(path);
    return path_exists(path);
}

bool is_provided(const std::string& path) {
    if (provider_handles()) return provider_handles()(path);
    return provider() && provider()(path) != nullptr;
}

bool is_update_package(const std::string& path) {
    if (!is_provided(path) && !is_regular_file(path)) return false;
    auto opened = open_input_file(path);
    if (!opened.ok()) return false;
    std::uint8_t magic[4] = {};
    auto size = (*opened)->size();
    return size.ok() && *size >= 4 && (*opened)->read_at(0, MutableBytes(magic, 4)).ok() &&
           std::memcmp(magic, "\x7F" "LIH", 4) == 0;
}

Result<std::vector<std::uint8_t>> update_package_entry(const std::string& path, const std::string& name, std::size_t max) {
    ALEMBIC_ASSIGN(std::shared_ptr<const RandomAccess> file, open_input_file(path));
    ALEMBIC_ASSIGN(fpkg::Package package, fpkg::read_package(*file));
    if (package.kind != fpkg::Kind::patch_debug) return make_error(Errc::invalid_argument, "not an update package: " + path);
    for (const fpkg::CntEntry& e : package.entries)
        if (e.name == name) {
            if (e.encrypted()) return make_error(Errc::unsupported, name + " is encrypted in the update package");
            if (e.data_size > max) return make_error(Errc::too_large, name + " is too large");
            return fpkg::read_entry_raw(*file, package, e);
        }
    return make_error(Errc::invalid_data, "the update package has no " + name);
}

Result<Format> detect(const std::string& path) {
    const bool provided = is_provided(path);
    if (!provided && is_directory(path)) return Format::folder;
    if (!provided && !is_regular_file(path)) return make_error(Errc::invalid_argument, "no such file or folder: " + path);
    ALEMBIC_ASSIGN(std::shared_ptr<const RandomAccess> opened, open_input_file(path));
    const RandomAccess& file = *opened;
    ALEMBIC_ASSIGN(std::uint64_t size, file.size());
    std::uint8_t head[512] = {};
    ALEMBIC_TRY(file.read_at(0, MutableBytes(head, static_cast<std::size_t>(std::min<std::uint64_t>(size, sizeof head)))));
    if (size >= 4 && (std::memcmp(head, "\x7F" "CNT", 4) == 0 || std::memcmp(head, "\x7F" "FIH", 4) == 0 ||
                      std::memcmp(head, "\x7F" "LIH", 4) == 0))
        return Format::fpkg;
    // Both are PFS: an FFPFSC holds one compressed image, an .ffpfs the game.
    if (size >= 0x10 && get_u64(head) == 2 && get_u64(head + 8) == kPfsMagic)
        return ffpfsc::inspect(file).ok() ? Format::ffpfsc : Format::ffpfs;
    if (exfat::looks_like_exfat(file)) return Format::exfat;
    if (ufs2::looks_like_ufs2(file)) return Format::ffpkg;
    return make_error(Errc::unsupported, "unrecognised input (not a folder, exFAT, UFS2, PFS, FFPFSC or FPKG): " + path);
}

Result<Input> open(const std::string& path, const std::string& passcode, std::shared_ptr<const std::atomic<bool>> closing) {
    Input input;
    input.path = path;
    ALEMBIC_ASSIGN(input.format, detect(path));
    switch (input.format) {
    case Format::folder: {
        ALEMBIC_ASSIGN(input.tree, tree::open_folder(path, std::move(closing)));
        return input;
    }
    case Format::exfat: {
        ALEMBIC_ASSIGN(input.image, open_input_file(path));
        ALEMBIC_ASSIGN(input.tree, exfat::open_image(input.image, base_name(path)));
        return input;
    }
    case Format::ffpfsc: {
        ALEMBIC_ASSIGN(std::shared_ptr<const RandomAccess> file, open_input_file(path));
        ALEMBIC_ASSIGN(ffpfsc::Payload payload, ffpfsc::open_payload(std::move(file)));
        input.ffpfsc = payload.info;
        input.image = payload.image;
        if (exfat::looks_like_exfat(*input.image)) {
            ALEMBIC_ASSIGN(input.tree, exfat::open_image(input.image, stem(payload.info.inner_file_name)));
        } else if (ufs2::looks_like_ufs2(*input.image)) {
            input.image_is_ufs2 = true;
            ALEMBIC_ASSIGN(input.tree, ufs2::open_image(input.image, stem(payload.info.inner_file_name)));
        } else if (pfs::looks_like_pfs(*input.image)) {
            input.image_is_pfs = true;
            ALEMBIC_ASSIGN(input.tree, pfs::open_image(input.image, stem(payload.info.inner_file_name)));
        } else {
            return make_error(Errc::unsupported, "the FFPFSC payload '" + payload.info.inner_file_name +
                                                     "' is not an exFAT, UFS2 or PFS image");
        }
        return input;
    }
    case Format::ffpkg: {
        ALEMBIC_ASSIGN(input.image, open_input_file(path));
        input.image_is_ufs2 = true;
        ALEMBIC_ASSIGN(input.tree, ufs2::open_image(input.image, stem(path)));
        return input;
    }
    case Format::ffpfs: {
        ALEMBIC_ASSIGN(input.image, open_input_file(path));
        input.image_is_pfs = true;
        ALEMBIC_ASSIGN(input.tree, pfs::open_image(input.image, stem(path)));
        return input;
    }
    case Format::fpkg: {
        ALEMBIC_ASSIGN(std::shared_ptr<const RandomAccess> file, open_input_file(path));
        ALEMBIC_ASSIGN(input.tree, fpkg::open_tree(std::move(file), stem(path), passcode));
        return input;
    }
    }
    return make_error(Errc::unsupported, "unknown format");
}

Result<Report> run(const std::string& input_path, const std::string& output, Format to, const Options& options,
                   const ProgressFn& progress) {
    ALEMBIC_ASSIGN(std::string in_full, absolute_path(input_path));
    ALEMBIC_ASSIGN(std::string out_full, absolute_path(output));
    if (in_full == out_full) return make_error(Errc::invalid_argument, "the output must differ from the input");

    const bool remote_out = is_output_provided(output);
    if (remote_out && (to == Format::ffpfsc || to == Format::fpkg))
        return make_error(Errc::unsupported, std::string(to == Format::ffpfsc ? "FFPFSC" : "PKG") +
                                                 " output cannot be written straight to an FTP server (the writer goes "
                                                 "back to earlier parts of the file); save it on the console, then copy it there");
    if (to != Format::folder && !options.overwrite && output_exists(output))
        return make_error(Errc::invalid_argument, "the output file already exists: " + output);

    ALEMBIC_ASSIGN(Input input, open(input_path, options.passcode, options.input_closing));
    Report report;
    report.from = input.format;
    report.to = to;
    const tree::Source* tree_ptr = input.tree.get();
    // An update merged into the game first: everything below sees one game
    // at the update's version. Packs are unpacked (the update's files replace
    // files inside them); packing below makes them again.
    std::optional<Input> update_input;
    std::unique_ptr<tree::Source> base_for_update, update_unpacked;
    std::optional<game_update::Merged> merged;
    bool unpacked_for_update = false;
    if (!options.update.empty()) {
        ALEMBIC_ASSIGN(std::string upd_full, absolute_path(options.update));
        if (upd_full == in_full) return make_error(Errc::invalid_argument, "the update must differ from the game");
        if (upd_full == out_full) return make_error(Errc::invalid_argument, "the output must differ from the update");
        ALEMBIC_ASSIGN(Input u, open(options.update, options.passcode));
        update_input = std::move(u);
        auto unpack_any = [](const tree::Source& t, std::unique_ptr<tree::Source>& keep) -> Result<const tree::Source*> {
            if (zstdpack::is_packed(t.root())) {
                ALEMBIC_ASSIGN(keep, zstdpack::unpack(t));
            } else if (lz4pack::is_packed(t.root())) {
                ALEMBIC_ASSIGN(keep, lz4pack::unpack(t));
            } else {
                return &t;
            }
            return keep.get();
        };
        ALEMBIC_ASSIGN(const tree::Source* b, unpack_any(*tree_ptr, base_for_update));
        ALEMBIC_ASSIGN(const tree::Source* up, unpack_any(*update_input->tree, update_unpacked));
        unpacked_for_update = base_for_update != nullptr;
        ALEMBIC_ASSIGN(game_update::Merged mg, game_update::merge(*b, *up));
        merged = std::move(mg);
        tree_ptr = merged->tree.get();
        UpdateReport u_report;
        u_report.base_version = merged->base_version;
        u_report.update_version = merged->update_version;
        u_report.replaced = merged->replaced;
        u_report.added = merged->added;
        u_report.left_out = merged->left_out;
        u_report.kept_base = merged->kept_base;
        report.update = std::move(u_report);
        report.warnings.insert(report.warnings.end(), merged->warnings.begin(), merged->warnings.end());
    }
    std::unique_ptr<lz4pack::PackedTree> packed;
    std::unique_ptr<tree::Source> unpacked;
    std::unique_ptr<zstdpack::PackedTree> zstd_packed;
    std::unique_ptr<tree::Source> zstd_unpacked, lz4_for_zstd;
    // Packing with checkpoints: pass 1 saves its own (format kLz4Format);
    // afterwards the output writer's carry the LZ4 keys too, so a run can
    // replay pass 1 from its side file and continue the output.
    resume::Session packed_session;
    std::int64_t lz4_stamp = 0;
    std::uint64_t lz4_chunks = 0;
    auto add_lz4_keys = [&](resume::State& st, bool done) {
        st["lz4_timestamp"] = static_cast<std::uint64_t>(lz4_stamp);
        st["lz4_chunks"] = lz4_chunks;
        st["lz4_done"] = done ? 1 : 0;
    };
    if (options.lz4 && options.lz4_unpack)
        return make_error(Errc::invalid_argument, "choose either LZ4 packing or unpacking");
    if (options.zstd && (options.lz4 || options.lz4_unpack))
        return make_error(Errc::invalid_argument, "choose either zstd or LZ4 packs");
    if (options.zstd && options.zstd_unpack)
        return make_error(Errc::invalid_argument, "choose either zstd packing or unpacking");
    if (options.zstd && to == Format::fpkg)
        return make_error(Errc::unsupported, "zstd packs go into a folder or an image, not a package");
    // A PS4 game: FPKG output is a PS4 package; LZ4 packs and the AMPR
    // emulator are for PS5 games.
    auto game_root = ffpfsc::resolve_game_root(tree_ptr->root());
    const bool ps4 = game_root.ok() && ffpfsc::is_ps4_game(*tree_ptr, **game_root);
    if (ps4 && options.lz4)
        return make_error(Errc::unsupported, "LZ4 asset packs are for PS5 games; this is a PS4 game");
    if (ps4 && options.zstd)
        return make_error(Errc::unsupported, "zstd asset packs are for PS5 games; this is a PS4 game");
    // A clean package (issue #7): installed, the game has the console's APR,
    // so the AMPR emulator and the packs only it reads are left out. LZ4
    // packing into a package keeps them (the packs need their runtime).
    const bool clean = to == Format::fpkg && !ps4 && !options.keep_ampr_emulator && !options.lz4;
    // A running game's encrypted executables turned into plain ELFs, first and
    // on the raw folder source (only its files have the real paths the console
    // decryptor maps). They come out fake-signed or plain
    // (decrypt_self_signing); fake-signing below leaves plain ones alone.
    std::unique_ptr<tree::Source> decrypted_tree;
    if (options.decrypt_self && !ps4) {
        if (progress && !progress({"Decrypting executables", 0, 0})) return make_error(Errc::cancelled, "cancelled");
        ALEMBIC_ASSIGN(self_extract::Decrypted d, self_extract::decrypt_executables(*tree_ptr, options.decrypt_self, options.decrypt_self_signing, progress));
        for (const auto& [path, why] : d.skipped) {
            // right.sprx never decrypts this way and does not need to: games
            // start with it retail-encrypted (console-tested), so no warning.
            if (unicode::ascii_iequals(path, "sce_sys/about/right.sprx")) continue;
            report.warnings.push_back("cannot decrypt " + path + " (" + why + "); it is left as it is");
        }
        if (d.tree) {
            decrypted_tree = std::move(d.tree);
            tree_ptr = decrypted_tree.get();
            report.decrypted_self = std::move(d.paths);
        }
    }
    // Smaller home-screen pictures, first: what follows sees their new sizes.
    std::unique_ptr<tree::Source> bc1_tree;
    if (options.bc1_pictures && !ps4) {
        ALEMBIC_ASSIGN(dds::Smaller sm, dds::smaller_pictures(*tree_ptr, progress, options.ffpfsc.compression.threads));
        for (const auto& [path, why] : sm.skipped) report.warnings.push_back("cannot make " + path + " BC1 (" + why + "); it is left as it is");
        if (sm.tree) {
            bc1_tree = std::move(sm.tree);
            tree_ptr = bc1_tree.get();
            report.bc1_pictures = std::move(sm.paths);
            report.bc1_saved = sm.saved;
        }
    }
    // Unsigned executables served fake-signed, before anything sizes the tree
    // (packers and image writers list the SELF sizes in ampr_emu.index).
    std::unique_ptr<tree::Source> signed_tree;
    if (options.fake_sign && to != Format::fpkg && !ps4) {
        if (progress && !progress({"Checking executables", 0, 0})) return make_error(Errc::cancelled, "cancelled");
        const bool keep_dump_plain = options.decrypt_self_signing == self_extract::Signing::plain;
        ALEMBIC_ASSIGN(fself::Signed s, fself::sign(*tree_ptr, keep_dump_plain ? report.decrypted_self : std::vector<std::string>{}));
        for (const auto& [path, why] : s.refused)
            report.warnings.push_back("cannot fake-sign " + path + " (" + why + "); it is left as it is");
        if (s.tree) {
            signed_tree = std::move(s.tree);
            tree_ptr = signed_tree.get();
            report.fake_signed = std::move(s.signed_paths);
            report.fake_sign_index_records = s.index_records_resized;
        }
    }
    // zstd packs are decoded to be unpacked or packed again (zstd or LZ4).
    if ((options.zstd_unpack || options.zstd || options.lz4 || clean) && zstdpack::is_packed(tree_ptr->root())) {
        ALEMBIC_ASSIGN(zstd_unpacked, zstdpack::unpack(*tree_ptr));
        tree_ptr = zstd_unpacked.get();
    } else if (options.zstd_unpack && !unpacked_for_update) {
        return make_error(Errc::invalid_argument, "the input has no zstd packs (no ampr_zstd.index)");
    }
    if (options.zstd) {
        zstdpack::PackOptions pack = *options.zstd;
        // An LZ4-packed input is unpacked and chosen afresh, like any other
        // (ps5-dump-forge since v0.5.3).
        if (lz4pack::is_packed(tree_ptr->root())) {
            ALEMBIC_ASSIGN(lz4_for_zstd, lz4pack::unpack(*tree_ptr));
            tree_ptr = lz4_for_zstd.get();
        }
        ALEMBIC_ASSIGN(zstd_packed, zstdpack::pack(*tree_ptr, pack, progress));
        report.zstd = zstd_packed->stats();
        tree_ptr = zstd_packed.get();
    } else if (options.lz4_unpack) {
        if (lz4pack::is_packed(tree_ptr->root())) {
            ALEMBIC_ASSIGN(unpacked, lz4pack::unpack(*tree_ptr));
            tree_ptr = unpacked.get();
        } else if (!unpacked_for_update) {
            return make_error(Errc::invalid_argument, "the input has no LZ4 packs (no ampr_assets.index)");
        }
    } else if (clean && lz4pack::is_packed(tree_ptr->root())) {
        ALEMBIC_ASSIGN(unpacked, lz4pack::unpack(*tree_ptr));
        tree_ptr = unpacked.get();
    } else if (options.lz4) {
        lz4pack::PackOptions pack = *options.lz4;
        if (resume::Session* s = options.resume) {
            std::string base = s->partial_path;
            if (base.empty()) {
                base = output;
                while (base.size() > 1 && base.back() == '/') base.pop_back();
                base += resume::kPartialSuffix;
            }
            std::optional<resume::State> from = s->from;
            if (from && resume::get(*from, "lz4_timestamp") == ~std::uint64_t{0}) from.reset();
            bool done = false;
            if (from) {
                lz4_stamp = static_cast<std::int64_t>(resume::get(*from, "lz4_timestamp"));
                lz4_chunks = resume::get(*from, "lz4_chunks");
                done = resume::get(*from, "lz4_done") == 1;
            } else {
                lz4_stamp = pack.timestamp.value_or(static_cast<std::int64_t>(std::time(nullptr)));
            }
            pack.timestamp = lz4_stamp;
            lz4pack::PackCheckpoints cp;
            cp.sidecar_path = base + ".lz4";
            cp.resume_chunks = lz4_chunks;
            cp.interval = s->interval;
            cp.save = [s, &lz4_chunks, &add_lz4_keys](std::uint64_t chunks, bool finished) -> Status {
                lz4_chunks = chunks;
                resume::State st;
                st["format"] = resume::kLz4Format;
                add_lz4_keys(st, finished);
                return s->save ? s->save(st) : Status{};
            };
            pack.checkpoints = std::move(cp);
            packed_session.partial_path = s->partial_path;
            packed_session.interval = s->interval;
            if (from && done && resume::get(*from, "format") != resume::kLz4Format) {
                resume::State w = *from;
                for (const char* k : {"lz4_timestamp", "lz4_chunks", "lz4_done"}) w.erase(k);
                packed_session.from = std::move(w);
            }
            packed_session.save = [s, &add_lz4_keys](const resume::State& w) -> Status {
                resume::State st = w;
                add_lz4_keys(st, true);
                return s->save ? s->save(st) : Status{};
            };
        }
        ALEMBIC_ASSIGN(packed, lz4pack::pack(*tree_ptr, pack, progress));
        report.lz4 = packed->stats();
        report.lz4_config_toml = lz4pack::to_toml(packed->config());
        report.lz4_forced_loose = packed->forced_loose_patterns();
        tree_ptr = packed.get();
    }
    // Then the emulator itself (and its index) goes, when the input has one.
    std::unique_ptr<tree::Source> stripped;
    if (clean) {
        ALEMBIC_ASSIGN(ampr_emu::StripResult s, ampr_emu::strip(*tree_ptr));
        if (s.tree) {
            stripped = std::move(s.tree);
            tree_ptr = stripped.get();
            report.ampr_removed = std::move(s.removed);
        }
    }
    // What an Unreal game writes at run time into its Saved/ folders stays out
    // of a PS5 package (Report::runtime_removed): installed, the game hung at
    // its splash screen deleting such files (NOTES 2026-12-03). config/ goes
    // whole (a partial one makes the engine "upgrade" it, deleting the rest),
    // with the logs, crash reports and the like; anything else there stays,
    // named in a warning (Saved/Paks or PersistentDownloadDir may hold content).
    std::unique_ptr<tree::Source> without_saved;
    if (to == Format::fpkg && !ps4) {
        // "<project>/saved", where a sibling content/ folder says it is an Unreal project.
        const tree::Node& root = tree_ptr->root();
        auto unreal_saved = [&](const std::string& dir) {
            const auto slash = dir.find('/');
            if (slash == std::string::npos || dir.find('/', slash + 1) != std::string::npos) return false;
            if (!unicode::ascii_iequals(dir.substr(slash + 1), "saved")) return false;
            const tree::Node* project = tree::find_child_icase(root, dir.substr(0, slash));
            const tree::Node* content = project ? tree::find_child_icase(*project, "content") : nullptr;
            return content && content->is_directory;
        };
        static const char* const kRuntimeFolders[] = {"config",    "logs",        "crashes",   "imgui",    "profiling",
                                                      "screenshots", "autosaves", "savegames", "crashreportclient"};
        std::vector<std::string> kept;
        auto drop = [&](const std::string& path, const tree::Node& node) {
            const auto last = path.rfind('/');
            if (last == std::string::npos || !unreal_saved(path.substr(0, last))) return false;
            if (!node.is_directory) {
                const bool log = node.name.size() > 4 && unicode::ascii_iequals(node.name.substr(node.name.size() - 4), ".log");
                if (!log) kept.push_back(path);
                return log;
            }
            for (const char* f : kRuntimeFolders)
                if (unicode::ascii_iequals(node.name, f)) return true;
            kept.push_back(path + "/");
            return false;
        };
        without_saved = tree::without(*tree_ptr, drop, &report.runtime_removed);
        if (without_saved) {
            tree_ptr = without_saved.get();
            report.warnings.push_back("left out " + std::to_string(report.runtime_removed.size()) +
                                      " files an Unreal game wrote at run time (in its saved/ folders: config, logs, "
                                      "crash reports and the like); installed, the game would hang at its splash "
                                      "screen deleting them");
        }
        if (!kept.empty()) {
            std::string list;
            for (std::size_t i = 0; i < kept.size() && i < 8; ++i) list += (i ? ", " : "") + kept[i];
            if (kept.size() > 8) list += ", …";
            report.warnings.push_back("kept what an Unreal game's saved/ folder holds besides its run-time files: " + list +
                                      "; if the installed game hangs at its splash screen, these may be why");
        }
    }
    // A PS4 game in an image or folder needs a param.json next to its
    // param.sfo to start through ShadowMount+ (a package keeps only the SFO).
    std::unique_ptr<tree::Source> with_json;
    if (ps4 && to != Format::fpkg) {
        ALEMBIC_ASSIGN(with_json, ffpfsc::with_ps4_param_json(*tree_ptr));
        if (with_json) tree_ptr = with_json.get();
    }
    // The AMPR emulator: not for packages (installed, they have the console's
    // APR) nor when packing (the packer adds its runtime).
    std::unique_ptr<tree::Source> with_emulator;
    if (to != Format::fpkg && !packed && !zstd_packed && !ps4) {
        if (progress && !progress({"Checking eboot.bin", 0, 0})) return make_error(Errc::cancelled, "cancelled");
        // A stage without a byte count: its bytes are not the conversion's.
        ProgressFn stage_only = [&](const ProgressEvent& e) { return !progress || progress({e.stage, 0, 0}); };
        ALEMBIC_ASSIGN(ampr_emu::Check check, ampr_emu::check(*tree_ptr, stage_only));
        report.ampr_needed = check.needed();
        bool add = options.ampr_emulator && (check.needed() || (options.ampr_emulator_always && !check.ships_emulator));
        if (add) {
            ALEMBIC_ASSIGN(with_emulator, ampr_emu::add(*tree_ptr, check, options.ampr_emulator, tree_ptr->root().mtime));
            tree_ptr = with_emulator.get();
            report.ampr_emulator_added = true;
            report.ampr_emulator_path = check.fakelib + "/" + ampr_emu::kFileName;
        } else if (check.needed()) {
            report.warnings.push_back("eboot.bin uses the console's APR (libSceAmpr) and the game ships no ampr_emu: "
                                      "it will likely not start from an image or folder (add the emulator)");
        }
    }
    // Extra sce_sys files (a running-game dump's metadata from /user/appmeta).
    std::unique_ptr<tree::Source> with_meta;
    if (!options.sce_sys_files.empty()) {
        std::string game_rel;
        if (auto gr = ffpfsc::resolve_game_root(tree_ptr->root(), &game_rel); gr.ok()) {
            with_meta = std::make_unique<WithSceSysFiles>(*tree_ptr, game_rel, options.sce_sys_files,
                                                          tree_ptr->root().mtime, &report.sce_sys_added);
            tree_ptr = with_meta.get();
        }
    }
    const tree::Source& tree = *tree_ptr;
    report.title_id = ffpfsc::read_title_id(tree, tree.root()).value_or("");
    // A transformed tree no longer matches the input image byte for byte.
    bool transformed = tree_ptr != input.tree.get();
    bool rebuild = options.rebuild || transformed;
    const char* pack_text = packed          ? "LZ4-packed and "
                            : zstd_packed   ? "zstd-packed and "
                            : unpacked      ? "LZ4-unpacked and "
                            : zstd_unpacked ? "zstd-unpacked and "
                                            : "";
    std::string prefix_text = std::string(merged ? "merged the update and " : "") +
                              (decrypted_tree ? "decrypted the executables and " : "") +
                              (bc1_tree ? "made the home-screen pictures BC1 and " : "") +
                              (signed_tree ? "fake-signed the executables and " : "") + pack_text +
                              (with_emulator ? "added the AMPR emulator and " : "") +
                              (stripped ? "left out the AMPR emulator and " : "");
    const char* prefix = prefix_text.c_str();
    resume::Session* session = packed ? (options.resume ? &packed_session : nullptr) : options.resume;
    if (remote_out) session = nullptr; // an upload starts over when stopped
    if (zstd_packed) session = nullptr; // zstd pass 1 keeps no checkpoints yet
    report.resumable = session != nullptr;

    switch (to) {
    case Format::folder: {
        if (input.format == Format::folder && !transformed) return unsupported(input.format, to, "copy the folder instead");
        if (remote_out) {
            std::string target = output;
            while (target.size() > 1 && target.back() == '/') target.pop_back();
            std::uint64_t done = 0, total = tree::totals(tree.root()).bytes;
            ALEMBIC_TRY(upload_tree(tree, tree.root(), target, options.overwrite, done, total, progress));
            report.method = std::string(prefix) + "uploaded the file tree";
            return report;
        }
        ALEMBIC_TRY(tree::extract(tree, tree.root(), output, options.overwrite, progress, session));
        report.method = std::string(prefix) + "extracted the file tree";
        return report;
    }
    case Format::exfat: {
        if (input.format == Format::exfat && !rebuild)
            return unsupported(input.format, to, "pass --rebuild to re-lay out the image");
        if (remote_out) {
            if (input.image && !input.image_is_ufs2 && !input.image_is_pfs && !rebuild) {
                ALEMBIC_ASSIGN(std::unique_ptr<OutputStream> out, out_provider().create(output, options.overwrite));
                ALEMBIC_TRY(stream_copy(*input.image, *out, "Copying image", progress));
                ALEMBIC_TRY(out->commit());
                report.method = "unwrapped the exFAT image unchanged";
                return report;
            }
            ALEMBIC_ASSIGN(exfat::ImageBuilder builder, exfat::ImageBuilder::from_source(tree, tree.root(), options.exfat));
            ALEMBIC_TRY(upload_image(builder, output, options.overwrite, progress));
            report.method = std::string(prefix) + "built a new exFAT image from the file tree";
            return report;
        }
        if (input.image && !input.image_is_ufs2 && !input.image_is_pfs && !rebuild) {
            ALEMBIC_TRY(copy_image(*input.image, output, options.overwrite, progress, session));
            report.method = "unwrapped the exFAT image unchanged";
            return report;
        }
        ALEMBIC_TRY(exfat::write_image(tree, tree.root(), output, options.exfat, options.overwrite, progress, session));
        report.method = std::string(prefix) + "built a new exFAT image from the file tree";
        return report;
    }
    case Format::ffpfsc: {
        ffpfsc::BuildOptions ff = options.ffpfsc;
        ff.overwrite_existing = options.overwrite;
        ff.resume = session;
        if (input.format == Format::folder && !transformed) {
            ALEMBIC_ASSIGN(ffpfsc::BuildResult r,
                           ffpfsc::create_from_directory(input_path, output, ff, options.exfat, progress));
            report.method = "built a new exFAT image from the folder and compressed it";
            report.detail = r.inner_file_name;
            return report;
        }
        if (input.image && !rebuild) {
            std::string inner = input.ffpfsc ? input.ffpfsc->inner_file_name : base_name(input_path);
            ALEMBIC_ASSIGN(ffpfsc::BuildResult r, ffpfsc::create_from_payload(*input.image, inner, output, ff, progress));
            const char* kind = input.image_is_ufs2 ? "UFS2" : input.image_is_pfs ? "PFS" : "exFAT";
            report.method = std::string(input.ffpfsc ? "recompressed the " : "compressed the ") + kind + " image unchanged";
            report.detail = r.inner_file_name;
            return report;
        }
        ALEMBIC_ASSIGN(ffpfsc::BuildResult r,
                       ffpfsc::create_from_tree(tree, tree.root(), output, ff, options.exfat, progress));
        report.method = std::string(prefix) + "built a new exFAT image from the file tree and compressed it";
        report.detail = r.inner_file_name;
        return report;
    }
    case Format::ffpkg: {
        if (input.image && input.image_is_ufs2 && !rebuild) {
            if (!input.ffpfsc) return unsupported(input.format, to, "pass --rebuild to re-lay out the image");
            if (remote_out) {
                ALEMBIC_ASSIGN(std::unique_ptr<OutputStream> out, out_provider().create(output, options.overwrite));
                ALEMBIC_TRY(stream_copy(*input.image, *out, "Copying image", progress));
                ALEMBIC_TRY(out->commit());
            } else {
                ALEMBIC_TRY(copy_image(*input.image, output, options.overwrite, progress, session));
            }
            report.method = "unwrapped the UFS2 image unchanged";
            return report;
        }
        ufs2::BuildOptions u = options.ufs2;
        if (u.volume_name.empty()) {
            // PS5PKGTool: the title ID for a dump, else the file name.
            if (auto id = ffpfsc::read_title_id(tree, tree.root())) u.volume_name = *id;
            else {
                std::string name = base_name(output);
                std::size_t dot = name.rfind('.');
                u.volume_name = dot == std::string::npos ? name : name.substr(0, dot);
            }
        }
        if (remote_out) {
            ALEMBIC_ASSIGN(ufs2::ImageBuilder builder, ufs2::ImageBuilder::from_source(tree, tree.root(), u));
            ALEMBIC_TRY(upload_image(builder, output, options.overwrite, progress));
        } else {
            ALEMBIC_TRY(ufs2::write_image(tree, tree.root(), output, u, options.overwrite, progress, session));
        }
        report.method = std::string(prefix) + "built a new UFS2 image from the file tree";
        return report;
    }
    case Format::ffpfs: {
        if (input.image && input.image_is_pfs && !rebuild) {
            if (!input.ffpfsc) return unsupported(input.format, to, "pass --rebuild to re-lay out the image");
            if (remote_out) {
                ALEMBIC_ASSIGN(std::unique_ptr<OutputStream> out, out_provider().create(output, options.overwrite));
                ALEMBIC_TRY(stream_copy(*input.image, *out, "Copying image", progress));
                ALEMBIC_TRY(out->commit());
            } else {
                ALEMBIC_TRY(copy_image(*input.image, output, options.overwrite, progress, session));
            }
            report.method = "unwrapped the PFS image unchanged";
            return report;
        }
        pfs::BuildOptions p;
        p.block_size = options.ffpfsc.pfs_block_size;
        p.case_insensitive = options.ffpfsc.case_insensitive;
        p.timestamp = options.ffpfsc.build_timestamp;
        p.generate_ampr_index = options.exfat.generate_ampr_index;
        p.rebuild_ampr_index = options.exfat.rebuild_ampr_index;
        p.ampr_scheme = options.exfat.ampr_scheme;
        if (remote_out) {
            ALEMBIC_ASSIGN(pfs::ImageBuilder builder, pfs::ImageBuilder::from_source(tree, tree.root(), p));
            ALEMBIC_TRY(upload_image(builder, output, options.overwrite, progress));
        } else {
            ALEMBIC_TRY(pfs::write_image(tree, tree.root(), output, p, options.overwrite, progress, session));
        }
        report.method = std::string(prefix) + "built a new PFS image from the file tree";
        return report;
    }
    case Format::fpkg: {
        if (input.format == Format::fpkg && !rebuild) return unsupported(input.format, to, "pass --rebuild to build it again");
        if (ps4 && options.package_writer) return make_error(Errc::unsupported, "a PS4 package is only written as a file");
        if (ps4) {
            fpkg::ps4::PackageOptions o = options.fpkg_ps4;
            o.overwrite = options.overwrite;
            if (!o.timestamp) o.timestamp = options.ffpfsc.build_timestamp;
            if (!o.threads) o.threads = options.ffpfsc.compression.threads;
            ALEMBIC_ASSIGN(fpkg::ps4::PackageResult r, fpkg::ps4::write_package(tree, tree.root(), output, o, progress));
            report.method = std::string(prefix) + "built a PS4 package from the file tree";
            report.resumable = false; // written in one go: a stopped one starts over
            report.detail = r.content_id;
            report.warnings.insert(report.warnings.end(), r.warnings.begin(), r.warnings.end());
            if (r.generated_license) report.warnings.push_back("the game had no licence files; a debug licence was generated");
            if (r.generated_keystone) report.warnings.push_back("the game had no sce_sys/keystone; one was generated");
            return report;
        }
        fpkg::build::PackageOptions o = options.fpkg;
        o.overwrite = options.overwrite;
        if (!o.threads) o.threads = options.ffpfsc.compression.threads;
        o.fake_sign = options.fake_sign;
        o.single_playgo_chunk = options.one_playgo_chunk && !options.keep_playgo_chunks;
        o.console_playgo = !options.keep_playgo_chunks;
        o.plaintext_outer = !options.encrypt_outer_pfs;
        o.console_naps = !options.encrypt_outer_pfs;
        o.np_files_inside = !options.encrypt_outer_pfs;
        ALEMBIC_ASSIGN(fpkg::build::PackageResult r, options.package_writer
                                                         ? options.package_writer(tree, tree.root(), o, progress)
                                                         : fpkg::build::write_package(tree, tree.root(), output, o, progress, session));
        report.method = std::string(r.fake_signed.empty() ? "" : "fake-signed the executables and ") + prefix +
                        "built a debug package from the file tree";
        report.detail = r.content_id;
        report.warnings.insert(report.warnings.end(), r.warnings.begin(), r.warnings.end());
        if (r.generated_keystone) report.warnings.push_back("the game had no sce_sys/keystone; one was made from the passcode");
        report.fake_signed = std::move(r.fake_signed);
        return report;
    }
    }
    return unsupported(input.format, to);
}

namespace {

// A game's files for comparing: opened, LZ4 or zstd packs unpacked, sorted by path,
// without ampr_emu.index (conversions may write their own) and, for a PS4
// game, without sce_sys/param.json (its images get one; packages have none).
struct GameFiles {
    Input input;
    std::unique_ptr<tree::Source> unpacked;
    const tree::Source* tree = nullptr;
    std::vector<std::pair<std::string, const tree::Node*>> files;
};

Status open_game_files(const std::string& path, const std::string& passcode, GameFiles& g) {
    ALEMBIC_ASSIGN(g.input, open(path, passcode));
    g.tree = g.input.tree.get();
    if (lz4pack::is_packed(g.tree->root())) {
        ALEMBIC_ASSIGN(g.unpacked, lz4pack::unpack(*g.tree));
        g.tree = g.unpacked.get();
    } else if (zstdpack::is_packed(g.tree->root())) {
        ALEMBIC_ASSIGN(g.unpacked, zstdpack::unpack(*g.tree));
        g.tree = g.unpacked.get();
    }
    const bool ps4 = ffpfsc::is_ps4_game(*g.tree, g.tree->root());
    std::vector<std::pair<std::string, const tree::Node*>> stack{{"", &g.tree->root()}};
    while (!stack.empty()) {
        auto [prefix, node] = stack.back();
        stack.pop_back();
        for (const tree::Node& c : node->children) {
            std::string p = prefix.empty() ? c.name : prefix + "/" + c.name;
            if (c.is_directory) stack.push_back({p, &c});
            else if (p != "ampr_emu.index" && !(ps4 && p == "sce_sys/param.json")) g.files.push_back({p, &c});
        }
    }
    std::sort(g.files.begin(), g.files.end());
    return {};
}

} // namespace

Result<Comparison> compare(const std::string& a, const std::string& b, const std::string& passcode,
                           const ProgressFn& progress) {
    GameFiles g[2];
    ALEMBIC_TRY(open_game_files(a, passcode, g[0]));
    ALEMBIC_TRY(open_game_files(b, passcode, g[1]));
    const auto& files = g;
    Comparison result;
    std::uint64_t total = 0, done = 0;
    for (auto& f : files[0].files) total += f.second->size;
    std::size_t j = 0;
    std::vector<std::uint8_t> x(4 << 20), y(4 << 20);
    for (auto& [path, node] : files[0].files) {
        while (j < files[1].files.size() && files[1].files[j].first < path) result.only_in_b.push_back(files[1].files[j++].first);
        if (j >= files[1].files.size() || files[1].files[j].first != path) {
            result.only_in_a.push_back(path);
            done += node->size;
            continue;
        }
        const tree::Node* other = files[1].files[j++].second;
        ++result.files;
        if (other->size != node->size) {
            result.different.push_back(path);
            done += node->size;
            continue;
        }
        ALEMBIC_ASSIGN(auto fa, g[0].tree->open(*node));
        ALEMBIC_ASSIGN(auto fb, g[1].tree->open(*other));
        for (std::uint64_t at = 0; at < node->size;) {
            auto n = static_cast<std::size_t>(std::min<std::uint64_t>(x.size(), node->size - at));
            ALEMBIC_TRY(fa->read_at(at, MutableBytes(x.data(), n)));
            ALEMBIC_TRY(fb->read_at(at, MutableBytes(y.data(), n)));
            at += n;
            done += n;
            result.bytes += n;
            if (std::memcmp(x.data(), y.data(), n) != 0) {
                result.different.push_back(path);
                done += node->size - at;
                break;
            }
            if (progress && !progress({"Comparing", done, total})) return make_error(Errc::cancelled, "cancelled");
        }
    }
    for (; j < files[1].files.size(); ++j) result.only_in_b.push_back(files[1].files[j].first);
    return result;
}

Result<std::vector<FileDigest>> digest_tree(const std::string& path, const std::string& passcode, const ProgressFn& progress) {
    GameFiles g;
    ALEMBIC_TRY(open_game_files(path, passcode, g));
    std::uint64_t total = 0;
    for (auto& f : g.files) total += f.second->size;
    const std::size_t count = g.files.size();
    std::vector<FileDigest> out(count);

    // Files are hashed on several threads when the tree allows it (SHA-256
    // is slower than reading an image). Each thread takes a stretch of files
    // in tree order with an equal share of the bytes: an image keeps files
    // in about that order, so each thread reads its own part of it in order
    // and its read-ahead runs on from one file into the next. This thread
    // takes the first stretch and alone reports progress.
    unsigned threads = g.tree->concurrent_reads() ? std::min(worker_count(0), 8u) : 1u;
    if (count < threads) threads = 1;
    std::vector<std::size_t> cut{0};
    for (std::size_t i = 0, bytes = 0; i < count && cut.size() < threads; ++i) {
        bytes += g.files[i].second->size;
        if (bytes >= total / threads * cut.size()) cut.push_back(i + 1);
    }
    cut.resize(threads, count);
    cut.push_back(count);

    std::atomic<std::uint64_t> done{0};
    std::atomic<bool> stop{false};
    std::mutex error_mutex;
    Status error;
    auto hash_range = [&](std::size_t from, std::size_t to, bool report) {
        std::vector<std::uint8_t> buffer(threads > 1 ? 1 << 20 : 4 << 20);
        auto hash_one = [&](std::size_t i) -> Status {
            const auto& [p, node] = g.files[i];
            ALEMBIC_ASSIGN(auto f, g.tree->open(*node));
            Sha256 h;
            for (std::uint64_t at = 0; at < node->size;) {
                if (stop.load(std::memory_order_relaxed)) return {};
                auto n = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), node->size - at));
                ALEMBIC_TRY(f->read_at(at, MutableBytes(buffer.data(), n)));
                h.update(Bytes(buffer.data(), n));
                at += n;
                std::uint64_t now = done.fetch_add(n, std::memory_order_relaxed) + n;
                if (report && progress && !progress({"Hashing", now, total})) return make_error(Errc::cancelled, "cancelled");
            }
            out[i] = {p, node->size, h.finish()};
            return {};
        };
        for (std::size_t i = from; i < to && !stop.load(std::memory_order_relaxed); ++i) {
            Status status = hash_one(i);
            if (status.ok()) continue;
            std::lock_guard<std::mutex> lock(error_mutex);
            if (error.ok()) error = std::move(status);
            stop = true;
        }
    };
    std::vector<std::thread> helpers;
    for (unsigned t = 1; t < threads; ++t) helpers.emplace_back(hash_range, cut[t], cut[t + 1], false);
    if (progress && !progress({"Hashing", 0, total})) {
        error = make_error(Errc::cancelled, "cancelled");
        stop = true;
    }
    hash_range(cut[0], cut[1], true);
    // Progress while the other threads finish their stretches.
    for (std::thread& t : helpers) {
        while (progress && !stop.load() && done.load() < total) {
            if (!progress({"Hashing", done.load(), total})) {
                std::lock_guard<std::mutex> lock(error_mutex);
                if (error.ok()) error = make_error(Errc::cancelled, "cancelled");
                stop = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        t.join();
    }
    if (!error.ok()) return Error(error.error());
    if (progress) progress({"Hashing", done.load(), total});
    return out;
}

Comparison compare_digests(const std::vector<FileDigest>& a, const std::vector<FileDigest>& b) {
    Comparison result;
    std::size_t j = 0;
    for (const FileDigest& f : a) {
        while (j < b.size() && b[j].path < f.path) result.only_in_b.push_back(b[j++].path);
        if (j >= b.size() || b[j].path != f.path) {
            result.only_in_a.push_back(f.path);
            continue;
        }
        const FileDigest& o = b[j++];
        ++result.files;
        if (o.size != f.size || o.sha256 != f.sha256) result.different.push_back(f.path);
        else result.bytes += f.size;
    }
    for (; j < b.size(); ++j) result.only_in_b.push_back(b[j].path);
    return result;
}

std::string digests_to_text(const std::vector<FileDigest>& list) {
    std::string out;
    for (const FileDigest& f : list) {
        Sha256::Digest d;
        std::copy(f.sha256.begin(), f.sha256.end(), d.begin());
        std::string path; // '%', CR and LF escaped: names from images may hold anything
        for (char c : f.path) path += c == '%' ? "%25" : c == '\n' ? "%0A" : c == '\r' ? "%0D" : std::string(1, c);
        out += Sha256::hex(d) + " " + std::to_string(f.size) + " " + path + "\n";
    }
    return out;
}

Result<std::vector<FileDigest>> digests_from_text(const std::string& text) {
    std::vector<FileDigest> out;
    auto nibble = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        if (line.empty()) continue;
        std::size_t sp1 = line.find(' '), sp2 = sp1 == std::string::npos ? sp1 : line.find(' ', sp1 + 1);
        if (sp1 != 64 || sp2 == std::string::npos) return make_error(Errc::invalid_data, "a digest line is not readable");
        FileDigest f;
        for (int i = 0; i < 32; ++i) {
            int hi = nibble(line[2 * i]), lo = nibble(line[2 * i + 1]);
            if (hi < 0 || lo < 0) return make_error(Errc::invalid_data, "a digest line is not readable");
            f.sha256[i] = static_cast<std::uint8_t>(hi << 4 | lo);
        }
        f.size = std::strtoull(line.c_str() + sp1 + 1, nullptr, 10);
        std::string escaped = line.substr(sp2 + 1);
        for (std::size_t i = 0; i < escaped.size(); ++i) {
            if (escaped.compare(i, 3, "%25") == 0) { f.path += '%'; i += 2; }
            else if (escaped.compare(i, 3, "%0A") == 0) { f.path += '\n'; i += 2; }
            else if (escaped.compare(i, 3, "%0D") == 0) { f.path += '\r'; i += 2; }
            else f.path += escaped[i];
        }
        out.push_back(std::move(f));
    }
    std::sort(out.begin(), out.end(), [](const FileDigest& x, const FileDigest& y) { return x.path < y.path; });
    return out;
}

} // namespace alembic::convert

namespace alembic::convert {

namespace {

std::string ascii_lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

bool ends_with_icase(const std::string& name, std::string_view ext) {
    return name.size() >= ext.size() && ascii_lower(name.substr(name.size() - ext.size())) == ext;
}

// Which files' strings are read: executables whatever their size, text
// files up to 8 MiB.
bool case_scan_source(const std::string& path, std::uint64_t size) {
    const std::string name = path.substr(path.rfind('/') + 1);
    if (ascii_lower(name) == "eboot.bin") return true;
    for (std::string_view ext : {".prx", ".sprx", ".elf", ".self"})
        if (ends_with_icase(name, ext)) return true;
    if (size > (8u << 20)) return false;
    for (std::string_view ext : {".json", ".xml", ".ini", ".cfg", ".conf", ".config", ".txt", ".lua", ".csv",
                                 ".yaml", ".yml", ".toml", ".lst", ".list", ".manifest", ".js", ".html", ".plist"})
        if (ends_with_icase(name, ext)) return true;
    return false;
}

// Printable runs of at least 4 characters, ASCII and UTF-16LE.
template <typename F>
void each_string(const std::vector<std::uint8_t>& data, F&& f) {
    auto printable = [](std::uint8_t c) { return c >= 0x20 && c < 0x7F; };
    std::string run;
    for (std::uint8_t c : data) {
        if (printable(c)) {
            run += static_cast<char>(c);
            continue;
        }
        if (run.size() >= 4) f(run);
        run.clear();
    }
    if (run.size() >= 4) f(run);
    // UTF-16: the last letter of an ASCII string before it and that
    // string's 0 look like one more character, so each run is also tried
    // without its first.
    auto wide = [&](const std::string& r) {
        if (r.size() < 4) return;
        f(r);
        if (r.size() > 4) f(r.substr(1));
    };
    for (std::size_t start : {std::size_t(0), std::size_t(1)}) {
        run.clear();
        for (std::size_t i = start; i + 1 < data.size(); i += 2) {
            if (printable(data[i]) && data[i + 1] == 0) {
                run += static_cast<char>(data[i]);
                continue;
            }
            wide(run);
            run.clear();
        }
        wide(run);
    }
}

// The path-like pieces of a string, cleaned: '\\' as '/', no app0 prefix,
// no "./", nothing from a '%' (a format) on.
template <typename F>
void each_path(const std::string& s, F&& f) {
    std::string token;
    auto flush = [&] {
        std::string t = token;
        token.clear();
        if (auto pct = t.find('%'); pct != std::string::npos) t.resize(pct);
        for (char& c : t)
            if (c == '\\') c = '/';
        for (std::string_view prefix : {"/app0/", "app0:/", "app0/", "/hostapp/", "hostapp/", "/data/", "./"})
            if (t.rfind(prefix, 0) == 0) t = t.substr(prefix.size());
        while (!t.empty() && t.front() == '/') t.erase(t.begin());
        std::string clean;
        for (char c : t)
            if (!(c == '/' && !clean.empty() && clean.back() == '/')) clean += c;
        t = clean;
        if (t.size() < 3) return;
        bool letter = false;
        for (char c : t) letter |= (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!letter) return;
        const std::string last = t.substr(t.rfind('/') + 1);
        const std::size_t dot = last.rfind('.');
        bool ext = dot != std::string::npos && dot > 0 && last.size() - dot - 1 >= 1 && last.size() - dot - 1 <= 5;
        if (ext)
            for (std::size_t i = dot + 1; i < last.size(); ++i) ext &= std::isalnum(static_cast<unsigned char>(last[i])) != 0;
        if (t.find('/') == std::string::npos && !ext) return;
        f(t);
    };
    for (char c : s) {
        if (std::string_view(" \t\"',;=<>()[]{}|*?:!").find(c) != std::string_view::npos && !(c == ':' && token == "app0")) {
            flush();
            continue;
        }
        token += c;
    }
    flush();
}

} // namespace

Result<CaseScan> case_scan(const std::string& path, const std::string& passcode, const ProgressFn& progress) {
    GameFiles g;
    ALEMBIC_TRY(open_game_files(path, passcode, g));
    // Every file and folder, by their last 1-3 parts and whole: the exact
    // names, and lower-cased with one real path each.
    std::set<std::string> exact;
    std::map<std::string, std::string> lower;
    std::set<std::string> folders_exact;
    std::map<std::string, std::string> folders_lower;
    auto add = [&](const std::string& p) {
        std::vector<std::size_t> slashes;
        for (std::size_t i = 0; i < p.size(); ++i)
            if (p[i] == '/') slashes.push_back(i);
        exact.insert(p);
        lower.emplace(ascii_lower(p), p);
        for (std::size_t k = 0; k < std::min<std::size_t>(3, slashes.size()); ++k) {
            std::string tail = p.substr(slashes[slashes.size() - 1 - k] + 1);
            exact.insert(tail);
            lower.emplace(ascii_lower(tail), p);
        }
        for (std::size_t s : slashes) {
            std::string folder = p.substr(0, s);
            if (folders_exact.insert(folder).second) folders_lower.emplace(ascii_lower(folder), folder);
        }
    };
    std::uint64_t total = 0;
    for (auto& [p, node] : g.files) {
        add(p);
        if (case_scan_source(p, node->size)) total += node->size;
    }

    CaseScan out;
    std::map<std::string, std::size_t> reported; // wanted -> index in out.mismatches
    auto report = [&](const std::string& wanted, const std::string& found, const std::string& source) {
        auto [it, fresh] = reported.emplace(wanted, out.mismatches.size());
        if (fresh) out.mismatches.push_back({wanted, found, source, 1});
        else if (out.mismatches[it->second].source != source) ++out.mismatches[it->second].sources;
    };
    std::uint64_t done = 0;
    for (auto& [p, node] : g.files) {
        if (!case_scan_source(p, node->size)) continue;
        if (progress && !progress({"Reading the game's strings", done, total})) return make_error(Errc::cancelled, "cancelled");
        ALEMBIC_ASSIGN(auto file, g.tree->open(*node));
        std::vector<std::uint8_t> data(static_cast<std::size_t>(node->size));
        ALEMBIC_TRY(file->read_at(0, data));
        done += node->size;
        ++out.files_read;
        out.bytes_read += node->size;
        std::set<std::string> seen; // each path once per file
        each_string(data, [&](const std::string& s) {
            each_path(s, [&](const std::string& t) {
                if (!seen.insert(t).second) return;
                ++out.paths_checked;
                if (exact.count(t) || folders_exact.count(t)) {
                    ++out.exact;
                    return;
                }
                const std::string key = ascii_lower(t);
                if (auto it = lower.find(key); it != lower.end()) return report(t, it->second, p);
                if (auto it = folders_lower.find(key); it != folders_lower.end()) return report(t, it->second + "/", p);
                // Its folders, from the top: the first that differs only in case.
                for (std::size_t s = t.find('/'); s != std::string::npos; s = t.find('/', s + 1)) {
                    const std::string folder = t.substr(0, s);
                    if (folders_exact.count(folder)) continue;
                    if (auto it = folders_lower.find(ascii_lower(folder)); it != folders_lower.end())
                        report(folder + "/", it->second + "/", p);
                    break;
                }
            });
        });
    }
    if (progress) progress({"Reading the game's strings", done, total});
    std::sort(out.mismatches.begin(), out.mismatches.end(),
              [](const CaseMismatch& a, const CaseMismatch& b) { return a.wanted < b.wanted; });
    return out;
}

} // namespace alembic::convert
