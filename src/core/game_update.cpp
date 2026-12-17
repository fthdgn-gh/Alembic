// SPDX-License-Identifier: GPL-3.0-or-later
#include "alembic/game_update.hpp"

#include "alembic/ffpfsc.hpp"
#include "alembic/fpkg_ps4.hpp"
#include "alembic/json.hpp"
#include "alembic/lz4pack.hpp"
#include "alembic/sfo.hpp"
#include "alembic/unicode.hpp"
#include "alembic/zstdpack.hpp"

#include <algorithm>
#include <cstring>
#include <functional>
#include <set>

namespace alembic::game_update {

namespace {

tree::Node* child(tree::Node& dir, std::string_view name) {
    for (tree::Node& c : dir.children)
        if (unicode::ascii_iequals(c.name, name)) return &c;
    return nullptr;
}

class MemoryBytes final : public RandomAccess {
public:
    explicit MemoryBytes(std::vector<std::uint8_t> data) : data_(std::move(data)) {}
    Result<std::uint64_t> size() const override { return data_.size(); }
    Status read_at(std::uint64_t offset, MutableBytes out) const override {
        if (offset > data_.size() || out.size() > data_.size() - offset)
            return make_error(Errc::invalid_argument, "read past the end");
        if (!out.empty()) std::memcpy(out.data(), data_.data() + offset, out.size());
        return {};
    }
    bool concurrent_reads() const override { return true; }

private:
    std::vector<std::uint8_t> data_;
};

// The merged tree: every file id indexes files_, which names the source and
// node it comes from (or holds its contents).
class Overlay final : public tree::Source {
public:
    struct File {
        const tree::Source* source = nullptr;
        const tree::Node* node = nullptr;
        std::shared_ptr<const RandomAccess> data; // instead of source/node
    };

    Overlay(const tree::Source& base, const tree::Source& update) : base_(base), update_(update) {}

    const tree::Node& root() const override { return root_; }
    const std::string& label() const override { return base_.label(); }
    bool concurrent_reads() const override { return base_.concurrent_reads() && update_.concurrent_reads(); }
    std::string real_path(const tree::Node& file) const override {
        if (file.is_directory || file.id >= files_.size()) return {};
        const File& f = files_[static_cast<std::size_t>(file.id)];
        return f.source ? f.source->real_path(*f.node) : std::string();
    }
    Result<std::shared_ptr<const RandomAccess>> open(const tree::Node& file) const override {
        if (file.is_directory) return make_error(Errc::invalid_argument, "not a file");
        if (file.id >= files_.size()) return make_error(Errc::invalid_argument, "not a file of this tree");
        const File& f = files_[static_cast<std::size_t>(file.id)];
        if (f.data) return f.data;
        return f.source->open(*f.node);
    }

    tree::Node copy(const tree::Source& source, const tree::Node& in) {
        tree::Node out;
        out.name = in.name;
        out.is_directory = in.is_directory;
        out.size = in.size;
        out.mtime = in.mtime;
        if (in.is_directory) {
            out.children.reserve(in.children.size());
            for (const tree::Node& c : in.children) out.children.push_back(copy(source, c));
        } else {
            out.id = add(File{&source, &in, nullptr});
        }
        return out;
    }
    std::uint64_t add(File f) {
        files_.push_back(std::move(f));
        return files_.size() - 1;
    }
    // Lays `top` (the update's folder) over `dir`; names match ignoring
    // ASCII case, the update's name and contents win.
    // `skip` names update paths (relative to its game root, as `path` + name)
    // that stay out; their files go to m.left_out under `prefix`.
    void lay_over(tree::Node& dir, const tree::Node& top, Merged& m, const std::string& path, const std::string& prefix,
                  const std::function<bool(const std::string&)>& skip) {
        for (const tree::Node& c : top.children) {
            const std::string rel = path + c.name;
            if (skip(rel)) {
                list_files(c, prefix + rel, m.left_out);
                continue;
            }
            tree::Node* here = child(dir, c.name);
            if (here && here->is_directory && c.is_directory) {
                here->name = c.name;
                here->mtime = c.mtime;
                lay_over(*here, c, m, rel + "/", prefix, skip);
                continue;
            }
            tree::Node fresh = copy(update_, c);
            if (!c.is_directory) (here ? m.replaced : m.added) += 1;
            else count_files(c, m.added);
            if (here) *here = std::move(fresh);
            else dir.children.push_back(std::move(fresh));
        }
    }
    static void list_files(const tree::Node& n, const std::string& path, std::vector<std::string>& out) {
        if (!n.is_directory) {
            out.push_back(path);
            return;
        }
        for (const tree::Node& c : n.children) list_files(c, path + "/" + c.name, out);
    }
    void set(tree::Node& node, File f, std::uint64_t size) {
        node.id = add(std::move(f));
        node.size = size;
    }

