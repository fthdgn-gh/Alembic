// SPDX-License-Identifier: GPL-3.0-or-later
#include "runner.hpp"
#include "netfs.hpp"
#include "pkg_sources.hpp"
#include "deps.hpp"
#include "fs_ops.hpp"
#include "game_meta.hpp"
#include "games.hpp"
#include "images.hpp"
#include "platform.hpp"
#include "smp.hpp"
#include "served_packages.hpp"
#include "streamed_package.hpp"
#include "update.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

#include "alembic/ampr_emu.hpp"
#include "alembic/convert.hpp"
#include "alembic/crypto.hpp"
#include "alembic/kraken.hpp"
#include "alembic/ffpfsc.hpp"
#include "alembic/fself.hpp"
#include "alembic/lz4pack.hpp"
#include "alembic/zstdpack.hpp"
#include "alembic/resume.hpp"
#include "alembic/sha256.hpp"

namespace alembic::engine {

namespace {

// Paths from the page and the command line: '/' between parts (Windows may
// send '\\'), no trailing '/' except for "/" and "C:/".
std::string strip_slashes(std::string p) { return without_trailing_slashes(portable_path(std::move(p))); }

std::string extension_for(convert::Format f) {
    switch (f) {
    case convert::Format::exfat: return ".exfat";
    case convert::Format::ffpfsc: return ".ffpfsc";
    case convert::Format::ffpkg: return ".ffpkg";
    case convert::Format::ffpfs: return ".ffpfs";
    case convert::Format::fpkg: return ".pkg";
    case convert::Format::folder: return "/";
    }
    return "";
}

Result<convert::Format> target_format(const JobSpec& spec) {
    if (!spec.to.empty()) {
        auto f = convert::parse_format(spec.to);
        if (!f) return make_error(Errc::invalid_argument, "to must be folder, exfat, ffpkg, ffpfs, ffpfsc or fpkg");
        return *f;
    }
    if (spec.output.empty()) return make_error(Errc::invalid_argument, "give an output path or a target format (to)");
    auto f = convert::guess_output_format(spec.output);
    if (!f) return make_error(Errc::invalid_argument, "cannot tell the output format from its name; set to");
    return *f;
}

} // namespace

std::size_t mount_name_limit(const std::string& output) {
    auto ends = [&](const char* ext) {
        std::size_t n = std::char_traits<char>::length(ext);
        if (output.size() < n) return false;
        for (std::size_t i = 0; i < n; ++i) {
            char c = output[output.size() - n + i];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
            if (c != ext[i]) return false;
        }
        return true;
    };
    constexpr std::size_t kMountPointMax = 87; // MNAMELEN 88 with the NUL
    constexpr std::size_t kHash = 9;           // "_%08x"
    if (ends(".ffpfsc")) return kMountPointMax - std::char_traits<char>::length("/mnt/shadowmnt/pfsc/") - kHash; // 58
    if (ends(".exfat") || ends(".ffpkg") || ends(".ffpfs"))
        return kMountPointMax - std::char_traits<char>::length("/mnt/shadowmnt/") - kHash; // 63
    return 0;
}

std::string mount_name_warning(const std::string& output) {
    std::size_t limit = mount_name_limit(output);
    if (!limit) return "";
    std::string name = output.substr(output.rfind('/') + 1);
    std::size_t dot = name.rfind('.');
    std::size_t length = dot == std::string::npos ? name.size() : dot;
    if (length <= limit) return "";
    return "ShadowMount+ cannot mount this image: its name takes " + std::to_string(length) +
           " bytes before the extension, at most " + std::to_string(limit) +
           " work (a letter outside A-Z takes 2 to 4)";
}

std::string shorten_name(const std::string& name, std::size_t limit) {
    if (name.size() <= limit) return name;
    auto is_alpha = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
    std::string title, version, tag;
    for (std::size_t i = 0; i + 9 <= name.size() && title.empty(); ++i) {
        bool ok = (i == 0 || !is_alpha(name[i - 1]));
        for (std::size_t k = 0; ok && k < 9; ++k) ok = k < 4 ? is_alpha(name[i + k]) : is_digit(name[i + k]);
        if (ok && (i + 9 == name.size() || !is_digit(name[i + 9]))) title = name.substr(i, 9);
    }
    // -A0100-V0100 (app and version numbers in package names)
    for (std::size_t i = 0; i + 12 <= name.size(); ++i) {
        if (name[i] == '-' && name[i + 1] == 'A' && name[i + 6] == '-' && name[i + 7] == 'V') {
            bool ok = true;
            for (std::size_t k : {2u, 3u, 4u, 5u, 8u, 9u, 10u, 11u}) ok = ok && is_digit(name[i + k]);
            if (ok) version = name.substr(i, 12);
        }
    }
    for (const char* t : {"-lz4", "-zstd", "-unpacked"}) {
        std::size_t n = std::char_traits<char>::length(t);
        if (name.size() >= n && name.compare(name.size() - n, n, t) == 0) tag = t;
    }
    std::string candidate = title.empty() ? "" : title + version + tag;
    if (!candidate.empty() && candidate.size() <= limit) return candidate;
    // Keep the tag, cut the rest.
    std::string body = name.substr(0, name.size() - tag.size());
    std::size_t keep = limit > tag.size() ? limit - tag.size() : limit;
    // Not inside a UTF-8 character.
    while (keep > 0 && keep < body.size() && (static_cast<unsigned char>(body[keep]) & 0xC0) == 0x80) --keep;
    return body.substr(0, keep) + (limit > tag.size() ? tag : "");
}

Result<std::string> resolve_target(const JobSpec& spec) {
    if (spec.kind != "convert") return std::string();
    ALEMBIC_ASSIGN(convert::Format f, target_format(spec));
    switch (f) {
    case convert::Format::folder: return std::string("folder");
    case convert::Format::exfat: return std::string("exfat");
    case convert::Format::ffpkg: return std::string("ffpkg");
    case convert::Format::ffpfs: return std::string("ffpfs");
    case convert::Format::fpkg: return std::string("fpkg");
    default: return std::string("ffpfsc");
    }
}

Result<std::string> resolve_output(const JobSpec& spec) {
    if (!spec.output.empty() || spec.kind != "convert") return spec.output;
    ALEMBIC_ASSIGN(convert::Format to, target_format(spec));
    std::string input = strip_slashes(spec.input);
    std::size_t slash = input.rfind('/');
    std::string dir = slash == std::string::npos ? "." : input.substr(0, slash);
    if (!spec.output_dir.empty()) dir = strip_slashes(spec.output_dir);
    std::string out;
    if (!spec.output_name.empty()) {
        out = dir + "/" + spec.output_name;
        if (to == convert::Format::folder) out += "/";
    } else {
        std::string name = slash == std::string::npos ? input : input.substr(slash + 1);
        if (!is_directory(input)) {
            std::size_t dot = name.rfind('.');
            if (dot != std::string::npos && dot > 0) name = name.substr(0, dot);
        }
        // A hidden source (".name", which ShadowMount+ skips) gives a visible output.
        if (std::size_t shown = name.find_first_not_of('.'); shown != std::string::npos) name = name.substr(shown);
        // Switching packs or unpacking: the old pack tag goes (game-lz4 -> game-zstd).
        // So does a clean package's, whose packs are unpacked.
        const bool clean_pkg = to == convert::Format::fpkg && !spec.keep_ampr_emu && !spec.lz4;
        if (spec.lz4 || spec.zstd || spec.lz4_unpack || spec.zstd_unpack || clean_pkg)
            for (const char* tag : {"-lz4", "-zstd"}) {
                const std::size_t n = std::char_traits<char>::length(tag);
                if (name.size() > n && name.compare(name.size() - n, n, tag) == 0) name.resize(name.size() - n);
            }
        if (spec.lz4) name += "-lz4";
        if (spec.zstd) name += "-zstd";
        if ((spec.lz4_unpack || spec.zstd_unpack) && !clean_pkg) name += "-unpacked"; // a clean package is just the game
        if (!spec.update.empty()) name += "-updated"; // the game with its update merged in
        // Default names stay mountable by ShadowMount+.
        if (std::size_t limit = mount_name_limit(extension_for(to))) name = shorten_name(name, limit);
        out = (dir == "/" ? "" : dir) + "/" + name + extension_for(to);
    }
    if (strip_slashes(out) == input) return make_error(Errc::invalid_argument, "the output would replace the input");
    return out;
}

std::vector<std::string> EngineConfig::shared_roots() const {
    std::vector<std::string> out;
    for (const std::string& r : roots)
        if (platform::root_available(strip_slashes(r))) out.push_back(strip_slashes(r));
    return out;
}

std::vector<std::string> EngineConfig::available_roots() const {
    std::vector<std::string> out = shared_roots();
    // "/" itself: Files lists it as one more drive, "File system root".
    if (whole_filesystem && whole_filesystem->load() && whole_filesystem_supported()) out.push_back("/");
    return out;
}

bool whole_filesystem_supported() {
#ifdef _WIN32
    return false;
#else
    return true;
#endif
}

std::string EngineConfig::zstd_runtime_path() const {
    return state_dir + "/" + find_dependency("ampr_runtime_ng")->files[0].path;
}

std::string EngineConfig::emulator_path(const std::string& emulator_id) const {
    const Dependency* dep = emulator_id.empty() ? nullptr : find_dependency(emulator_id);
    if (!dep || dep->group != kAmprRuntimeGroup || !runtime_override.empty()) return runtime_path();
    return state_dir + "/" + dep->files[0].path;
}

std::string EngineConfig::runtime_path() const {
    if (!runtime_override.empty()) return runtime_override;
    const Dependency* dep = ampr_runtime_in_use(state_dir);
    if (!dep) dep = find_dependency(kAmprRuntimeGroup);
    return state_dir + "/" + dep->files[0].path;
}

bool path_allowed(const std::string& path, const std::vector<std::string>& roots) {
    if (!is_absolute_path(path) || path.find('\\') != std::string::npos) return false;
    // Another engine's files ("/peer/<id>/..."): that engine keeps to its own
    // shared folders, and only a paired engine gets an answer.
    const bool elsewhere = is_mounted(path);
    std::size_t start = 0;
    while (start <= path.size()) {
        std::size_t end = path.find('/', start);
        if (end == std::string::npos) end = path.size();
        std::string_view part(path.data() + start, end - start);
        if (part == "." || part == "..") return false;
        start = end + 1;
    }
    if (elsewhere) return true;
    for (const std::string& r : roots) {
        std::string root = strip_slashes(r);
        if (root == "/") return true;
        if (is_within(path, root)) return true; // without case on Windows
    }
    return false;
}

bool input_allowed(const std::string& path, const std::vector<std::string>& roots) {
    return path_allowed(path, roots) || convert::is_provided(path);
}

bool output_allowed(const std::string& path, const std::vector<std::string>& roots) {
    return path_allowed(path, roots) || convert::is_output_provided(path);
}

namespace {

std::string checkpoint_path(const std::string& output, const EngineConfig& config) {
    std::uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned char c : output) h = (h ^ c) * 0x100000001b3ULL;
    char buf[24];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
    return config.state_dir + "/resume/" + buf + ".json";
}

// What must not change between a checkpoint and the run that continues it.
std::string fingerprint(const JobSpec& spec, const std::string& output, const EngineConfig& config) {
    std::string input = strip_slashes(spec.input);
    PathStat st = stat_path(input);
    // A shared file's path names its size and time already.
    if (st.kind == PathKind::missing && !convert::is_provided(input)) return "";
    JsonValue v = JsonValue::object();
    v.set("layout", static_cast<std::int64_t>(resume::kLayoutVersion));
    v.set("input", input);
    v.set("input_size", static_cast<std::int64_t>(st.size));
    v.set("input_mtime", st.mtime);
    v.set("output", output);
    v.set("to", spec.to);
    v.set("level", spec.level);
    if (spec.pkg_compression != "stored") v.set("pkg_compression", spec.pkg_compression); // older checkpoints had none
    v.set("rebuild", spec.rebuild);
    v.set("cluster_size", spec.cluster_size);
    v.set("lz4_unpack", spec.lz4_unpack);
    if (spec.zstd || spec.zstd_unpack) { // older checkpoints had neither
        v.set("zstd", spec.zstd);
        v.set("zstd_level", spec.zstd_level);
        v.set("zstd_unpack", spec.zstd_unpack);
    }
    v.set("passcode", spec.passcode);
    v.set("ampr_emu", spec.ampr_emu);
    if (spec.bc1_pictures) v.set("bc1_pictures", true); // older checkpoints had none
    if (!spec.update.empty()) { // the update merged in: the same one, unchanged
        const std::string update = strip_slashes(spec.update);
        PathStat us = stat_path(update);
        v.set("update", update);
        v.set("update_size", static_cast<std::int64_t>(us.size));
        v.set("update_mtime", us.mtime);
    }
    // Packages leave the AMPR emulator out (issue #7): a package checkpoint
    // from before may hold it, so that one starts over.
    if (auto t = target_format(spec); t.ok() && *t == convert::Format::fpkg && !spec.keep_ampr_emu && !spec.lz4)
        v.set("ampr_clean", true);
    // Packages get one PlayGo chunk (NOTES 2026-11-30): an older checkpoint
    // may hold a game's own chunks, so that one starts over.
    if (auto t = target_format(spec); t.ok() && *t == convert::Format::fpkg) {
        v.set("playgo_single", true);
        v.set("outer_plain", true); // and an unencrypted outer PFS
    }
    if (spec.decrypt_self) v.set("decrypt_self", true);
    if (spec.decrypt_self_plain) v.set("decrypt_self_plain", true);
    if (spec.lz4) {
        // Packing: its settings, and the runtime file it puts in the game.
        v.set("lz4_profile", spec.lz4_profile);
        v.set("lz4_level", spec.lz4_level);
        std::string runtime = spec.lz4_runtime.empty() ? config.runtime_path() : spec.lz4_runtime;
        v.set("lz4_runtime", runtime);
        if (PathStat rs = stat_path(runtime); rs.kind != PathKind::missing) {
            v.set("lz4_runtime_size", static_cast<std::int64_t>(rs.size));
            v.set("lz4_runtime_mtime", rs.mtime);
        }
    }
    return v.dump();
}

bool is_folder_output(const std::string& output) { return !output.empty() && output.back() == '/'; }

// The partial output's name, also for a folder (its side files use it).
std::string partial_name(const std::string& output) { return strip_slashes(output) + kPartialSuffix; }

// What a checkpoint continues: the partial file, or for a folder the folder
// itself; while packing LZ4 (pass 1) only its side file exists.
bool has_partial(const std::string& output) {
    if (is_regular_file(partial_name(output) + ".lz4")) return true;
    return is_folder_output(output) ? is_directory(output) : is_regular_file(output + kPartialSuffix);
}

Result<JsonValue> read_json_file(const std::string& path) {
    auto file = File::open(path, File::Mode::read);
    if (!file.ok()) return file.error();
    ALEMBIC_ASSIGN(std::uint64_t size, file->size());
    if (size > 1 << 20) return make_error(Errc::too_large, "too large");
    std::string text(static_cast<std::size_t>(size), '\0');
    ALEMBIC_TRY(file->read_at(0, MutableBytes(reinterpret_cast<std::uint8_t*>(text.data()), text.size())));
    return parse_json(text);
}

Status write_json_file(const std::string& path, const JsonValue& v) {
    std::string text = v.dump();
    ALEMBIC_ASSIGN(AtomicOutput out, AtomicOutput::create(path, true));
    ALEMBIC_TRY(out.file().write_at(0, Bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())));
    return out.commit();
}

} // namespace

