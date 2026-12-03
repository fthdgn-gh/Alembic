// SPDX-License-Identifier: GPL-3.0-or-later
#include "alembic/tree.hpp"
#include "io_mounts.hpp"
#include "alembic/resume.hpp"

#include "alembic/unicode.hpp"

#include <algorithm>
#include <cerrno>

namespace alembic::tree {

namespace {

constexpr std::string_view kJunkNames[] = {
    ".ds_store", ".spotlight-v100", ".trashes", ".fseventsd", ".temporaryitems",
    ".documentrevisions-v100", ".apdisk", "__macosx", ".volumeicon.icns",
    "thumbs.db", "ehthumbs.db", "desktop.ini", "$recycle.bin", "system volume information",
};

// A file of a running game's tree: opened for each read, closed right after.
class BriefFile final : public RandomAccess {
public:
    BriefFile(std::string path, std::uint64_t size, std::shared_ptr<const std::atomic<bool>> closing)
        : path_(std::move(path)), size_(size), closing_(std::move(closing)) {}
    Result<std::uint64_t> size() const override { return size_; }
    Status read_at(std::uint64_t offset, MutableBytes out) const override {
        if (closing_->load()) return make_error(Errc::cancelled, "the game is closing");
        ALEMBIC_ASSIGN(File f, File::open(path_, File::Mode::read));
        Status s = f.read_at(offset, out);
        (void)f.close();
        return s;
    }

private:
    std::string path_;
    std::uint64_t size_;
    std::shared_ptr<const std::atomic<bool>> closing_;
};

class FolderSource final : public Source {
public:
    const Node& root() const override { return root_; }
    const std::string& label() const override { return label_; }
    std::string real_path(const Node& file) const override {
        return !file.is_directory && file.id < paths_.size() ? paths_[file.id] : std::string();
    }
    // Files on this machine, unless they belong to a running game (opened
    // briefly, one at a time, so its unmount never meets an open file).
    bool concurrent_reads() const override { return local_ && !closing_; }

    Result<std::shared_ptr<const RandomAccess>> open(const Node& file) const override {
        if (file.is_directory || file.id >= paths_.size())
            return make_error(Errc::invalid_argument, "not a file of this folder");
        if (closing_) {
            if (closing_->load()) return make_error(Errc::cancelled, "the game is closing");
            return std::shared_ptr<const RandomAccess>(std::make_shared<BriefFile>(paths_[file.id], file.size, closing_));
        }
        ALEMBIC_ASSIGN(File handle, File::open(paths_[file.id], File::Mode::read));
        ALEMBIC_ASSIGN(std::uint64_t size, handle.size());
        if (size != file.size)
            return make_error(Errc::io, "the source file changed size during conversion: " + paths_[file.id]);
        return std::shared_ptr<const RandomAccess>(std::make_shared<File>(std::move(handle)));
    }

    std::shared_ptr<const std::atomic<bool>> closing_;
    bool local_ = false;

    Status scan(const std::string& path, Node& parent) {
        // Names and their details in one listing (one request for another engine's folder).
        ALEMBIC_ASSIGN(std::vector<DirEntry> entries, list_directory_entries(path, false));
        Status status;
        for (DirEntry& entry : entries) {
            std::string& name = entry.name;
            if (is_os_junk(name)) continue;
            std::string full = path + "/" + name;
            const PathStat& st = entry.stat;
            if (st.kind == PathKind::missing) {
                status = make_error(Errc::io, "cannot stat '" + full + "'");
                break;
            }
            if (st.kind == PathKind::link) continue; // PS5PKGTool skips reparse points
            if (st.kind != PathKind::directory && st.kind != PathKind::file) {
                status = make_error(Errc::unsupported, "not a regular file or folder: " + full);
                break;
            }
            if (!unicode::utf8_to_utf16(name).ok()) {
                status = make_error(Errc::invalid_data, "the file name is not valid UTF-8: " + full);
                break;
            }
            Node node;
            node.name = std::move(name);
            node.is_directory = st.is_directory();
            node.size = node.is_directory ? 0 : st.size;
            node.mtime = st.mtime;
            node.id = paths_.size();
            paths_.push_back(full);
            parent.children.push_back(std::move(node));
        }
        if (!status.ok()) return status;
        for (Node& child : parent.children) {
            if (!child.is_directory) continue;
            std::string child_path = paths_[child.id]; // copy: paths_ grows while recursing
            ALEMBIC_TRY(scan(child_path, child));
        }
        return {};
    }

    Node root_;
    std::string label_;
    std::vector<std::string> paths_;
};

// Where an extraction is, for checkpoints.
struct Extraction {
    std::uint64_t done = 0, total = 0;
    std::uint64_t files = 0;        // files finished, in tree order
    bool resuming = false;          // continuing from a checkpoint
    std::uint64_t keep = 0;         // files a continued run keeps
    std::uint64_t keep_bytes = 0;   // and the bytes of the next one
    std::uint64_t current = 0;      // bytes of the file being written
    std::uint64_t since_save = 0;   // bytes since the last checkpoint
    resume::Session* session = nullptr;