    tree::Node root_;

private:
    static void count_files(const tree::Node& n, std::uint64_t& count) {
        if (!n.is_directory) ++count;
        for (const tree::Node& c : n.children) count_files(c, count);
    }

    const tree::Source& base_;
    const tree::Source& update_;
    std::vector<File> files_;
};

tree::Node* walk(tree::Node& root, const std::string& rel) {
    tree::Node* dir = &root;
    for (std::size_t at = 0; dir && at < rel.size();) {
        std::size_t slash = rel.find('/', at);
        if (slash == std::string::npos) slash = rel.size();
        dir = child(*dir, rel.substr(at, slash - at));
        at = slash + 1;
    }
    return dir;
}

Result<std::vector<std::uint8_t>> read_small(const tree::Source& source, const tree::Node& node, std::uint64_t max) {
    if (node.size > max) return make_error(Errc::too_large, node.name + " is unexpectedly large");
    ALEMBIC_ASSIGN(std::shared_ptr<const RandomAccess> f, source.open(node));
    std::vector<std::uint8_t> data(static_cast<std::size_t>(node.size));
    if (!data.empty()) ALEMBIC_TRY(f->read_at(0, data));
    return data;
}

struct GameInfo {
    const tree::Node* root = nullptr;
    std::string rel;
    ffpfsc::Platform platform = ffpfsc::Platform::unknown;
    bool ps4 = false;
    std::string title_id;
    std::string version;
};

Result<GameInfo> game_info(const tree::Source& source, const char* which) {
    GameInfo g;
    auto root = ffpfsc::resolve_game_root(source.root(), &g.rel);
    if (!root) return make_error(Errc::invalid_argument, std::string(which) + " holds no game (no sce_sys/param.json or param.sfo)");
    g.root = *root;
    const tree::Node* sys = tree::find_child_icase(*g.root, "sce_sys");
    if (!sys || (!tree::find_child_icase(*sys, "param.json") && !tree::find_child_icase(*sys, "param.sfo")))
        return make_error(Errc::invalid_argument, std::string(which) + " holds no game (no sce_sys/param.json or param.sfo)");
    g.platform = ffpfsc::game_platform(source, *g.root);
    g.ps4 = ffpfsc::is_ps4_game(source, *g.root);
    g.title_id = ffpfsc::read_title_id(source, *g.root).value_or("");
    const tree::Node* sce = tree::find_child_icase(*g.root, "sce_sys");
    if (g.ps4) {
        const tree::Node* sfo_node = sce ? tree::find_child_icase(*sce, "param.sfo") : nullptr;
        if (sfo_node) {
            ALEMBIC_ASSIGN(std::vector<std::uint8_t> data, read_small(source, *sfo_node, 1 << 20));
            if (auto p = sfo::parse(data)) g.version = p->get("APP_VER").value_or("");
        }
    } else {
        const tree::Node* json_node = sce ? tree::find_child_icase(*sce, "param.json") : nullptr;
        if (json_node) {
            ALEMBIC_ASSIGN(std::vector<std::uint8_t> data, read_small(source, *json_node, 4 << 20));
            if (auto props = json::top_level_properties(std::string_view(reinterpret_cast<const char*>(data.data()), data.size())))
                for (const json::Property& p : *props)
                    if (p.name == "contentVersion" && p.value) g.version = *p.value;
        }
    }
    return g;
}

bool trp_file(const tree::Source& source, const tree::Node& node) {
    auto f = source.open(node);
    return f.ok() && fpkg::ps4::is_trp(**f, node.size);
}

void list_files(const tree::Node& n, const std::string& path, std::vector<std::string>& out) {
    if (!n.is_directory) {
        out.push_back(path);
        return;
    }
    for (const tree::Node& c : n.children) list_files(c, path + "/" + c.name, out);
}

// Removes `rel` (a '/'-separated path under `dir`, ASCII case ignored), noting its files.
void drop(tree::Node& dir, const std::string& game_prefix, const std::string& rel, std::vector<std::string>& left_out) {
    std::size_t slash = rel.rfind('/');
    tree::Node* parent = slash == std::string::npos ? &dir : walk(dir, rel.substr(0, slash));
    if (!parent) return;
    const std::string name = slash == std::string::npos ? rel : rel.substr(slash + 1);
    for (auto it = parent->children.begin(); it != parent->children.end(); ++it) {
        if (!unicode::ascii_iequals(it->name, name)) continue;
        list_files(*it, game_prefix + rel.substr(0, slash == std::string::npos ? 0 : slash + 1) + it->name, left_out);
        parent->children.erase(it);
        return;
    }
}

} // namespace

bool packed(const tree::Source& source) {
    return lz4pack::is_packed(source.root()) || zstdpack::is_packed(source.root());
}

Result<Merged> merge(const tree::Source& base, const tree::Source& update) {
    ALEMBIC_ASSIGN(GameInfo game, game_info(base, "the input"));
    ALEMBIC_ASSIGN(GameInfo upd, game_info(update, "the update"));
    using ffpfsc::Platform;
    if (game.platform != Platform::unknown && upd.platform != Platform::unknown && game.platform != upd.platform)
        return make_error(Errc::invalid_argument, std::string("the update is for the ") +
                                                      (upd.platform == Platform::ps4 ? "PS4" : "PS5") + " and the game for the " +
                                                      (game.platform == Platform::ps4 ? "PS4" : "PS5"));
    if (!game.title_id.empty() && !upd.title_id.empty() && game.title_id != upd.title_id)
        return make_error(Errc::invalid_argument, "the update is for " + upd.title_id + ", not for " + game.title_id);

    Merged m;
    m.ps4 = game.ps4;
    m.title_id = game.title_id.empty() ? upd.title_id : game.title_id;
    m.base_version = game.version;
    m.update_version = upd.version;
    if (!game.version.empty() && !upd.version.empty() && upd.version.size() == game.version.size() && upd.version < game.version)
        m.warnings.push_back("the update (" + upd.version + ") is older than the game (" + game.version + ")");
    else if (!game.version.empty() && upd.version == game.version)
        m.warnings.push_back("the update has the game's own version (" + game.version + "): is it the update?");

    auto overlay = std::make_unique<Overlay>(base, update);
    overlay->root_ = overlay->copy(base, base.root());
    tree::Node* root = walk(overlay->root_, game.rel);
    if (!root) return make_error(Errc::invalid_argument, "the game's folder went missing");
    const std::string prefix = game.rel.empty() ? std::string() : game.rel + "/";

    // What belongs only to the update or the dumper (PS4), and the AMPR index
    // (it lists the game's files; outputs make one again).
    std::vector<std::string> left_out_paths = {"ampr_emu.index"};
    if (game.ps4)
        left_out_paths.insert(left_out_paths.end(),
                              {"sce_sys/app", "sce_sys/changeinfo", "sce_discmap.plt", "sce_discmap_patch.plt", "decrypted"});
    auto skip = [&](const std::string& rel) {
        for (const std::string& p : left_out_paths)
            if (unicode::ascii_iequals(rel, p)) return true;
        return false;
    };
    overlay->lay_over(*root, *upd.root, m, "", prefix, skip);

    // PS4: an update's trophy file that is not a plain TRP gives way to the
    // game's (issue #13): the console refuses to start a game with one.
    const tree::Node* upd_sce = tree::find_child_icase(*upd.root, "sce_sys");
    const tree::Node* upd_trophy = upd_sce ? tree::find_child_icase(*upd_sce, "trophy") : nullptr;
    if (game.ps4 && upd_trophy) {
        const tree::Node* sce = tree::find_child_icase(*game.root, "sce_sys");
        const tree::Node* trophy = sce ? tree::find_child_icase(*sce, "trophy") : nullptr;
        tree::Node* merged = walk(*root, "sce_sys/trophy");
        for (const tree::Node& t : upd_trophy->children) {
            if (t.is_directory || t.name.size() < 4 || !unicode::ascii_iequals(t.name.substr(t.name.size() - 4), ".trp")) continue;
            if (trp_file(update, t)) continue;
            const tree::Node* mine = trophy ? tree::find_child_icase(*trophy, t.name) : nullptr;
            tree::Node* target = merged ? child(*merged, t.name) : nullptr;
            if (mine && !mine->is_directory && target && trp_file(base, *mine)) {
                overlay->set(*target, Overlay::File{&base, mine, nullptr}, mine->size);
                target->name = mine->name;
                target->mtime = mine->mtime;
                m.kept_base.push_back(prefix + "sce_sys/trophy/" + mine->name);
            } else {
                m.warnings.push_back("the update's sce_sys/trophy/" + t.name +
                                     " is not a plain trophy file (encrypted?) and the game has no plain one to keep: "
                                     "the console will refuse to start the game");
            }
        }
    }

    // The same left out of the game's side.
    for (const std::string& p : left_out_paths) drop(*root, prefix, p, m.left_out);
    if (game.ps4) {
        // The param.json Alembic adds to a PS4 game's images: made again from
        // the merged param.sfo (ffpfsc::with_ps4_param_json; packages have none).
        std::vector<std::string> regenerated;
        drop(*root, prefix, "sce_sys/param.json", regenerated);
        // The game's param.sfo, with the update's version.
        const tree::Node* sfo_node = tree::find_child_icase(*game.root, "sce_sys");
        sfo_node = sfo_node ? tree::find_child_icase(*sfo_node, "param.sfo") : nullptr;
        if (!sfo_node) return make_error(Errc::invalid_argument, "the game has no sce_sys/param.sfo");
        ALEMBIC_ASSIGN(std::vector<std::uint8_t> data, read_small(base, *sfo_node, 1 << 20));
        ALEMBIC_ASSIGN(sfo::Document doc, sfo::Document::read(data));
        if (!upd.version.empty() && upd.version != game.version) {
            const sfo::Value* v = doc.find("APP_VER");
            doc.set_text("APP_VER", upd.version, v ? v->max_length : 8);
        }
        std::vector<std::uint8_t> out = doc.serialize();
        tree::Node* sce = child(*root, "sce_sys");
        tree::Node* target = sce ? child(*sce, "param.sfo") : nullptr;
        if (!target) return make_error(Errc::invalid_argument, "the merged game has no sce_sys/param.sfo");
        const std::uint64_t size = out.size();
        overlay->set(*target, Overlay::File{nullptr, nullptr, std::make_shared<MemoryBytes>(std::move(out))}, size);
        target->name = sfo_node->name;
        target->mtime = sfo_node->mtime;
    }
    std::sort(m.left_out.begin(), m.left_out.end());
    m.left_out.erase(std::unique(m.left_out.begin(), m.left_out.end()), m.left_out.end());
    m.tree = std::move(overlay);
    return m;
}

} // namespace alembic::game_update