bool keeps_progress(const JobSpec& spec) {
    if (spec.kind != "convert") return false;
    auto to = target_format(spec);
    return to.ok();
}

std::optional<CheckpointInfo> checkpoint_info(const JobSpec& spec, const EngineConfig& config) {
    if (spec.kind != "convert") return std::nullopt;
    auto output = resolve_output(spec);
    if (!output.ok() || !has_partial(*output)) return std::nullopt;
    auto v = read_json_file(checkpoint_path(*output, config));
    if (!v.ok() || (*v)["fingerprint"].str() != fingerprint(spec, *output, config)) return std::nullopt;
    CheckpointInfo info;
    info.done = static_cast<std::uint64_t>((*v)["done"].integer());
    info.total = static_cast<std::uint64_t>((*v)["total"].integer());
    return info;
}

void discard_checkpoint(const JobSpec& spec, const EngineConfig& config) {
    if (spec.kind != "convert") return;
    auto output = resolve_output(spec);
    if (!output.ok()) return;
    // A folder keeps what it has; only side files go.
    if (is_folder_output(*output)) {
        for (const char* suffix : resume::kSidecarSuffixes) (void)remove_file((partial_name(*output) + suffix));
    } else {
        resume::remove_partial(*output + kPartialSuffix);
    }
    (void)remove_file(checkpoint_path(*output, config));
}

smp::Endpoint shadowmount_endpoint(const EngineConfig& config) {
    if (!config.shadowmount_address.empty())
        if (auto e = smp::parse_endpoint(config.shadowmount_address)) return *e;
    if (!config.shadowmount_config.empty()) return smp::read_endpoint(config.shadowmount_config);
    return smp::Endpoint{};
}

namespace {

// After a conversion into something ShadowMount+ mounts: hide the source when
// asked, tell ShadowMount+ to rescan, and say when it keeps another source
// of the title (which it prefers while that one exists).
// hide_source, when the source is kept: renames it to .name, which
// ShadowMount+ does not scan. True when it did.
bool hide_source_now(const JobSpec& spec, const EngineConfig& config, JsonValue& r, std::vector<std::string>& warnings) {
    if (!spec.hide_source || spec.delete_source) return false;
    std::string input = strip_slashes(spec.input);
    std::string hidden = smp::hidden_path(input);
    if (smp::is_hidden(input)) {
        // Already hidden.
    } else if (config.needed_by_other_jobs && config.needed_by_other_jobs(input)) {
        warnings.push_back("the source was not hidden: another queued job uses it");
    } else if (path_exists(hidden)) {
        warnings.push_back("the source was not hidden: " + hidden + " already exists");
    } else if (Status moved = rename_path(input, hidden); !moved.ok()) {
        warnings.push_back("the source was not hidden: " + moved.error().message);
    } else {
        r.set("source_hidden", hidden);
        return true;
    }
    return false;
}

void shadowmount_follow_up(const JobSpec& spec, const EngineConfig& config, const std::string& title_id,
                           const std::string& output, JsonValue& r, std::vector<std::string>& warnings) {
    (void)hide_source_now(spec, config, r, warnings);
    smp::Endpoint endpoint = shadowmount_endpoint(config);
    if (!endpoint.enabled) return;
    if (!title_id.empty()) {
        auto source = smp::game_source(endpoint, title_id);
        if (source.ok() && *source && strip_slashes(**source) != strip_slashes(output) && path_exists(**source))
            r.set("smp_source", **source);
    }
    // Retry counters reset: earlier images of the title may have failed.
    r.set("smp_rescan", smp::rescan(endpoint, true).ok());
}

} // namespace

bool shadowmount_rescan(const EngineConfig& config, std::string* why) {
    smp::Endpoint endpoint = shadowmount_endpoint(config);
    Status s = endpoint.enabled ? smp::rescan(endpoint, true) : Status(make_error(Errc::unsupported, "ShadowMount+ API is not available"));
    if (!s.ok() && why) *why = s.error().message;
    return s.ok();
}

std::string shadowmount_source(const EngineConfig& config, const std::string& title_id) {
    smp::Endpoint endpoint = shadowmount_endpoint(config);
    if (!endpoint.enabled) return "";
    auto source = smp::game_source(endpoint, title_id);
    return source.ok() && *source ? strip_slashes(**source) : "";
}