    // Flushes everything written so far, then records the finished files
    // and how far the current one is.
    Status save() {
        flush_file_system();
        since_save = 0;
        return session->save(resume::State{
            {"format", resume::kFolderFormat}, {"files", files}, {"bytes", current}, {"done", done}});
    }
    Status wrote(std::uint64_t n) {
        since_save += n;
        if (session && session->save && since_save >= session->interval) return save();
        return {};
    }
};

// Writes one file; `from` > 0 continues one whose first `from` bytes are in place.
Status write_one(const Source& source, const Node& file, const std::string& path, bool overwrite, std::uint64_t from,
                 Extraction& x, const ProgressFn& progress) {
    File out;
    if (from > 0) {
        ALEMBIC_ASSIGN(out, File::open(path, File::Mode::read_write));
        ALEMBIC_TRY(out.truncate(from));
    } else {
        if (path_exists(path) && !overwrite) return make_error(Errc::invalid_argument, "the output file already exists: " + path);
        if (path_exists(path)) ALEMBIC_TRY(remove_file(path));
        ALEMBIC_ASSIGN(out, File::open(path, File::Mode::create_new));
        // Every file, as the PFS and exFAT images have it: the console will not
        // start a game whose eboot.bin or modules lack the execute bit.
        (void)make_executable(path); // best effort: some drives (FAT, exFAT) have no modes
    }
    x.current = from;
    x.done += from;
    if (file.size > from) {
        ALEMBIC_ASSIGN(std::shared_ptr<const RandomAccess> in, source.open(file));
        std::vector<std::uint8_t> buffer(1 << 20);
        for (std::uint64_t at = from; at < file.size;) {
            auto n = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), file.size - at));
            ALEMBIC_TRY(in->read_at(at, MutableBytes(buffer.data(), n)));
            ALEMBIC_TRY(out.write_at(at, Bytes(buffer.data(), n)));
            at += n;
            x.done += n;
            x.current = at;
            if (progress && !progress({"Extracting", x.done, x.total})) return make_error(Errc::cancelled, "cancelled");
            ALEMBIC_TRY(x.wrote(n));
        }
    }
    ALEMBIC_TRY(out.close());
    (void)set_file_times(path, file.mtime, file.mtime); // best effort
    x.current = 0;
    ++x.files;
    return {};
}

Status extract_into(const Source& source, const Node& directory, const std::string& folder, bool overwrite,
                    Extraction& x, const ProgressFn& progress) {
    if (!is_directory(folder)) ALEMBIC_TRY(make_directory(folder));
    for (const Node& child : directory.children) {
        // Names come from untrusted images: never let one leave the folder.
        if (!safe_file_name(child.name)) return make_error(Errc::invalid_data, "unsafe name in the image: " + child.name);
        std::string path = folder + "/" + child.name;
        if (child.is_directory) {
            ALEMBIC_TRY(extract_into(source, child, path, overwrite, x, progress));
            continue;
        }
        // A continued run keeps the files finished before its checkpoint and
        // the written part of the one it stopped in.
        PathStat st = x.resuming ? stat_path(path) : PathStat{};
        bool there = st.is_file();
        std::uint64_t size = st.size;
        if (there && x.files < x.keep && size == child.size) {
            ++x.files;
            x.done += child.size;
            continue;
        }
        std::uint64_t from = there && x.files == x.keep && x.keep_bytes > 0 && size >= x.keep_bytes && x.keep_bytes < child.size
                                 ? x.keep_bytes : 0;
        // Anything else written after the checkpoint may be half done: it is replaced.
        ALEMBIC_TRY(write_one(source, child, path, overwrite || x.resuming, from, x, progress));
    }
    return {};
}

} // namespace

bool is_os_junk(std::string_view name) {
    if (name.size() >= 2 && name[0] == '.' && name[1] == '_') return true;
    for (std::string_view junk : kJunkNames)
        if (unicode::ascii_iequals(name, junk)) return true;
    return false;
}

Result<std::unique_ptr<Source>> open_folder(const std::string& path, std::shared_ptr<const std::atomic<bool>> closing) {
    if (!is_directory(path)) return make_error(Errc::invalid_argument, "not a folder: " + path);
    auto source = std::make_unique<FolderSource>();
    source->closing_ = std::move(closing);
    std::string root = path;
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    source->root_.is_directory = true;
    source->label_ = base_name(root);
    source->local_ = detail::mounted(root) == nullptr;
    ALEMBIC_TRY(source->scan(root, source->root_));
    return std::unique_ptr<Source>(std::move(source));
}

