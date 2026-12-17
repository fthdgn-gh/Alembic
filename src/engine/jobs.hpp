// SPDX-License-Identifier: GPL-3.0-or-later
// The engine's job queue: conversions run one at a time on a worker thread,
// in the order they were added. The queue is saved to <state>/jobs.json after
// every change, so it survives an engine restart (a job that was running is
// marked interrupted and can be retried, or queued again when it left a
// checkpoint to continue from). Jobs can be paused, resumed and reordered.
#pragma once

#include "json_value.hpp"

#include "alembic/io.hpp"
#include "alembic/result.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace alembic::engine {

// What to do. "convert" mirrors the CLI's `convert` options; "copy" and
// "move" take `input` to `output` (the new path) for the file manager;
// "install" hands a package to the system; "ampr_emu" adds ampr_emu to an
// existing game (a folder in place, an image through a backport folder);
// "compare" reads two games (`input`, `output`: any formats) and reports
// whether every file is the same, byte for byte.
struct JobSpec {
    std::string kind = "convert";
    std::string input;
    std::string output;   // empty: <output_dir>/<output_name>
    std::string output_dir;  // empty: the input's folder
    std::string output_name; // empty: the input's name with the target's extension
    std::string to;       // folder, exfat, ffpkg, ffpfsc; empty: from the output name
    int level = 6;        // zlib level for FFPFSC
    std::string pkg_compression = "stored"; // FPKG: stored or kraken (PS4 packages are always stored)
    // Install: "" hands the installer a path when it can see the file, else
    // an http:// URL the engine serves (pkg_sources.hpp); "http" always the URL.
    std::string install_via;
    // Convert to FPKG: then hand the package to the installer over HTTP,
    // wait until it has read it all, and delete it (installing an image).
    bool install_after = false;
    bool keep_package = false; // install_after: leave the package instead of deleting it
    // Install (and install_after): once the console has the game, delete its
    // ShadowMount+ backport folders (images::backports_of). With kstuff
    // running too, ShadowMount+ lays them over the installed game as well.
    bool remove_backport = false;
    bool overwrite = false;
    bool rebuild = false; // exFAT input → rebuilt exFAT
    std::string passcode; // FPKG; empty = 32 zeros
    std::uint32_t cluster_size = 0; // 0 = default (64 KiB)
    bool lz4 = false;
    std::string lz4_profile = "auto";
    int lz4_level = 9;
    std::string lz4_runtime; // empty: the engine's runtime file
    bool lz4_unpack = false;
    // zstd packs (ampr-emu-ng's), with ampr-emu-ng's libSceAmpr.sprx in fakelib/.
    bool zstd = false;
    int zstd_level = 5;
    bool zstd_unpack = false;
    // ampr_emu's libSceAmpr.sprx (the engine's runtime file): "auto" adds it
    // when eboot.bin uses the console's APR and the game ships none,
    // "always" whenever the game ships none, "off" never. Not for FPKG output.
    // For "ampr_emu" jobs: "replace" puts it in place of another
    // libSceAmpr.sprx the game already has (otherwise that one stays).
    std::string ampr_emu = "auto";
    // For "ampr_emu" jobs: which AMPR emulator (a component id,
    // "ampr_runtime" or "ampr_runtime_ng"); "" for the one in use.
    std::string emulator;
    // Encode sce_sys/pic*.dds again as BC1 from their PNGs (dds.hpp): half
    // the size, shown by the home screen in a console test. Opt-in.
    bool bc1_pictures = false;
    // FPKG output of a PS5 game: package an AMPR emulator the input carries
    // (and its packs) as they are. By default (issue #7) they are left out:
    // installed, the game has the console's own APR.
    bool keep_ampr_emu = false;
    // Convert: the game's update (a dump folder, image or package of it),
    // merged into the game on the way (game_update.hpp): the output is the
    // game at the update's version. Not for dumps (a running game's tree is
    // already the console's union with its update), nor with delete_source.
    std::string update;
    // (game: "next" waits for whichever game starts first, then becomes
    // that game's title ID.)
    // Turn a running game's encrypted executables into plain ELFs on the way
    // (self_extract.hpp; the console decrypts them). PS5 only, folder input
    // (a mounted game under /mnt/sandbox/pfsmnt/...). Opt-in, experimental.
    bool decrypt_self = false;
    // With decrypt_self: keep the decrypted executables as plain ELFs instead
    // of fake-signing them as ps5-app-dumper's elf2fself does.
    bool decrypt_self_plain = false;
    // Dump a game while it runs (PS5): its title ID. The engine reads the
    // game's mounted tree (games.hpp; `input` is set from it), always with
    // decrypt_self and fake-signed executables, and the job waits queued
    // until the game is running and settled.
    std::string game;
    // After a successful conversion: compare the output with the input file
    // by file, then delete the input (only if they match).
    bool delete_source = false;
    bool verify = true; // the comparison before delete_source
    // After a successful conversion that keeps the source: rename it to
    // ".name", which ShadowMount+ does not scan, so it switches to the output.
    // Installs of an image or game folder here (and convert with
    // install_after): the same once installed, so ShadowMount+ stops mounting
    // the image over the installed game.
    bool hide_source = false;
    // The engine that sent this job here (peers::Identity::id), "" for this
    // engine's own page; it sees and changes only the jobs it sent.
    std::string origin;
    // serve_package: the name the other engine reads the package under
    // (served_packages.hpp; that engine's install job picks it).
    std::string token;
    // FPKG output: the outer PFS seed as 32 hex digits ("" = random), so a
    // package can be made byte-identical to another (tests).
    std::string seed;