// The check before the source is deleted. Both here: the files are compared
// byte by byte. Either on another engine: each side's file digests are
// worked out where its files are, both at once, and only the lists compared
// (nothing comes back over the network but the lists).
Result<convert::Comparison> check_output(const std::string& input, const std::string& output, const std::string& passcode,
                                         const EngineConfig& config, const ProgressFn& progress) {
    if (!is_mounted(input) && !is_mounted(output)) return convert::compare(input, output, passcode, progress);
    struct Side {
        std::string path;
        std::atomic<std::uint64_t> done{0}, total{0};
        std::atomic<bool> finished{false};
        std::optional<Result<std::vector<convert::FileDigest>>> result;
        std::thread thread;
    };
    std::atomic<bool> stop{false};
    Side sides[2];
    sides[0].path = input;
    sides[1].path = output;
    for (Side& side : sides) {
        side.thread = std::thread([&side, &stop, &config, passcode] {
            ProgressFn p = [&](const ProgressEvent& e) {
                side.done = e.done;
                side.total = e.total;
                return !stop.load();
            };
            if (is_mounted(side.path))
                side.result = config.digest_elsewhere ? config.digest_elsewhere(side.path, passcode, p)
                                                      : Result<std::vector<convert::FileDigest>>(make_error(Errc::unsupported, "no way to reach " + side.path));
            else side.result = convert::digest_tree(side.path, passcode, p);
            side.finished = true;
        });
    }
    while (!(sides[0].finished && sides[1].finished)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (progress && !progress({"Comparing", sides[0].done + sides[1].done, sides[0].total + sides[1].total})) stop = true;
    }
    for (Side& side : sides) side.thread.join();
    if (stop) return make_error(Errc::cancelled, "cancelled");
    for (Side& side : sides)
        if (!side.result->ok()) return side.result->error();
    convert::Comparison cmp = convert::compare_digests(**sides[0].result, **sides[1].result);
    return cmp;
}

namespace {
// The game's icon0.png for the installer's download item: its URL under the
// package's token (or a token of its own), or "" when the game has none.
std::string installer_icon(GameMetaCache& cache, const std::string& game, const std::string& token,
                           const EngineConfig& config) {
    auto png = cache.icon(game);
    if (!png.ok() || png->empty()) return {};
    return "http://127.0.0.1:" + std::to_string(config.http_port) + "/pkg-source/" +
           pkg_sources::add_icon(std::move(*png), token) + ".png";
}

Status install_then_remove(const std::string& package, const EngineConfig& config, const ProgressFn& progress, JsonValue& r,
                           bool keep);
Result<JsonValue> run_streamed_install(const JobSpec& spec, const std::string& input, const EngineConfig& config,
                                       const ProgressFn& progress);
Result<JsonValue> run_serve_package(const JobSpec& spec, const EngineConfig& config, const ProgressFn& progress);
Result<JsonValue> run_remote_install(const JobSpec& spec, const std::string& input, const EngineConfig& config,
                                     const ProgressFn& progress);
void drop_backports(const JobSpec& spec, const std::string& title_id, const EngineConfig& config, JsonValue& r);
void hide_installed_source(const JobSpec& spec, const EngineConfig& config, JsonValue& r);
}