const Node* find(const Node& root, std::string_view path) {
    const Node* node = &root;
    while (!path.empty()) {
        std::size_t slash = path.find('/');
        std::string_view part = path.substr(0, slash);
        path = slash == std::string_view::npos ? std::string_view() : path.substr(slash + 1);
        if (part.empty()) continue;
        const Node* next = nullptr;
        for (const Node& child : node->children)
            if (child.name == part) next = &child;
        if (!next) return nullptr;
        node = next;
    }
    return node;
}

const Node* find_child_icase(const Node& directory, std::string_view name) {
    for (const Node& child : directory.children)
        if (unicode::ascii_iequals(child.name, name)) return &child;
    return nullptr;
}

namespace {

// A tree without some nodes; our ids index nodes_, which point into the base.
class Without final : public Source {
public:
    explicit Without(const Source& base) : base_(base) {}

    bool build(const std::function<bool(const std::string&, const Node&)>& drop, std::vector<std::string>* removed) {
        bool any = false;
        root_ = copy(base_.root(), "", drop, removed, any);
        return any;
    }
    const Node& root() const override { return root_; }
    const std::string& label() const override { return base_.label(); }
    bool concurrent_reads() const override { return base_.concurrent_reads(); }
    std::string real_path(const Node& file) const override {
        return !file.is_directory && file.id < nodes_.size() ? base_.real_path(*nodes_[file.id]) : std::string();
    }
    Result<std::shared_ptr<const RandomAccess>> open(const Node& file) const override {
        if (file.is_directory) return make_error(Errc::invalid_argument, "not a file");
        if (file.id >= nodes_.size()) return make_error(Errc::invalid_argument, "not a file of this tree");
        return base_.open(*nodes_[file.id]);
    }

private:
    static void list_files(const Node& n, const std::string& path, std::vector<std::string>* out) {
        if (!out) return;
        if (!n.is_directory) {
            out->push_back(path);
            return;
        }
        for (const Node& c : n.children) list_files(c, path + "/" + c.name, out);
    }

    Node copy(const Node& in, const std::string& path, const std::function<bool(const std::string&, const Node&)>& drop,
              std::vector<std::string>* removed, bool& any) {
        Node out;
        out.name = in.name;
        out.is_directory = in.is_directory;
        out.size = in.size;
        out.mtime = in.mtime;
        if (in.is_directory) {
            out.children.reserve(in.children.size());
            for (const Node& c : in.children) {
                const std::string p = path.empty() ? c.name : path + "/" + c.name;
                if (drop(p, c)) {
                    any = true;
                    list_files(c, p, removed);
                    continue;
                }
                out.children.push_back(copy(c, p, drop, removed, any));
            }
        } else {
            nodes_.push_back(&in);
            out.id = nodes_.size() - 1;
        }
        return out;
    }

    const Source& base_;
    Node root_;
    std::vector<const Node*> nodes_;
};

} // namespace

std::unique_ptr<Source> without(const Source& source,
                                const std::function<bool(const std::string& path, const Node& node)>& drop,
                                std::vector<std::string>* removed) {
    auto tree = std::make_unique<Without>(source);
    std::vector<std::string> files;
    if (!tree->build(drop, &files)) return nullptr;
    if (removed) removed->insert(removed->end(), files.begin(), files.end());
    return tree;
}

Totals totals(const Node& node) {
    Totals t;
    for (const Node& child : node.children) {
        if (child.is_directory) {
            Totals sub = totals(child);
            t.files += sub.files;
            t.directories += sub.directories + 1;
            t.bytes += sub.bytes;
        } else {
            ++t.files;
            t.bytes += child.size;
        }
    }
    return t;
}

Status extract(const Source& source, const Node& directory, const std::string& output_folder, bool overwrite,
               const ProgressFn& progress, resume::Session* session) {
    ALEMBIC_TRY(make_parent_directories(output_folder));
    Extraction x;
    x.total = totals(directory).bytes;
    x.session = session;
    if (session && session->from) {
        if (resume::get(*session->from, "format") != resume::kFolderFormat)
            return make_error(Errc::invalid_data, "the checkpoint does not match this conversion");
        x.resuming = true;
        x.keep = resume::get(*session->from, "files");
        x.keep_bytes = resume::get(*session->from, "bytes");
        if (x.keep_bytes == ~std::uint64_t{0}) x.keep_bytes = 0;
        if (x.keep == ~std::uint64_t{0}) return make_error(Errc::invalid_data, "the checkpoint does not match this conversion");
    }
    Status s = extract_into(source, directory, output_folder, overwrite, x, progress);
    if (!s.ok() && session && session->save && (x.files > 0 || x.current > 0)) (void)x.save(); // a pause keeps what is written
    return s;
}

} // namespace alembic::tree
