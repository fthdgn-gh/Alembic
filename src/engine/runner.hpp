// SPDX-License-Identifier: GPL-3.0-or-later
// Turns a JobSpec into a convert::run call, like the CLI's `convert`.
#pragma once

#include "jobs.hpp"
#include "smp.hpp"

#include "alembic/convert.hpp"
#include "alembic/resume.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace alembic::engine {

struct EngineConfig {
    std::string state_dir;
    std::uint16_t http_port = 5940; // the page and API; packages for the installer (pkg_sources.hpp)
    std::vector<std::string> roots; // inputs, outputs and browsing stay below these
    // Settings > "Whole file system": "/" is a root too (read and written
    // like the others; its own folders cannot be renamed or deleted). Shared by every copy and
    // thread; <state>/whole-filesystem.on keeps it across starts.
    std::shared_ptr<std::atomic<bool>> whole_filesystem = std::make_shared<std::atomic<bool>>(false);
    std::string runtime_override;   // --runtime: this libSceAmpr.sprx instead of the Components one
    // Where "ampr_emu" jobs put ShadowMount+ backport folders for images:
    // /data/homebrew/backports on the console (ShadowMount+'s fallback,
    // checked whatever its scan paths are).
    std::string backports_root;
    // ShadowMount+'s API: from its config.ini (the console), or "HOST:PORT"
    // (tests); neither set = no ShadowMount+ follow-up.
    std::string shadowmount_config;
    std::string shadowmount_address;
    unsigned threads = 0;           // compression threads, 0 = all cores
    // Updates (update.hpp): the ELF loader the new payload goes to ("host:port";
    // "" on a PC, which only says a release is out), the release to look at
    // ("" = Alembic's latest on GitHub) and whether to look at start.
    std::string loader;
    std::string update_url;
    bool check_updates = true;
    // True when a queued job other than the running one reads `path`; the
    // source is then kept even with delete_source.
    std::function<bool(const std::string& path)> needed_by_other_jobs;
    // convert::digest_tree for a game on another engine ("/peer/<id>/..."),
    // worked out there (peer_fs::digest_tree).
    std::function<Result<std::vector<convert::FileDigest>>(const std::string& path, const std::string& passcode,
                                                           const ProgressFn& progress)>
        digest_elsewhere;

    // An install of a game on another engine ("/peer/<id>/..."), its package
    // built there (that engine's serve_package job, run_serve_package): queued
    // there with this token, its passes followed into `progress` until it
    // serves the package; then `path` reads it here. stop_elsewhere ends that
    // job when this one stops first.
    struct ServedElsewhere {
        std::string path;   // "/peer/<id>/.alembic-stream/<token>.pkg"
        std::string engine; // its id
        std::string engine_name;
        std::uint64_t job = 0;
    };
    std::function<Result<ServedElsewhere>(const std::string& peer_path, const JobSpec& spec, const ProgressFn& progress)> serve_elsewhere;
    std::function<void(const ServedElsewhere&)> stop_elsewhere;
    // The roots that can be used right now: shared_roots(), then "/" with
    // whole_filesystem.
    std::vector<std::string> available_roots() const;
    // `roots` that can be used right now (mounted drives only): what paired
    // engines see, whatever whole_filesystem says.
    std::vector<std::string> shared_roots() const;
    // The AMPR emulator (fakelib/libSceAmpr.sprx, which also reads LZ4 packs)
    // conversions add: runtime_override, else the one in use in Components
    // (ampr_runtime_in_use), else where ampr_emu's would be (not there).
    std::string runtime_path() const;
    // ampr-emu-ng's libSceAmpr.sprx (the ampr_runtime_ng component), which
    // zstd packs need whichever emulator is in use.
    std::string zstd_runtime_path() const;
    // An "ampr_emu" job's emulator: the chosen component's file, else runtime_path().
    std::string emulator_path(const std::string& emulator_id) const;
};

// Whether "Whole file system" can be offered here (not on Windows: no single "/").
bool whole_filesystem_supported();

// The output a job writes: spec.output, or next to the input with the
// target's extension ("-lz4" added when packing).
Result<std::string> resolve_output(const JobSpec& spec);
// The target format name for a job ("folder", "exfat", "ffpfsc", "fpkg", ...).
Result<std::string> resolve_target(const JobSpec& spec);

// ShadowMount+ mounts an image at <base>/<name without extension>_<8 hex>,
// and a FreeBSD mount point is at most 87 characters (MNAMELEN 88): the name
// may have 58 characters for .ffpfsc (/mnt/shadowmnt/pfsc/), 63 for .exfat
// and .ffpkg (/mnt/shadowmnt/). 0 when there is no limit (folders).
std::size_t mount_name_limit(const std::string& output);
// A warning when ShadowMount+ could not mount `output`, else "".
std::string mount_name_warning(const std::string& output);
// `name` (without extension) cut to `limit`: the title ID, the -Axxxx-Vxxxx
// version and a trailing -lz4 / -unpacked tag when the name has them, else
// the first `limit` bytes (never half a UTF-8 character).
std::string shorten_name(const std::string& name, std::size_t limit);