Result<JsonValue> run_conversion(const JobSpec& spec, const EngineConfig& config, const ProgressFn& progress) {
    ALEMBIC_ASSIGN(convert::Format to, target_format(spec));
    ALEMBIC_ASSIGN(std::string output, resolve_output(spec));
    if (!input_allowed(strip_slashes(spec.input), config.available_roots()) || !output_allowed(strip_slashes(output), config.available_roots()))
        return make_error(Errc::invalid_argument, "the input and output must be inside the allowed folders");
    if (!spec.update.empty() && !input_allowed(strip_slashes(spec.update), config.available_roots()))
        return make_error(Errc::invalid_argument, "the update must be inside the allowed folders");

    convert::Options options;
    options.rebuild = spec.rebuild;
    options.overwrite = spec.overwrite;
    if (!spec.passcode.empty()) options.passcode = spec.passcode;
    if (spec.cluster_size) options.exfat.cluster_size = spec.cluster_size;
    options.ffpfsc.compression.level = spec.level;
    options.ffpfsc.compression.threads = config.threads;
    options.lz4_unpack = spec.lz4_unpack;
    options.zstd_unpack = spec.zstd_unpack;
    options.bc1_pictures = spec.bc1_pictures;
    options.keep_ampr_emulator = spec.keep_ampr_emu;
    if (!spec.update.empty()) options.update = strip_slashes(spec.update);
    // A running game's tree: the system unmounts it as soon as the game
    // closes, and a file still open in it then restarts the console (the
    // shell aborts on the failed unmount). So files are opened per read, and
    // the moment the game's process ends nothing is opened any more.
    auto closing = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<void> exit_watch;
    if (!spec.game.empty()) {
        options.input_closing = closing;
        const int pid = platform::game_process(spec.game);
        if (pid > 0) exit_watch = platform::watch_process_exit(pid, [closing] { closing->store(true); });
    }
    if (spec.decrypt_self) {
        std::string why;
        options.decrypt_self = platform::self_decryptor(&why);
        if (!options.decrypt_self) return make_error(Errc::unsupported, why.empty() ? "decrypting executables is not available here" : why);
        if (!spec.game.empty())
            options.decrypt_self = [closing, decrypt = std::move(options.decrypt_self)](
                                       const std::string& path, const self_extract::Segment& seg) -> Result<std::vector<std::uint8_t>> {
                if (closing->load()) return make_error(Errc::cancelled, "the game is closing");
                return decrypt(path, seg);
            };
        if (spec.decrypt_self_plain) options.decrypt_self_signing = self_extract::Signing::plain;
        // A running game's display metadata (param.json, icon, pics) is in
        // /user/appmeta, not the mounted tree: fold it into sce_sys so the dump
        // is identified and can launch (as ps5-app-dumper does). The title ID
        // is the mount folder's name before "-app0".
        std::string id = base_name(strip_slashes(spec.input));
        if (auto cut = id.find("-app0"); cut != std::string::npos) id.erase(cut);
        if (!id.empty())
            for (const std::string& dir : {"/user/appmeta/" + id, "/system_data/priv/appmeta/" + id}) {
                auto entries = list_directory_entries(dir);
                if (!entries.ok()) continue;
                for (const DirEntry& e : *entries) {
                    if (e.stat.is_directory()) continue;
                    const bool have = std::any_of(options.sce_sys_files.begin(), options.sce_sys_files.end(),
                                                  [&](const auto& f) { return f.first == e.name; });
                    if (have) continue; // /user/appmeta wins over /system_data
                    auto f = File::open(dir + "/" + e.name, File::Mode::read);
                    if (f.ok()) options.sce_sys_files.emplace_back(e.name, std::make_shared<File>(std::move(*f)));
                }
            }
    }
    options.fpkg.keys_folder = config.state_dir + "/keys"; // the fpkg_keys component
    if (spec.pkg_compression == "kraken") options.fpkg.compression = fpkg::build::Compression::kraken;
    options.fpkg_ps4.keys_file = config.state_dir + "/keys/ps4/Keys.cs"; // the ps4_keys component
    options.fpkg.license_keys_file = options.fpkg_ps4.keys_file;          // PS5 packages' licence too
    if (!spec.seed.empty()) {
        std::array<std::uint8_t, 16> seed{};
        for (std::size_t i = 0; i < 16; ++i) seed[i] = static_cast<std::uint8_t>(std::stoul(spec.seed.substr(2 * i, 2), nullptr, 16));
        options.fpkg.seed = seed;
    }

    // The AMPR emulator, from the runtime component (missing_dependencies
    // asks for it when the game needs it).
    if (!spec.lz4 && !spec.zstd && spec.ampr_emu != "off" && to != convert::Format::fpkg && is_regular_file(config.runtime_path())) {
        ALEMBIC_ASSIGN(File file, File::open(config.runtime_path(), File::Mode::read));
        options.ampr_emulator = std::make_shared<File>(std::move(file));
        options.ampr_emulator_always = spec.ampr_emu == "always";
    }

    if (spec.zstd) {
        zstdpack::PackOptions pack;
        pack.level = spec.zstd_level;
        pack.workers = config.threads;
        // Pass 1's frames wait next to the output (about the packs' size), so
        // pass 2 copies them instead of compressing again; the state folder
        // when the output is not a local path (a network server, say).
        const std::string out = strip_slashes(output);
        const std::string out_dir = out.substr(0, out.rfind('/'));
        // Not on another engine or a server: the scratch file would cross the network twice.
        const bool here = !is_mounted(out) && !netfs::Servers::handles(out) && !convert::is_output_provided(out);
        pack.spill_path = here && !out_dir.empty() && is_directory(out_dir) ? partial_name(output) + ".zstd-frames"
                                                                            : config.state_dir + "/zstd-frames.tmp";
        // ampr-emu-ng's runtime; without it the game must already ship one
        // (missing_dependencies asks for the component otherwise).
        if (is_regular_file(config.zstd_runtime_path())) {
            ALEMBIC_ASSIGN(File file, File::open(config.zstd_runtime_path(), File::Mode::read));
            pack.runtime_module = std::make_shared<File>(std::move(file));
        }
        options.zstd = std::move(pack);
    }

    JsonValue profile_json;
    if (spec.lz4) {
        if (progress && !progress({"Choosing LZ4 profile", 0, 0})) return make_error(Errc::cancelled, "cancelled");
        ALEMBIC_ASSIGN(convert::Input input, convert::open(spec.input, options.passcode));
        lz4pack::ProfileRequest request;
        request.profile = spec.lz4_profile.empty() ? "auto" : spec.lz4_profile;
        request.level = spec.lz4_level;
        // A zstd-packed game is switched to LZ4 packs: the profile is chosen
        // from its files, not from its packs.
        std::unique_ptr<tree::Source> zstd_unpacked;
        if (zstdpack::is_packed(input.tree->root())) {
            ALEMBIC_ASSIGN(zstd_unpacked, zstdpack::unpack(*input.tree));
        }
        ALEMBIC_ASSIGN(lz4pack::ProfileChoice choice,
                       lz4pack::choose_profile(zstd_unpacked ? *zstd_unpacked : *input.tree, request));
        lz4pack::PackOptions pack;
        pack.config = std::move(choice.config);
        pack.config.workers = config.threads;
        std::string runtime = spec.lz4_runtime.empty() ? config.runtime_path() : spec.lz4_runtime;
        if (!runtime.empty() && is_regular_file(runtime)) {
            ALEMBIC_ASSIGN(File file, File::open(runtime, File::Mode::read));
            pack.runtime_module = std::make_shared<File>(std::move(file));
        } else if (!spec.lz4_runtime.empty()) {
            return make_error(Errc::invalid_argument, "the LZ4 runtime file does not exist: " + spec.lz4_runtime);
        }
        options.lz4 = std::move(pack);
        profile_json = JsonValue::object();
        profile_json.set("name", choice.name);
        profile_json.set("description", choice.description);
        profile_json.set("tested", choice.tested);
        JsonValue notes = JsonValue::array();
        for (const std::string& n : choice.notes) notes.push(n);
        profile_json.set("notes", std::move(notes));
    }

    // Resumable outputs write into a partial file and save checkpoints; a
    // checkpoint from an earlier run of the same job is continued.
    resume::Session session;
    std::uint64_t last_done = 0, last_total = 0;
    ProgressFn tracked = [&](const ProgressEvent& e) {
        last_done = e.done;
        last_total = e.total;
        if (closing->load()) return false; // its game closed: stop, keeping the checkpoint
        return !progress || progress(e);
    };
    const std::string cp_path = checkpoint_path(output, config);
    const std::string fp = fingerprint(spec, output, config);
    // The partial output and its side files (a folder output has only the latter).
    auto drop_partial = [&] {
        resume::remove_partial(session.partial_path);
        if (is_folder_output(output))
            for (const char* suffix : resume::kSidecarSuffixes) (void)remove_file((partial_name(output) + suffix));
    };
    if (spec.kind == "convert" && !fp.empty()) {
        if (!is_folder_output(output)) session.partial_path = output + kPartialSuffix;
        auto saved = read_json_file(cp_path);
        if (saved.ok() && (*saved)["fingerprint"].str() == fp && has_partial(output)) {
            resume::State state;
            for (const auto& [k, v] : (*saved)["state"].fields()) state[k] = static_cast<std::uint64_t>(v.integer());
            session.from = std::move(state);
        } else {
            drop_partial();
            (void)remove_file(cp_path);
        }
        session.save = [&](const resume::State& state) -> Status {
            JsonValue v = JsonValue::object(), st = JsonValue::object();
            for (const auto& [k, n] : state) st.set(k, static_cast<std::int64_t>(n));
            v.set("fingerprint", fp);
            v.set("partial", session.partial_path);
            v.set("state", std::move(st));
            v.set("done", static_cast<std::int64_t>(last_done));
            v.set("total", static_cast<std::int64_t>(last_total));
            v.set("saved", unix_now());
            ALEMBIC_TRY(make_parent_directories(cp_path));
            return write_json_file(cp_path, v);
        };
        options.resume = &session;
    }
    bool resumed = session.from.has_value();
    std::optional<Result<convert::Report>> result;
    result.emplace(convert::run(spec.input, output, to, options, tracked));
    if (!result->ok() && resumed && result->error().code == Errc::invalid_data &&
        result->error().message.find("checkpoint") != std::string::npos) {
        // The partial file or checkpoint is unusable: start over.
        drop_partial();
        (void)remove_file(cp_path);
        session.from.reset();
        resumed = false;
        result.emplace(convert::run(spec.input, output, to, options, tracked));
    }
    Result<convert::Report>& ran = *result;
    if (ran.ok() || ran.error().code != Errc::cancelled) {
        // Done, or failed for good: a retry starts from a clean slate unless
        // it failed after a checkpoint (a full disk, a pulled drive).
        if (ran.ok() || !is_regular_file(cp_path)) {
            drop_partial();
            (void)remove_file(cp_path);
        }
    }
    if (!ran.ok()) return ran.error();
    convert::Report report = std::move(*ran);
    JsonValue r = JsonValue::object();
    r.set("from", convert::name(report.from));
    r.set("to", convert::name(report.to));
    r.set("output", output);
    r.set("method", report.method);
    if (resumed) r.set("resumed", true);
    if (!report.detail.empty()) r.set("detail", report.detail);
    if (report.ampr_emulator_added) r.set("ampr_emulator", report.ampr_emulator_path);
    if (!report.ampr_removed.empty()) {
        JsonValue paths = JsonValue::array();
        for (const std::string& p : report.ampr_removed) paths.push(p);
        r.set("ampr_removed", std::move(paths));
    }
    if (!report.runtime_removed.empty()) {
        JsonValue paths = JsonValue::array();
        for (const std::string& p : report.runtime_removed) paths.push(p);
        r.set("runtime_removed", std::move(paths));
    }
    if (!report.fake_signed.empty()) {
        JsonValue paths = JsonValue::array();
        for (const std::string& p : report.fake_signed) paths.push(p);
        r.set("fake_signed", std::move(paths));
    }
    if (!report.bc1_pictures.empty()) {
        JsonValue b = JsonValue::object(), paths = JsonValue::array();
        for (const std::string& p : report.bc1_pictures) paths.push(p);
        b.set("paths", std::move(paths));
        b.set("saved", report.bc1_saved);
        r.set("bc1_pictures", std::move(b));
    }
    if (!report.decrypted_self.empty()) {
        JsonValue paths = JsonValue::array();
        for (const std::string& p : report.decrypted_self) paths.push(p);
        r.set("decrypted_self", std::move(paths));
    }
    if (!report.sce_sys_added.empty()) {
        JsonValue paths = JsonValue::array();
        for (const std::string& p : report.sce_sys_added) paths.push(p);
        r.set("sce_sys_added", std::move(paths));
    }
    if (report.update) {
        JsonValue u = JsonValue::object(), left = JsonValue::array(), kept = JsonValue::array();
        u.set("base_version", report.update->base_version);
        u.set("update_version", report.update->update_version);
        u.set("replaced", report.update->replaced);
        u.set("added", report.update->added);
        for (const std::string& p : report.update->left_out) left.push(p);
        for (const std::string& p : report.update->kept_base) kept.push(p);
        u.set("left_out", std::move(left));
        u.set("kept_base", std::move(kept));
        r.set("update", std::move(u));
    }
    if (!report.title_id.empty()) r.set("title_id", report.title_id);
    if (!report.warnings.empty()) {
        JsonValue warnings = JsonValue::array();
        for (const std::string& w : report.warnings) warnings.push(w);
        r.set("warnings", std::move(warnings));
    }
    if (is_regular_file(output)) {
        auto file = File::open(output, File::Mode::read);
        if (file.ok()) {
            auto size = file->size();
            if (size.ok()) r.set("output_bytes", *size);
        }
    }
    if (report.lz4) {
        const lz4pack::PackStats& st = *report.lz4;
        JsonValue l = JsonValue::object();
        l.set("profile", std::move(profile_json));
        l.set("files_total", st.files_total);
        l.set("files_packed", st.files_packed);
        l.set("files_auto_loose", st.files_auto_loose);
        l.set("packed_bytes", st.logical_bytes);
        l.set("volume_bytes", st.volume_bytes);
        l.set("loose_bytes", st.loose_bytes);
        l.set("volumes", st.volumes);
        JsonValue warnings = JsonValue::array();
        for (const std::string& w : st.warnings) warnings.push(w);
        l.set("warnings", std::move(warnings));
        r.set("lz4", std::move(l));
    }
    if (report.zstd) {
        const zstdpack::PackStats& st = *report.zstd;
        JsonValue z = JsonValue::object();
        z.set("level", spec.zstd_level);
        z.set("files_total", st.files_total);
        z.set("files_packed", st.files_packed);
        z.set("packed_bytes", st.logical_bytes);
        z.set("volume_bytes", st.volume_bytes);
        z.set("loose_bytes", st.loose_bytes);
        z.set("volumes", st.volumes);
        JsonValue warnings = JsonValue::array();
        for (const std::string& w : st.warnings) warnings.push(w);
        z.set("warnings", std::move(warnings));
        r.set("zstd", std::move(z));
    }

    if (spec.install_after) {
        if (to != convert::Format::fpkg) return make_error(Errc::invalid_argument, "only a package can be installed");
        std::string title_id; // read before the package goes
        if (spec.remove_backport)
            if (auto m = GameMetaCache(config.state_dir).meta(output); m.ok()) title_id = m->title_id;
        ALEMBIC_TRY(install_then_remove(output, config, progress, r, spec.keep_package));
        drop_backports(spec, title_id, config, r);
        hide_installed_source(spec, config, r);
    }
    if (spec.delete_source) {
        if (spec.verify) {
            ALEMBIC_ASSIGN(convert::Comparison cmp, check_output(spec.input, output, options.passcode, config, progress));
            // Packing adds the runtime when the game had none.
            std::vector<std::string> extra;
            for (const std::string& p : cmp.only_in_b)
                if (!(spec.lz4 && p == lz4pack::kRuntimeRelativePath) && !(spec.zstd && p == zstdpack::kRuntimeRelativePath) &&
                    p != report.ampr_emulator_path &&
                    std::find(report.sce_sys_added.begin(), report.sce_sys_added.end(), p) == report.sce_sys_added.end())
                    extra.push_back(p);
            // Fake-signed executables are SELFs, BC1 pictures smaller, and
            // decrypted executables plain ELFs now, all by design.
            std::erase_if(cmp.different, [&](const std::string& p) {
                return std::find(report.fake_signed.begin(), report.fake_signed.end(), p) != report.fake_signed.end() ||
                       std::find(report.bc1_pictures.begin(), report.bc1_pictures.end(), p) != report.bc1_pictures.end() ||
                       std::find(report.decrypted_self.begin(), report.decrypted_self.end(), p) != report.decrypted_self.end();
            });
            // A clean package leaves the AMPR emulator out (issue #7), and an
            // Unreal game's runtime saved/ folders.
            std::erase_if(cmp.only_in_a, [&](const std::string& p) {
                return std::find(report.ampr_removed.begin(), report.ampr_removed.end(), p) != report.ampr_removed.end() ||
                       std::find(report.runtime_removed.begin(), report.runtime_removed.end(), p) != report.runtime_removed.end();
            });
            // A package build writes its own sce_sys/playgo-chunk.dat (as ProsperoPkgTool does).
            if (to == convert::Format::fpkg)
                cmp.different.erase(std::remove_if(cmp.different.begin(), cmp.different.end(),
                                                   [](const std::string& p) { return p == "sce_sys/playgo-chunk.dat"; }),
                                    cmp.different.end());
            JsonValue v = JsonValue::object();
            v.set("files", cmp.files);
            v.set("bytes", cmp.bytes);
            v.set("by", is_mounted(spec.input) || is_mounted(output) ? "digests" : "bytes");
            r.set("verify", std::move(v));
            if (!cmp.only_in_a.empty() || !cmp.different.empty() || !extra.empty()) {
                std::string first = !cmp.different.empty() ? "differs: " + cmp.different[0]
                                    : !cmp.only_in_a.empty() ? "missing in the output: " + cmp.only_in_a[0]
                                                             : "only in the output: " + extra[0];
                return make_error(Errc::invalid_data, "the output does not match the source (" + first +
                                                          "); the source was kept");
            }
        }
        std::string input = strip_slashes(spec.input);
        if (config.needed_by_other_jobs && config.needed_by_other_jobs(input)) {
            r.set("source_kept", "another queued job uses it");
        } else {
            if (progress) progress({"Deleting the source", 0, 0});
            ALEMBIC_TRY(remove_tree(input));
            r.set("source_deleted", true);
        }
    }
    if (to != convert::Format::fpkg) {
        std::vector<std::string> more;
        shadowmount_follow_up(spec, config, report.title_id, output, r, more);
        if (!more.empty()) {
            JsonValue warnings = r["warnings"].is_null() ? JsonValue::array() : r["warnings"];
            for (const std::string& w : more) warnings.push(w);
            r.set("warnings", std::move(warnings));
        }
    }
    return r;
}