    JsonValue to_json() const;
    static Result<JobSpec> from_json(const JsonValue& json);
};

enum class JobState { queued, running, done, failed, cancelled, interrupted, paused };
const char* state_name(JobState state);

struct Job {
    std::uint64_t id = 0;
    JobSpec spec;
    JobState state = JobState::queued;
    std::string stage;
    std::uint64_t done = 0;
    std::uint64_t total = 0;
    std::int64_t created = 0; // Unix seconds
    std::int64_t started = 0;
    std::int64_t finished = 0;
    // Seconds it ran before `started` (earlier runs it continues from, such
    // as before a pause); `started` is the start of the latest run.
    std::int64_t ran_before = 0;
    std::string error;
    JsonValue result; // the conversion report
    std::uint32_t auto_resumes = 0; // times it was continued after the engine stopped mid-run
    // Its steps (job_steps.hpp), the one it is at (-1: none yet, the size
    // when it is done) and the overall progress in thousandths, which never
    // goes back while it runs.
    std::vector<std::string> plan;
    int step = -1;
    std::uint32_t overall = 0;

    JsonValue to_json() const;
    static Result<Job> from_json(const JsonValue& json);
    // Seconds spent running, over every run it continues from; -1 if it
    // never ran.
    std::int64_t elapsed(std::int64_t now) const;
};

// Runs one job. `progress` returns false to cancel.
using JobRunner = std::function<Result<JsonValue>(const JobSpec&, const ProgressFn& progress)>;

struct QueueHooks {
    JobRunner run;
    std::function<void(const Job&)> on_finished; // notification, log
    std::function<void()> while_running;         // keep the console awake
    std::function<void(const std::string&)> log;
    // Checkpoints the runner keeps for interrupted jobs.
    std::function<bool(const JobSpec&)> has_checkpoint;
    std::function<void(const JobSpec&)> discard_checkpoint;
    // Whether a queued job may start now (a game dump waits for its game);
    // missing: always. Called with the queue locked: no I/O, no locking it.
    std::function<bool(const JobSpec&)> ready;
    // Every progress report of a running job (outside the lock).
    std::function<void(const Job&)> on_progress;
    // Called as a job starts, outside the lock: may fill in its spec (a dump
    // of "the next game" learns which game); kept with the job. An error
    // fails the job.
    std::function<Status(JobSpec&)> prepare;
    // Whether a game dump's game still runs (checked while it runs and after
    // it fails, outside the lock). A dump whose game closed goes back to
    // waiting, keeping its checkpoint, instead of failing.
    std::function<bool(const JobSpec&)> game_running;
    // A dump that went back to waiting because its game closed.
    std::function<void(const Job&)> on_game_closed;
};

class JobQueue {
public:
    JobQueue(std::string state_dir, QueueHooks hooks);
    ~JobQueue();

    // Reads jobs.json (missing is fine) and starts the worker.
    Status start();
    void stop(); // cancels the running job and joins the worker

    Result<Job> add(JobSpec spec);
    // Queued or paused: cancelled; running: asked to stop. Its checkpoint
    // and partial output are deleted.
    Status cancel(std::uint64_t id);
    // Running: stopped, keeping its checkpoint; queued: held. Either way it
    // waits as paused until resume().
    Status pause(std::uint64_t id);
    Status resume(std::uint64_t id);
    // Swaps a queued or paused job with the next one up (-1) or down (+1)
    // among the queued and paused jobs; the order is the order they run in.
    Status move(std::uint64_t id, int direction);
    // Finished jobs only.
    Status remove(std::uint64_t id);
    // A failed, cancelled or interrupted job queued again (new id).
    Result<Job> retry(std::uint64_t id);
    // Removes every finished job.
    void clear_finished();

    // Looks at the queued jobs again (after what `ready` answers changed).
    void poke();

    std::vector<Job> list() const;
    std::optional<Job> get(std::uint64_t id) const;
    bool busy() const;

private:
    void worker();
    void save_locked() const;
    Job* find_locked(std::uint64_t id);
    // Deletes a dropped job's checkpoint unless a waiting job writes the same output.
    void discard(const JobSpec& spec);

    std::string state_dir_;
    QueueHooks hooks_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::vector<Job> jobs_; // oldest first
    std::uint64_t next_id_ = 1;
    std::uint64_t running_id_ = 0;
    std::atomic<bool> cancel_running_{false};
    std::atomic<bool> pause_running_{false};
    bool stopping_ = false;
    std::thread thread_;
};

std::int64_t unix_now();

} // namespace alembic::engine