// Absolute, no "." / ".." parts, and below one of `roots`.
bool path_allowed(const std::string& path, const std::vector<std::string>& roots);
// An input: allowed as above, or a file a browser shares (remote.hpp) or
// on an FTP server (ftp.hpp).
bool input_allowed(const std::string& path, const std::vector<std::string>& roots);
// An output: allowed as above, or on an FTP server.
bool output_allowed(const std::string& path, const std::vector<std::string>& roots);

Result<JsonValue> run_conversion(const JobSpec& spec, const EngineConfig& config, const ProgressFn& progress);
// Asks ShadowMount+ for a rescan (retry counters reset); false with the
// reason when its API is not there.
// ShadowMount+'s API: --shadowmount, else its config.ini; disabled when neither.
smp::Endpoint shadowmount_endpoint(const EngineConfig& config);
bool shadowmount_rescan(const EngineConfig& config, std::string* why = nullptr);
// The source ShadowMount+ runs `title_id` from ("" when unknown or no API).
std::string shadowmount_source(const EngineConfig& config, const std::string& title_id);

// Checkpoints of interrupted conversions, in <state>/resume/<hash of the
// output>.json, with the partial output at "<output>.alembic-partial". A
// conversion continues from one only if the job's options and the input's
// size and modification time are unchanged.
struct CheckpointInfo {
    std::uint64_t done = 0;  // progress when it was saved
    std::uint64_t total = 0;
};
inline constexpr const char* kPartialSuffix = resume::kPartialSuffix;
// Whether this job keeps its progress when stopped (every output; not LZ4 packing).
bool keeps_progress(const JobSpec& spec);
std::optional<CheckpointInfo> checkpoint_info(const JobSpec& spec, const EngineConfig& config);
// Deletes the checkpoint and the partial output.
void discard_checkpoint(const JobSpec& spec, const EngineConfig& config);
// The ids of the components (deps.hpp) a job needs that are not installed:
// the ampr_emu runtime for LZ4 packing when the game ships none, for a
// conversion that adds the AMPR emulator, and for an "ampr_emu" job.
std::vector<std::string> missing_dependencies(const JobSpec& spec, const EngineConfig& config);
// Whether a game needs ampr_emu (ampr_emu::check, kept per path, size and
// mtime); nullopt when it cannot be read.
struct AmprState {
    bool imports = false;        // eboot.bin uses the console's APR
    bool ships = false;          // its selected fakelib holds libSceAmpr.sprx
    bool ships_in_fakelib = false; // fakelib/libSceAmpr.sprx itself (what LZ4 packing uses)
    std::string ships_sha256;      // of that libSceAmpr.sprx (ships)
    std::string title_id;
    bool zstd_packs = false;       // ampr_zstd.index at the root: only ampr-emu-ng reads those
    bool lz4_packs = false;        // ampr_assets.index at the root: both emulators read those
    std::size_t unsigned_executables = 0; // plain PS5 ELFs: conversions fake-sign them (fself.hpp)
    bool needed() const { return imports && !ships; }
};
std::optional<AmprState> ampr_state(const std::string& path, const std::string& passcode);
// Alembic's own app or its Probe Bench: never an APR user (their texts name
// libSceAmpr, which the import check would take for an import).
bool is_alembic_title(const std::string& title_id);
// SHA-256 of the libSceAmpr.sprx the game runs with: an image's backport
// folder's, when it has one (it replaces the game's whole fakelib), else the
// game's own; "" when there is none.
// A file's SHA-256 (hex), "" when it cannot be read.
std::string file_sha256(const std::string& path);
std::string emulator_in_place(const std::string& path, const AmprState& state, const EngineConfig& config);
// The folder an "ampr_emu" job writes the backport into for this image:
// <scan path>/backports when a backport for the title is already there (it
// would win over the fallback), else config.backports_root.
std::string backports_root_for(const std::string& image, const std::string& title_id, const EngineConfig& config);

// Copy and move jobs.
Result<JsonValue> run_transfer(const JobSpec& spec, const EngineConfig& config, const ProgressFn& progress);
// Either, by spec.kind.
// How fast this machine encodes Kraken (GET /api/bench): 16 MB of game-like
// data with fresh tables per block on one thread, then with reused tables on
// 1, 2, 4, ... threads up to the cores it reports. MB/s each, and the cores.
// `mask` (non-zero) and `prio` (>= 0): each bench thread sets its own core
// mask and priority first (platform::set_thread_cpu), to try them safely.
JsonValue kraken_bench(std::uint64_t mask = 0, int prio = -1);

Result<JsonValue> run_job(const JobSpec& spec, const EngineConfig& config, const ProgressFn& progress);

} // namespace alembic::engine