namespace {

std::string sha256_of(const RandomAccess& file) {
    auto size = file.size();
    if (!size.ok()) return "";
    Sha256 h;
    std::vector<std::uint8_t> buffer(1 << 20);
    for (std::uint64_t at = 0; at < *size;) {
        auto n = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), *size - at));
        if (!file.read_at(at, MutableBytes(buffer.data(), n)).ok()) return "";
        h.update(Bytes(buffer.data(), n));
        at += n;
    }
    return Sha256::hex(h.finish());
}

} // namespace

std::string file_sha256(const std::string& path) {
    auto file = File::open(path, File::Mode::read);
    return file.ok() ? sha256_of(*file) : "";
}

bool is_alembic_title(const std::string& title_id) { return games::is_alembic_title(title_id); }

std::optional<AmprState> ampr_state(const std::string& path, const std::string& passcode) {
    PathStat st = stat_path(path);
    if (st.kind == PathKind::missing && !convert::is_provided(path)) return std::nullopt;
    // Opening a large package and reading its eboot.bin takes a moment.
    std::string key = path + "|" + std::to_string(st.size) + "|" + std::to_string(st.mtime);
    // A folder's own mtime misses a changed fakelib file.
    if (st.kind == PathKind::directory)
        for (const char* dir : {"/fakelib/", "/fakelib2/"}) {
            PathStat f = stat_path(path + dir + ampr_emu::kFileName);
            key += "|" + std::to_string(f.size) + "|" + std::to_string(f.mtime);
        }
    static std::mutex mutex;
    static std::map<std::string, std::optional<AmprState>> cache;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (auto it = cache.find(key); it != cache.end()) return it->second;
    }
    std::optional<AmprState> state;
    if (auto input = convert::open(path, passcode); input.ok()) {
        if (auto c = ampr_emu::check(*input->tree); c.ok()) {
            AmprState a;
            a.imports = c->imports_ampr;
            a.ships = c->ships_emulator;
            const tree::Node* fakelib = tree::find_child_icase(input->tree->root(), "fakelib");
            const tree::Node* sprx =
                fakelib && fakelib->is_directory ? tree::find_child_icase(*fakelib, ampr_emu::kFileName) : nullptr;
            a.ships_in_fakelib = sprx && !sprx->is_directory;
            if (a.ships) {
                const tree::Node* dir = tree::find_child_icase(input->tree->root(), c->fakelib);
                const tree::Node* own = dir ? tree::find_child_icase(*dir, ampr_emu::kFileName) : nullptr;
                if (own)
                    if (auto file = input->tree->open(*own); file.ok()) a.ships_sha256 = sha256_of(**file);
            }
            a.title_id = ffpfsc::read_title_id(*input->tree, input->tree->root()).value_or("");
            // Alembic's own app (and its bench) names libSceAmpr in its texts,
            // which the check takes for an import; it does not use the APR.
            if (is_alembic_title(a.title_id)) a.imports = false;
            const tree::Node* zstd = tree::find_child_icase(input->tree->root(), "ampr_zstd.index");
            a.zstd_packs = zstd && !zstd->is_directory;
            const tree::Node* lz4 = tree::find_child_icase(input->tree->root(), "ampr_assets.index");
            a.lz4_packs = lz4 && !lz4->is_directory;
            // A PS5 game's only: conversions leave a PS4 game's as they are.
            auto game = ffpfsc::resolve_game_root(input->tree->root());
            if (!(game.ok() && ffpfsc::is_ps4_game(*input->tree, **game)))
                if (auto u = fself::find_unsigned(*input->tree); u.ok()) a.unsigned_executables = u->size();
            state = a;
        }
    }
    std::lock_guard<std::mutex> lock(mutex);
    if (cache.size() > 256) cache.clear();
    cache[key] = state;
    return state;
}

std::string emulator_in_place(const std::string& path, const AmprState& state, const EngineConfig& config) {
    if (!is_directory(path) && !state.title_id.empty()) {
        std::string root = backports_root_for(path, state.title_id, config);
        for (const char* dir : {"fakelib2", "fakelib"}) {
            std::string folder = root + "/" + state.title_id + "/" + dir;
            if (!root.empty() && is_directory(folder)) return file_sha256(folder + "/" + ampr_emu::kFileName);
        }
    }
    return state.ships_sha256;
}

std::vector<std::string> missing_dependencies(const JobSpec& spec, const EngineConfig& config) {
    std::vector<std::string> out;
    const std::string passcode = spec.passcode.empty() ? std::string(32, '0') : spec.passcode;
    const std::string input = strip_slashes(spec.input);
    const bool have_runtime = is_regular_file(config.runtime_path());
    if (spec.kind == "ampr_emu") {
        const std::string id = spec.emulator.empty() ? "ampr_runtime" : spec.emulator;
        if (!is_regular_file(config.emulator_path(spec.emulator))) out.push_back(id);
    }
    // An image or game folder installed: built into a PS5 package as it is read.
    // (A game on another engine is built there, which checks its own keys.)
    if (spec.kind == "install" && !(input.rfind("/peer/", 0) == 0 && platform::name() == std::string("ps5"))) {
        auto format = convert::detect(input);
        if (format.ok() && *format != convert::Format::fpkg)
            for (const char* id : {"fpkg_keys", "ps4_keys"}) {
                const Dependency* keys = find_dependency(id);
                if (keys && dependency_state(*keys, config.state_dir) != "installed") out.push_back(keys->id);
            }
    }
    if (spec.kind == "convert") {
        auto to = target_format(spec);
        // zstd packs are read only by ampr-emu-ng.
        if (spec.zstd && !is_regular_file(config.zstd_runtime_path())) out.push_back("ampr_runtime_ng");
        if (!have_runtime && !spec.zstd) {
            if (spec.lz4 && spec.lz4_runtime.empty()) {
                auto a = ampr_state(input, passcode);
                if (!a || !a->ships_in_fakelib) out.push_back("ampr_runtime");
            } else if (!spec.lz4 && !spec.zstd && spec.ampr_emu != "off" && to.ok() && *to != convert::Format::fpkg) {
                auto a = ampr_state(input, passcode);
                if (a && (spec.ampr_emu == "always" ? !a->ships : a->needed())) out.push_back("ampr_runtime");
            }
        }
        if (to.ok() && *to == convert::Format::fpkg) {
            // A PS4 game becomes a PS4 package, with LibOrbisPkg's keys.
            bool ps4 = false;
            if (auto game = convert::open(input, passcode); game.ok()) {
                auto root = ffpfsc::resolve_game_root(game->tree->root());
                ps4 = root.ok() && ffpfsc::is_ps4_game(*game->tree, **root);
            }
            // A PS5 package also needs LibOrbisPkg's debug licence key: a game
            // without sce_sys/license.dat gets one generated (else it shows a lock).
            for (const char* id : ps4 ? std::vector<const char*>{"ps4_keys"} : std::vector<const char*>{"fpkg_keys", "ps4_keys"}) {
                const Dependency* keys = find_dependency(id);
                if (keys && dependency_state(*keys, config.state_dir) != "installed") out.push_back(keys->id);
            }
        }
    }
    return out;
}

std::string backports_root_for(const std::string& image, const std::string& title_id, const EngineConfig& config) {
    // ShadowMount+ prefers <scan path>/backports/<TITLE_ID>; the image sits
    // in a scan path or one folder below it.
    std::string dir = image.substr(0, image.rfind('/'));
    for (int up = 0; up < 2 && !dir.empty(); ++up) {
        if (is_directory(dir + "/backports/" + title_id)) return dir + "/backports";
        dir = dir.substr(0, dir.rfind('/'));
    }
    return config.backports_root;
}

Result<JsonValue> run_ampr_emu(const JobSpec& spec, const EngineConfig& config, const ProgressFn& progress) {
    std::string input = strip_slashes(spec.input);
    if (!path_allowed(input, config.available_roots())) return make_error(Errc::invalid_argument, "outside the allowed folders");
    const std::string emulator_file = config.emulator_path(spec.emulator);
    if (!is_regular_file(emulator_file))
        return make_error(Errc::invalid_argument, "the AMPR emulator is not downloaded; get it in Components first");
    ALEMBIC_ASSIGN(File emulator, File::open(emulator_file, File::Mode::read));
    const bool replace = spec.ampr_emu == "replace";
    if (progress) progress({"Checking eboot.bin", 0, 0});
    if (replace) {
        const std::string passcode = spec.passcode.empty() ? std::string(32, '0') : spec.passcode;
        auto state = ampr_state(input, passcode);
        const auto in_use = ampr_runtime_by_hash(sha256_of(emulator), config.state_dir);
        if (state && state->zstd_packs && spec.emulator != "ampr_runtime_ng" && (!in_use || in_use->dep->id != "ampr_runtime_ng"))
            return make_error(Errc::invalid_argument,
                              "this game has zstd packs, which only ampr-emu-ng reads; choose it in Components first");
    }
    // Never into Alembic's own app: it does not use the APR, and changing its
    // files while it runs brought it down (0.6.0, owner).
    {
        const std::string passcode = spec.passcode.empty() ? std::string(32, '0') : spec.passcode;
        auto state = ampr_state(input, passcode);
        if (state && is_alembic_title(state->title_id))
            return make_error(Errc::invalid_argument, "this is Alembic's own app: it does not use the console's APR");
        // Only games that use the APR get it: on a title that does not, it
        // has no use, and on Alembic's app it kept the app from starting.
        // Switching a game's emulator (one is already there) stays possible.
        if (state && !state->imports && emulator_in_place(input, *state, config).empty())
            return make_error(Errc::invalid_argument, "this game does not use the console's APR, so it does not need the AMPR emulator");
    }
    ampr_emu::AttachResult result;
    if (is_directory(input)) {
        ALEMBIC_ASSIGN(result, ampr_emu::attach_to_folder(input, emulator, replace));
    } else {
        const std::string passcode = spec.passcode.empty() ? std::string(32, '0') : spec.passcode;
        ALEMBIC_ASSIGN(convert::Input game, convert::open(input, passcode));
        if (game.format == convert::Format::fpkg)
            return make_error(Errc::invalid_argument,
                              "a package does not need it: installed, it uses the console's own APR");
        std::optional<std::string> title_id = ffpfsc::read_title_id(*game.tree, game.tree->root());
        if (!title_id) return make_error(Errc::invalid_argument, "the game has no title ID in sce_sys/param.json or param.sfo");
        std::string root = backports_root_for(input, *title_id, config);
        if (root.empty()) return make_error(Errc::invalid_argument, "no backports folder is set");
        ALEMBIC_ASSIGN(result, ampr_emu::attach_backport(*game.tree, root, emulator, replace));
    }
    JsonValue r = JsonValue::object();
    r.set("method", result.already_there ? "nothing to do: the emulator is already in place"
                    : is_directory(input) ? (result.replaced ? "replaced the AMPR emulator in the game folder"
                                                             : "added the AMPR emulator to the game folder")
                    : result.replaced ? "replaced the AMPR emulator through a ShadowMount+ backport"
                                      : "added the AMPR emulator as a ShadowMount+ backport");
    r.set("output", result.folder);
    JsonValue written = JsonValue::array();
    for (const std::string& w : result.written) written.push(w);
    r.set("written", std::move(written));
    JsonValue notes = JsonValue::array();
    for (const std::string& n : result.notes) notes.push(n);
    r.set("warnings", std::move(notes));
    return r;
}

Result<JsonValue> run_transfer(const JobSpec& spec, const EngineConfig& config, const ProgressFn& progress) {
    std::string input = strip_slashes(spec.input), output = strip_slashes(spec.output);
    if (!path_allowed(input, config.available_roots()) || !path_allowed(output, config.available_roots()))
        return make_error(Errc::invalid_argument, "the source and destination must be inside the allowed folders");
    if (spec.kind == "move" && config.needed_by_other_jobs && config.needed_by_other_jobs(input))
        return make_error(Errc::invalid_argument, "another queued job uses " + input);
    if (spec.kind == "copy") ALEMBIC_TRY(copy_tree(input, output, spec.overwrite, progress));
    else ALEMBIC_TRY(move_tree(input, output, spec.overwrite, progress));
    JsonValue r = JsonValue::object();
    r.set("method", spec.kind == "copy" ? "copied" : "moved");
    r.set("output", output);
    auto size = tree_size(output);
    if (size.ok()) r.set("output_bytes", *size);
    return r;
}

namespace {
// spec.remove_backport, once the install went through: the title's
// ShadowMount+ backports go (images::remove_backports). A failure only warns:
// the game is installed either way.
void drop_backports(const JobSpec& spec, const std::string& title_id, const EngineConfig& config, JsonValue& r) {
    if (!spec.remove_backport || title_id.empty()) return;
    std::string error;
    JsonValue removed = JsonValue::array();
    for (const std::string& folder : images::remove_backports(title_id, config, images::scan_dirs(config), &error))
        removed.push(folder);
    if (!removed.items().empty()) r.set("backports_removed", std::move(removed));
    if (!error.empty()) {
        JsonValue warnings = r["warnings"].type() == JsonValue::Type::array ? r["warnings"] : JsonValue::array();
        warnings.push("the ShadowMount+ backport was not removed: " + error);
        r.set("warnings", std::move(warnings));
    }
}

// spec.hide_source on an install of an image or game folder here, once it
// went through: ShadowMount+ otherwise keeps mounting the image over the
// installed game (removing its backport is not enough). The image is
// renamed to .name, then a rescan: with the image gone, ShadowMount+ drops
// its link and unmounts its layer; the installed game stays. Not for
// another engine's or a network server's files.
void hide_installed_source(const JobSpec& spec, const EngineConfig& config, JsonValue& r) {
    if (!spec.hide_source || spec.delete_source) return;
    const std::string input = strip_slashes(spec.input);
    if (input.rfind("/peer/", 0) == 0 || netfs::Servers::handles(input) || convert::is_provided(input)) return;
    std::vector<std::string> more;
    if (hide_source_now(spec, config, r, more)) {
        smp::Endpoint endpoint = shadowmount_endpoint(config);
        if (endpoint.enabled) r.set("smp_rescan", smp::rescan(endpoint, true).ok());
    }
    if (more.empty()) return;
    JsonValue warnings = r["warnings"].type() == JsonValue::Type::array ? r["warnings"] : JsonValue::array();
    for (const std::string& w : more) warnings.push(w);
    r.set("warnings", std::move(warnings));
}
} // namespace

Result<JsonValue> run_install(const JobSpec& spec, const EngineConfig& config, const ProgressFn& progress) {
    std::string input = strip_slashes(spec.input);
    if (!path_allowed(input, config.available_roots())) return make_error(Errc::invalid_argument, "outside the allowed folders");
    ALEMBIC_ASSIGN(convert::Format format, convert::detect(input));
    // An image or game folder: built into a package as the installer reads it,
    // by the engine that has it when that is another (only the package crosses).
    if (format != convert::Format::fpkg) {
        if (input.rfind("/peer/", 0) == 0 && config.serve_elsewhere && platform::name() == std::string("ps5"))
            return run_remote_install(spec, input, config, progress);
        return run_streamed_install(spec, input, config, progress);
    }
    // Only packages Alembic can read: a debug FPKG (the console refuses others anyway).
    if (progress) progress({"Checking the package", 0, 0});
    // Its name in Downloads; the installer reads the package itself either way.
    std::string content_id, title, title_id;
    GameMetaCache cache(config.state_dir);
    if (auto m = cache.meta(input); m.ok()) { content_id = m->content_id; title = m->title; title_id = m->title_id; }
    // The installer opens a path only on the internal drive (/data, which it
    // sees as /user/data): it refused a package on an M.2/USB drive
    // (/mnt/ext1) with 0x80b2150f and took it over HTTP (owner, 2026-12-05).
    // So a package anywhere else (another drive, a network server, a paired
    // engine, a browser) goes over HTTP.
    const bool elsewhere = input.rfind("/data/", 0) != 0 || input.rfind("/peer/", 0) == 0 ||
                           netfs::Servers::handles(input) || convert::is_provided(input);
    std::string uri = input, token;
    if (spec.install_via == "http" || elsewhere) {
        ALEMBIC_ASSIGN(token, pkg_sources::add(input));
        uri = "http://127.0.0.1:" + std::to_string(config.http_port) + "/pkg-source/" + token + ".pkg";
    }
    const std::string icon = installer_icon(cache, input, token, config);
    if (progress) progress({"Handing it to the system installer", 0, 0});
    ALEMBIC_TRY(platform::install_package(uri, content_id, title, icon));
    JsonValue r = JsonValue::object();
    r.set("method", "handed to the system installer; it installs in the background (see Downloads)");
    if (uri != input) r.set("url", uri); // its requests: /api/pkg-sources
    drop_backports(spec, title_id, config, r);
    return r;
}

namespace {

// Installs a package the job just built: over HTTP, so the engine sees the
// installer read it; once all of it was read and the installer has been
// quiet for a while, the package goes (the installer copies it), unless kept.
// Follows the installer's reads of a package source until it has read it all
// and been quiet a while. `stays`: what the errors add (the package kept).
Status wait_for_installer_inner(const std::string& token, const ProgressFn& progress, const std::string& stays,
                                const std::function<Status()>& healthy);
// When it fails or is stopped, the installer's last requests go with the
// error (the job's error lands in the engine log), for working out why.
Status wait_for_installer(const std::string& token, const ProgressFn& progress, const std::string& stays,
                          const std::function<Status()>& healthy = {}) {
    Status s = wait_for_installer_inner(token, progress, stays, healthy);
    if (s.ok()) return s;
    const std::string last = pkg_sources::recent(token, 8);
    return make_error(s.error().code, s.error().message + (last.empty() ? "" : " [installer's last requests: " + last + "]"));
}

Status wait_for_installer_inner(const std::string& token, const ProgressFn& progress, const std::string& stays,
                                const std::function<Status()>& healthy) {
    constexpr std::int64_t kStartMs = 120000;  // the installer starts reading within seconds
    constexpr std::int64_t kStallMs = 600000;  // a pause this long mid-way: something went wrong
    constexpr std::int64_t kSettleMs = 20000;  // all read and quiet: done
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        auto st = pkg_sources::status(token);
        if (!st) return make_error(Errc::io, "lost track of the install");
        const std::uint64_t done = std::min(st->served, st->size);
        if (progress && !progress({"Installing (the console reads the package)", done, st->size}))
            return make_error(Errc::cancelled, "stopped waiting; the console may still be installing" + stays);
        if (healthy) ALEMBIC_TRY(healthy());
        if (st->requests == 0 && st->idle_ms > kStartMs)
            return make_error(Errc::io, "the console's installer did not start reading the package" + stays);
        if (st->served >= st->size && st->idle_ms > kSettleMs) return {};
        if (st->requests > 0 && st->idle_ms > kStallMs)
            return make_error(Errc::io, "the console's installer stopped reading the package part way" + stays);
    }
}

// A package built from a game while something reads it (streamed_package.hpp):
// two runs for its header, SC and SI, then `serve` gets it while a third run
// fills its PFS, and returns once its reader has had it all. `healthy` says
// whether that third run failed meanwhile.
using ServeFn = std::function<Status(std::shared_ptr<const RandomAccess> package, const fpkg::build::StreamedPackage& plan,
                                     const std::function<Status()>& healthy)>;
Result<convert::Report> build_streamed(const JobSpec& spec, const std::string& input, const EngineConfig& config,
                                       const ProgressFn& progress, const ServeFn& serve, std::uint64_t& package_bytes) {
    convert::Options options;
    options.overwrite = true;
    options.keep_ampr_emulator = spec.keep_ampr_emu;
    options.ffpfsc.compression.threads = config.threads;
    options.fpkg.keys_folder = config.state_dir + "/keys"; // the fpkg_keys component
    options.fpkg_ps4.keys_file = config.state_dir + "/keys/ps4/Keys.cs";
    options.fpkg.license_keys_file = options.fpkg_ps4.keys_file;
    // Each pass is a step of its own (job_steps.cpp: prepare, prepare2). The
    // count of files checked passes as it is (the Queue shows it as a count).
    auto stage = [&progress](const char* name) -> ProgressFn {
        return [&progress, name](const ProgressEvent& e) {
            if (!progress) return true;
            if (e.stage == std::string_view("Checking the game's files")) return progress(e);
            return progress({name, e.done, e.total});
        };
    };
    options.package_writer = [&](const tree::Source& source, const tree::Node& root, const fpkg::build::PackageOptions& po,
                                 const ProgressFn&) -> Result<fpkg::build::PackageResult> {
        ALEMBIC_ASSIGN(fpkg::build::StreamedPackage planned,
                       fpkg::build::plan_streamed_package(source, root, po, stage("Planning the install"),
                                                          stage("Hashing for the installer")));
        auto plan = std::make_shared<const fpkg::build::StreamedPackage>(std::move(planned));
        auto window = std::make_shared<PfsWindow>(plan->pfs_length);
        // The third run, as far ahead of the reader as the window allows.
        std::atomic<bool> built{false};
        Status build_status;
        std::thread builder([&] {
            build_status = fpkg::build::stream_package_pfs(source, root, po, *plan, *window);
            window->finish(build_status);
            built = true;
        });
        struct Stop {
            std::shared_ptr<PfsWindow> window;
            std::thread& builder;
            ~Stop() {
                window->cancel("the install was stopped");
                if (builder.joinable()) builder.join();
            }
        } stop{window, builder};
        ALEMBIC_TRY(serve(std::make_shared<StreamedPackageReader>(plan, window), *plan, [&]() -> Status {
            if (built && !build_status.ok()) return build_status;
            if (std::string why = window->refused(); !why.empty()) return make_error(Errc::io, why);
            return {};
        }));
        builder.join();
        ALEMBIC_TRY(build_status);
        package_bytes = plan->length();
        return plan->result;
    };
    // Reading the game's file tree (a compressed image's decompressed first) takes
    // minutes for a big game before the first pass reports anything.
    if (progress && !progress({"Opening the game", 0, 0})) return make_error(Errc::cancelled, "cancelled");
    return convert::run(input, config.state_dir + "/streamed-install.pkg", convert::Format::fpkg, options, progress);
}

void report_streamed(JsonValue& r, const convert::Report& report, std::uint64_t package_bytes) {
    r.set("package_bytes", static_cast<std::int64_t>(package_bytes));
    r.set("title_id", report.detail.size() >= 16 ? report.detail.substr(7, 9) : std::string());
    r.set("content_id", report.detail);
    if (!report.ampr_removed.empty()) {
        JsonValue removed = JsonValue::array();
        for (const std::string& p : report.ampr_removed) removed.push(p);
        r.set("ampr_removed", std::move(removed));
    }
    if (!report.runtime_removed.empty()) {
        JsonValue removed = JsonValue::array();
        for (const std::string& p : report.runtime_removed) removed.push(p);
        r.set("runtime_removed", std::move(removed));
    }
    if (!report.warnings.empty()) {
        JsonValue warnings = r["warnings"].is_null() ? JsonValue::array() : r["warnings"];
        for (const std::string& w : report.warnings) warnings.push(w);
        r.set("warnings", std::move(warnings));
    }
}

// An image or game folder installed as a package that is never a file: the
// same package a conversion to FPKG would write (stored: the console does not
// start Kraken ones yet), handed to the console's installer as it is built.
// Nothing is written but what the installer writes: peak space is the installed game.
Result<JsonValue> run_streamed_install(const JobSpec& spec, const std::string& input, const EngineConfig& config,
                                       const ProgressFn& progress) {
    std::string title, title_id;
    GameMetaCache cache(config.state_dir);
    if (auto m = cache.meta(input); m.ok()) { title = m->title; title_id = m->title_id; }
    std::uint64_t package_bytes = 0;
    ALEMBIC_ASSIGN(convert::Report report, build_streamed(spec, input, config, progress,
        [&](std::shared_ptr<const RandomAccess> package, const fpkg::build::StreamedPackage& plan,
            const std::function<Status()>& healthy) -> Status {
            ALEMBIC_ASSIGN(std::string token, pkg_sources::add_stream(std::move(package), input + " (built as it is read)"));
            struct Forget {
                std::string token;
                ~Forget() { pkg_sources::remove(token); }
            } forget{token};
            const std::string uri = "http://127.0.0.1:" + std::to_string(config.http_port) + "/pkg-source/" + token + ".pkg";
            const std::string icon = installer_icon(cache, input, token, config);
            if (progress && !progress({"Handing it to the system installer", 0, 0})) return make_error(Errc::cancelled, "cancelled");
            ALEMBIC_TRY(platform::install_package(uri, plan.result.content_id, title, icon));
            return wait_for_installer(token, progress, "", healthy);
        }, package_bytes));
    JsonValue r = JsonValue::object();
    r.set("installed", true);
    r.set("method", "built a package from the game as the console's installer read it (no package file)");
    report_streamed(r, report, package_bytes);
    drop_backports(spec, title_id, config, r);
    hide_installed_source(spec, config, r);
    return r;
}

// An image or game folder on another engine installed here: that engine builds
// the package (run_serve_package there, as the passes of this job) and this
// one reads it as that engine's file, for the console's installer. Only the
// package crosses the network, once.
Result<JsonValue> run_remote_install(const JobSpec& spec, const std::string& input, const EngineConfig& config,
                                     const ProgressFn& progress) {
    std::string content_id, title, title_id;
    GameMetaCache cache(config.state_dir);
    if (auto m = cache.meta(input); m.ok()) {
        content_id = m->content_id;
        title = m->title;
        title_id = m->title_id;
    }
    ALEMBIC_ASSIGN(EngineConfig::ServedElsewhere served, config.serve_elsewhere(input, spec, progress));
    bool finished = false;
    struct Stop {
        const EngineConfig& config;
        const EngineConfig::ServedElsewhere& served;
        bool& finished;
        ~Stop() {
            if (!finished && config.stop_elsewhere) config.stop_elsewhere(served);
        }
    } stop{config, served, finished};
    ALEMBIC_ASSIGN(std::string token, pkg_sources::add(served.path));
    struct Forget {
        std::string token;
        ~Forget() { pkg_sources::remove(token); }
    } forget{token};
    const std::string uri = "http://127.0.0.1:" + std::to_string(config.http_port) + "/pkg-source/" + token + ".pkg";
    const std::string icon = installer_icon(cache, input, token, config);
    if (progress && !progress({"Handing it to the system installer", 0, 0})) return make_error(Errc::cancelled, "cancelled");
    ALEMBIC_TRY(platform::install_package(uri, content_id, title, icon));
    ALEMBIC_TRY(wait_for_installer(token, progress, ""));
    finished = true;
    JsonValue r = JsonValue::object();
    r.set("installed", true);
    r.set("method", "built a package from the game on another engine as the console's installer read it (no package file)");
    r.set("built_on", served.engine_name);
    r.set("content_id", content_id);
    drop_backports(spec, title_id, config, r);
    return r;
}

// For another engine's install (that engine's run_remote_install asked): the
// package of a game here, built while that engine reads it as our file
// served_packages::path_for(token), so its console's installer gets it with
// only the package crossing the network, once.
Result<JsonValue> run_serve_package(const JobSpec& spec, const EngineConfig& config, const ProgressFn& progress) {
    if (spec.origin.empty()) return make_error(Errc::invalid_argument, "only another engine's install asks for a package to be served");
    const std::string input = strip_slashes(spec.input);
    if (!path_allowed(input, config.available_roots())) return make_error(Errc::invalid_argument, "outside the allowed folders");
    constexpr std::int64_t kStartMs = 300000;  // the other engine starts its installer within minutes
    constexpr std::int64_t kStallMs = 600000;  // a pause this long mid-way: it went away
    constexpr std::int64_t kSettleMs = 20000;  // all read and quiet: done
    std::uint64_t package_bytes = 0;
    ALEMBIC_ASSIGN(convert::Report report, build_streamed(spec, input, config, progress,
        [&](std::shared_ptr<const RandomAccess> package, const fpkg::build::StreamedPackage&,
            const std::function<Status()>& healthy) -> Status {
            served_packages::add(spec.token, spec.origin, std::move(package));
            struct Forget {
                std::string token;
                ~Forget() { served_packages::remove(token); }
            } forget{spec.token};
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                auto st = served_packages::reading(spec.token);
                if (!st) return make_error(Errc::io, "lost track of the package");
                if (progress && !progress({"Sending the package (the other engine installs it)", std::min(st->served, st->size), st->size}))
                    return make_error(Errc::cancelled, "cancelled");
                ALEMBIC_TRY(healthy());
                if (st->reads == 0 && st->idle_ms > kStartMs) return make_error(Errc::io, "the other engine did not start reading the package");
                if (st->served >= st->size && st->idle_ms > kSettleMs) return {};
                if (st->reads > 0 && st->idle_ms > kStallMs) return make_error(Errc::io, "the other engine stopped reading the package part way");
            }
        }, package_bytes));
    JsonValue r = JsonValue::object();
    r.set("method", "built a package from the game while another engine installed it");
    report_streamed(r, report, package_bytes);
    return r;
}

Status install_then_remove(const std::string& package, const EngineConfig& config, const ProgressFn& progress, JsonValue& r,
                           bool keep) {
    std::string content_id, title;
    GameMetaCache cache(config.state_dir);
    if (auto m = cache.meta(package); m.ok()) {
        content_id = m->content_id;
        title = m->title;
    }
    ALEMBIC_ASSIGN(std::string token, pkg_sources::add(package));
    struct Forget {
        std::string token;
        ~Forget() { pkg_sources::remove(token); }
    } forget{token};
    const std::string uri = "http://127.0.0.1:" + std::to_string(config.http_port) + "/pkg-source/" + token + ".pkg";
    const std::string icon = installer_icon(cache, package, token, config);
    if (progress && !progress({"Handing it to the system installer", 0, 0})) return make_error(Errc::cancelled, "cancelled");
    ALEMBIC_TRY(platform::install_package(uri, content_id, title, icon));
    ALEMBIC_TRY(wait_for_installer(token, progress, " (the package stays: " + package + ")"));
    r.set("installed", true);
    if (keep) {
        r.set("package_kept", "kept as asked");
    } else if (Status removed = remove_tree(package); !removed.ok()) {
        r.set("package_kept", removed.error().message);
    } else {
        r.set("package_removed", true);
    }
    return {};
}

} // namespace

JsonValue kraken_bench(std::uint64_t mask, int prio) {
    // Game-like data: runs of text-ish tokens, short repeats and noise.
    constexpr std::size_t kBlock = 0x40000, kTotal = 16u << 20;
    std::vector<std::uint8_t> data(kTotal);
    std::uint32_t x = 2463534242u;
    auto next = [&] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
    for (std::size_t i = 0; i < kTotal;) {
        const std::uint32_t r = next();
        const std::size_t run = 16 + r % 400;
        if ((r >> 12) % 3 == 0) { // noise (already-compressed data)
            for (std::size_t k = 0; k < run && i < kTotal; ++k) data[i++] = static_cast<std::uint8_t>(next());
        } else if (i > 4096) { // a repeat from earlier
            const std::size_t from = i - 1 - next() % 4000;
            for (std::size_t k = 0; k < run && i < kTotal; ++k, ++i) data[i] = data[from + k];
        } else {
            for (std::size_t k = 0; k < run && i < kTotal; ++k) data[i++] = static_cast<std::uint8_t>('a' + next() % 20);
        }
    }
    const std::size_t blocks = kTotal / kBlock;
    auto run = [&](unsigned threads, bool fresh) {
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<std::thread> pool;
        std::atomic<std::size_t> next_block{0};
        for (unsigned t = 0; t < threads; ++t)
            pool.emplace_back([&] {
                if (mask || prio >= 0) (void)platform::set_thread_cpu(mask, prio);
                kraken::EncoderScratch scratch;
                for (std::size_t b; (b = next_block++) < blocks;) {
                    Bytes block(data.data() + b * kBlock, kBlock);
                    if (fresh) (void)kraken::encode_block(block);
                    else (void)kraken::encode_block(block, scratch);
                }
            });
        for (std::thread& t : pool) t.join();
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        return s > 0 ? kTotal / 1e6 / s : 0.0;
    };
    const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
    JsonValue v = JsonValue::object();
    v.set("cores", static_cast<std::int64_t>(cores));
    // What a thread starts with, and what the requested settings give it.
    {
        std::string before, applied, after;
        std::thread probe([&] {
            before = platform::thread_cpu();
            if (mask || prio >= 0) {
                applied = platform::set_thread_cpu(mask, prio);
                after = platform::thread_cpu();
            }
        });
        probe.join();
        v.set("thread_before", before);
        if (!applied.empty()) {
            v.set("applied", applied);
            v.set("thread_after", after);
        }
    }
    v.set("fresh_tables_1_thread_mb_s", run(1, true));
    JsonValue by = JsonValue::object();
    for (unsigned t = 1;; t *= 2) {
        const unsigned n = std::min(t, cores);
        by.set(std::to_string(n), run(n, false));
        if (n == cores) break;
    }
    v.set("mb_s_by_threads", std::move(by));
    // How much CPU the engine gets: SHA-256 of a buffer (no allocation, no
    // locks) on the same thread counts.
    auto spread = [&](unsigned threads, auto&& work) {
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<std::thread> pool;
        for (unsigned t = 0; t < threads; ++t)
            pool.emplace_back([&, t] {
                if (mask || prio >= 0) (void)platform::set_thread_cpu(mask, prio);
                work(t, threads);
            });
        for (std::thread& t : pool) t.join();
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    };
    JsonValue hash = JsonValue::object();
    for (unsigned t = 1;; t *= 2) {
        const unsigned n = std::min(t, cores);
        const double hs = spread(n, [&](unsigned i, unsigned count) {
            for (std::size_t b = i; b < blocks; b += count) (void)crypto::sha256(Bytes(data.data() + b * kBlock, kBlock));
        });
        hash.set(std::to_string(n), hs > 0 ? kTotal / 1e6 / hs : 0.0);
        if (n == cores) break;
    }
    v.set("sha256_mb_s_by_threads", std::move(hash));
    v.set("cpu_affinity", platform::cpu_affinity());
    return v;
}

Result<JsonValue> run_job(const JobSpec& spec, const EngineConfig& config, const ProgressFn& progress) {
    if (spec.kind == "install") return run_install(spec, config, progress);
    if (spec.kind == "serve_package") return run_serve_package(spec, config, progress);
    if (spec.kind == "ampr_emu") return run_ampr_emu(spec, config, progress);
    if (spec.kind == "copy" || spec.kind == "move") return run_transfer(spec, config, progress);
    if (spec.kind == "case_scan") {
        ALEMBIC_ASSIGN(convert::CaseScan scan,
                       convert::case_scan(spec.input, spec.passcode.empty() ? std::string(32, '0') : spec.passcode, progress));
        JsonValue r = JsonValue::object();
        r.set("files_read", scan.files_read);
        r.set("bytes_read", scan.bytes_read);
        r.set("paths_checked", scan.paths_checked);
        r.set("exact", scan.exact);
        r.set("mismatches", static_cast<std::uint64_t>(scan.mismatches.size()));
        JsonValue list = JsonValue::array();
        for (std::size_t i = 0; i < scan.mismatches.size() && i < 2000; ++i) {
            const convert::CaseMismatch& m = scan.mismatches[i];
            JsonValue e = JsonValue::object();
            e.set("wanted", m.wanted);
            e.set("found", m.found);
            e.set("source", m.source);
            e.set("sources", static_cast<std::uint64_t>(m.sources));
            list.push(std::move(e));
        }
        r.set("list", std::move(list));
        return r;
    }
    if (spec.kind == "compare") {
        ALEMBIC_ASSIGN(convert::Comparison cmp, check_output(spec.input, spec.output, spec.passcode.empty() ? std::string(32, '0') : spec.passcode,
                                                             config, progress));
        JsonValue r = JsonValue::object();
        r.set("files", cmp.files);
        r.set("bytes", cmp.bytes);
        r.set("same", cmp.same());
        auto list = [](const std::vector<std::string>& paths) {
            JsonValue a = JsonValue::array();
            for (std::size_t i = 0; i < paths.size() && i < 50; ++i) a.push(paths[i]);
            return a;
        };
        r.set("only_in_first", list(cmp.only_in_a));
        r.set("only_in_second", list(cmp.only_in_b));
        r.set("different", list(cmp.different));
        r.set("differences", static_cast<std::uint64_t>(cmp.only_in_a.size() + cmp.only_in_b.size() + cmp.different.size()));
        return r;
    }
    // A game dump reads the game's mounted tree: only while it runs.
    if (!spec.game.empty() && !is_directory(spec.input))
        return make_error(Errc::io, "the game is not running: start it to dump it");
    // A dump gets what it needs by itself (owner): it was queued ahead, maybe
    // from the app, and only now, with the game running, can the engine tell
    // whether the game needs the AMPR emulator.
    if (!spec.game.empty())
        for (const std::string& id : missing_dependencies(spec, config)) {
            const Dependency* dep = find_dependency(id);
            if (!dep) continue;
            if (progress && !progress({"Downloading components", 0, 0})) return make_error(Errc::cancelled, "cancelled");
            // An AMPR emulator becomes the one in use only when none is.
            const bool emulator = dep->group == kAmprRuntimeGroup;
            Status got = install_dependency(*dep, config.state_dir, !emulator || !is_regular_file(config.runtime_path()));
            if (!got.ok()) return make_error(got.error().code, "could not download " + dep->label + ": " + got.error().message);
        }
    return run_conversion(spec, config, progress);
}

} // namespace alembic::engine
