// SPDX-License-Identifier: GPL-3.0-or-later
#include "jobs.hpp"

#include "games.hpp"
#include "job_steps.hpp"
#include "text_file.hpp"

#include "alembic/io.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace alembic::engine {

namespace {

constexpr std::size_t kKeepFinished = 200;

bool finished(JobState s) { return s != JobState::queued && s != JobState::running && s != JobState::paused; }
// Jobs still to run, in their order.
bool waiting(JobState s) { return s == JobState::queued || s == JobState::paused; }
constexpr std::uint32_t kMaxAutoResumes = 3; // a job that keeps stopping the engine is left alone

// AtomicOutput writes "<output>.<16 hex>.tmp" next to the output; a crash
// leaves it behind.
void remove_stale_temp_files(const std::string& output, const std::function<void(const std::string&)>& log) {
    if (output.empty() || output.back() == '/') return;
    std::size_t slash = output.rfind('/');
    std::string dir = slash == std::string::npos ? "." : output.substr(0, slash);
    std::string prefix = output.substr(slash == std::string::npos ? 0 : slash + 1) + ".";
    auto names = list_directory(dir);
    if (!names.ok()) return;
    for (const std::string& name : *names) {
        if (name.size() != prefix.size() + 16 + 4 || name.compare(0, prefix.size(), prefix) != 0 ||
            name.compare(name.size() - 4, 4, ".tmp") != 0)
            continue;
        std::string path = dir + "/" + name;
        if (remove_file(path).ok() && log) log("removed " + path + " left by an interrupted job");
    }
}

} // namespace

std::int64_t unix_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

const char* state_name(JobState s) {
    switch (s) {
    case JobState::queued: return "queued";
    case JobState::running: return "running";
    case JobState::done: return "done";
    case JobState::failed: return "failed";
    case JobState::cancelled: return "cancelled";
    case JobState::interrupted: return "interrupted";
    case JobState::paused: return "paused";
    }
    return "failed";
}

JsonValue JobSpec::to_json() const {
    JsonValue j = JsonValue::object();
    j.set("kind", kind);
    j.set("input", input);
    j.set("output", output);
    if (!output_dir.empty()) j.set("output_dir", output_dir);
    if (!output_name.empty()) j.set("output_name", output_name);
    j.set("to", to);
    j.set("level", level);
    j.set("pkg_compression", pkg_compression);
    if (!install_via.empty()) j.set("install_via", install_via);
    if (install_after) j.set("install_after", true);
    if (keep_package) j.set("keep_package", true);
    if (remove_backport) j.set("remove_backport", true);
    j.set("overwrite", overwrite);
    j.set("rebuild", rebuild);
    if (!passcode.empty()) j.set("passcode", passcode);
    j.set("cluster_size", cluster_size);
    j.set("lz4", lz4);
    j.set("lz4_profile", lz4_profile);
    j.set("lz4_level", lz4_level);
    j.set("lz4_runtime", lz4_runtime);
    j.set("lz4_unpack", lz4_unpack);
    j.set("zstd", zstd);
    j.set("zstd_level", zstd_level);
    j.set("zstd_unpack", zstd_unpack);
    j.set("ampr_emu", ampr_emu);
    if (!emulator.empty()) j.set("emulator", emulator);
    if (bc1_pictures) j.set("bc1_pictures", true);
    if (keep_ampr_emu) j.set("keep_ampr_emu", true);
    if (!update.empty()) j.set("update", update);
    if (!game.empty()) j.set("game", game);
    if (decrypt_self) j.set("decrypt_self", true);
    if (decrypt_self_plain) j.set("decrypt_self_plain", true);
    j.set("delete_source", delete_source);
    j.set("verify", verify);
    if (hide_source) j.set("hide_source", true);
    if (!origin.empty()) j.set("origin", origin);
    if (!token.empty()) j.set("token", token);
    if (!seed.empty()) j.set("seed", seed);
    return j;
}

Result<JobSpec> JobSpec::from_json(const JsonValue& j) {
    if (!j.is_object()) return make_error(Errc::invalid_argument, "a job must be a JSON object");
    JobSpec s;
    s.kind = j["kind"].str("convert");
    if (s.kind != "convert" && s.kind != "copy" && s.kind != "move" && s.kind != "install" && s.kind != "ampr_emu" && s.kind != "compare" &&
        s.kind != "case_scan" && s.kind != "serve_package")
        return make_error(Errc::invalid_argument,
                          "kind must be convert, copy, move, install, ampr_emu, compare, case_scan or serve_package");
    s.input = j["input"].str();
    s.output = j["output"].str();
    s.output_dir = j["output_dir"].str();
    s.output_name = j["output_name"].str();
    if (s.output_name.find('/') != std::string::npos || s.output_name == "." || s.output_name == "..")
        return make_error(Errc::invalid_argument, "output_name must be a plain file name");
    s.to = j["to"].str();
    s.level = static_cast<int>(j["level"].integer(6));
    s.pkg_compression = j["pkg_compression"].str("stored");
    if (s.pkg_compression != "stored" && s.pkg_compression != "kraken")
        return make_error(Errc::invalid_argument, "pkg_compression must be stored or kraken");
    s.install_via = j["install_via"].str();
    s.install_after = j["install_after"].boolean();
    s.keep_package = j["keep_package"].boolean();
    s.remove_backport = j["remove_backport"].boolean();
    if (s.install_after && s.delete_source)
        return make_error(Errc::invalid_argument, "installing and deleting the source are not done in one job");
    if (!s.install_via.empty() && s.install_via != "http")
        return make_error(Errc::invalid_argument, "install_via must be empty or http");
    s.overwrite = j["overwrite"].boolean();
    s.rebuild = j["rebuild"].boolean();
    s.passcode = j["passcode"].str();
    std::int64_t cluster = j["cluster_size"].integer(0);
    s.lz4 = j["lz4"].boolean();
    s.lz4_profile = j["lz4_profile"].str("auto");
    s.lz4_level = static_cast<int>(j["lz4_level"].integer(9));
    s.lz4_runtime = j["lz4_runtime"].str();
    s.lz4_unpack = j["lz4_unpack"].boolean();
    s.zstd = j["zstd"].boolean();
    s.zstd_level = static_cast<int>(j["zstd_level"].integer(5));
    s.zstd_unpack = j["zstd_unpack"].boolean();
    s.ampr_emu = j["ampr_emu"].str("auto");
    if (s.ampr_emu == "replace" && s.kind != "ampr_emu")
        return make_error(Errc::invalid_argument, "ampr_emu replace is only for ampr_emu jobs");
    s.emulator = j["emulator"].str();
    s.bc1_pictures = j["bc1_pictures"].boolean();
    s.keep_ampr_emu = j["keep_ampr_emu"].boolean();
    s.update = j["update"].str();
    s.decrypt_self = j["decrypt_self"].boolean();
    s.decrypt_self_plain = j["decrypt_self_plain"].boolean();
    s.game = j["game"].str();
    if (!s.game.empty()) {
        // Goes into paths: nothing but a title ID.
        if (s.game != "next" && !games::valid_title_id(s.game))
            return make_error(Errc::invalid_argument, "game must be a title ID such as PPSA01234, or next");
        if (s.kind != "convert") return make_error(Errc::invalid_argument, "game is only for convert jobs");
    }
    if (!s.emulator.empty() && s.kind != "ampr_emu")
        return make_error(Errc::invalid_argument, "emulator is only for ampr_emu jobs");
    if (!s.emulator.empty() && s.emulator != "ampr_runtime" && s.emulator != "ampr_runtime_ng")
        return make_error(Errc::invalid_argument, "emulator must be ampr_runtime or ampr_runtime_ng");
    if (s.ampr_emu != "auto" && s.ampr_emu != "always" && s.ampr_emu != "off" && s.ampr_emu != "replace")
        return make_error(Errc::invalid_argument, "ampr_emu must be auto, always, off or replace");
    s.delete_source = j["delete_source"].boolean();
    s.verify = j["verify"].boolean(true);
    if (!s.update.empty()) {
        if (s.kind != "convert") return make_error(Errc::invalid_argument, "update is only for convert jobs");
        if (!s.game.empty())
            return make_error(Errc::invalid_argument, "a dump reads the game with its installed update already");
        if (s.delete_source)
            return make_error(Errc::invalid_argument, "the source is not deleted when an update is merged into it");
    }
    s.hide_source = j["hide_source"].boolean();
    s.origin = j["origin"].str();
    s.token = j["token"].str();
    if (s.kind == "serve_package" && (s.token.size() != 32 || s.token.find_first_not_of("0123456789abcdef") != std::string::npos))
        return make_error(Errc::invalid_argument, "serve_package needs a token of 32 lowercase hex digits");
    s.seed = j["seed"].str();
    if (!s.seed.empty() && (s.seed.size() != 32 || s.seed.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos))
        return make_error(Errc::invalid_argument, "seed must be 32 hex digits");
    if ((s.kind == "copy" || s.kind == "move" || s.kind == "compare") && s.output.empty())
        return make_error(Errc::invalid_argument, "copy, move and compare need an output (compare: the second game)");
    if (s.input.empty() && s.game.empty()) return make_error(Errc::invalid_argument, "the job has no input"); // a dump: the engine picks it
    if (s.level < 0 || s.level > 9) return make_error(Errc::invalid_argument, "level must be 0-9");
    if (s.lz4_level < 1 || s.lz4_level > 12) return make_error(Errc::invalid_argument, "lz4_level must be 1-12");
    if (cluster < 0 || cluster > 0x2000000) return make_error(Errc::invalid_argument, "bad cluster_size");
    s.cluster_size = static_cast<std::uint32_t>(cluster);
    if (s.lz4 && s.lz4_unpack) return make_error(Errc::invalid_argument, "lz4 and lz4_unpack exclude each other");
    if (s.zstd_level < 1 || s.zstd_level > 22) return make_error(Errc::invalid_argument, "zstd_level must be 1-22");
    if (s.zstd && (s.lz4 || s.lz4_unpack || s.zstd_unpack))
        return make_error(Errc::invalid_argument, "zstd packs exclude LZ4 packs and unpacking");
    return s;
}

JsonValue Job::to_json() const {
    JsonValue j = JsonValue::object();
    j.set("id", id);
    j.set("spec", spec.to_json());
    j.set("state", state_name(state));
    j.set("stage", stage);
    j.set("done", done);
    j.set("total", total);
    j.set("created", created);
    j.set("started", started);
    j.set("finished", finished);
    if (ran_before) j.set("ran_before", ran_before);
    j.set("error", error);
    j.set("result", result);
    if (auto_resumes) j.set("auto_resumes", static_cast<std::uint64_t>(auto_resumes));
    // The steps for the Queue (0.6.6): labels in English, the page and app
    // translate them; `step` is the one it is at (steps' size when done).
    JsonValue steps = JsonValue::array();
    for (const std::string& s : plan) {
        JsonValue o = JsonValue::object();
        o.set("id", s);
        o.set("label", step_label(s, spec));
        steps.push(std::move(o));
    }
    j.set("steps", std::move(steps));
    const int count = static_cast<int>(plan.size());
    int at = step;
    if (state == JobState::done) at = count;
    else if (at < 0 && state == JobState::queued && !plan.empty() && plan[0] == "wait") at = 0;
    j.set("step", static_cast<std::int64_t>(at));
    j.set("overall", static_cast<std::uint64_t>(state == JobState::done ? 1000 : overall));
    return j;
}

Result<Job> Job::from_json(const JsonValue& j) {
    Job job;
    job.id = static_cast<std::uint64_t>(j["id"].integer(0));
    ALEMBIC_ASSIGN(job.spec, JobSpec::from_json(j["spec"]));
    std::string state = j["state"].str();
    for (JobState s : {JobState::queued, JobState::running, JobState::done, JobState::failed, JobState::cancelled,
                       JobState::interrupted, JobState::paused})
        if (state == state_name(s)) job.state = s;
    job.stage = j["stage"].str();
    job.done = static_cast<std::uint64_t>(j["done"].integer(0));
    job.total = static_cast<std::uint64_t>(j["total"].integer(0));
    job.created = j["created"].integer(0);
    job.started = j["started"].integer(0);
    job.finished = j["finished"].integer(0);
    job.ran_before = j["ran_before"].integer(0);
    job.error = j["error"].str();
    job.result = j["result"];
    job.auto_resumes = static_cast<std::uint32_t>(j["auto_resumes"].integer(0));
    for (const JsonValue& s : j["steps"].items()) job.plan.push_back(s["id"].str());
    if (job.plan.empty()) job.plan = plan_steps(job.spec); // saved by an engine before 0.6.6
    job.step = static_cast<int>(j["step"].integer(-1));
    job.overall = static_cast<std::uint32_t>(j["overall"].integer(0));
    if (job.id == 0) return make_error(Errc::invalid_data, "a saved job has no id");
    return job;
}

namespace {
// A run that stopped and will continue: its time joins ran_before (or, for
// a job that starts over, the time is dropped).
void set_aside(Job& job, bool continues = true) {
    job.ran_before = continues ? job.ran_before + std::max<std::int64_t>(0, job.finished - job.started) : 0;
    job.finished = 0;
    if (!continues) { // starts over: so does its progress
        job.step = -1;
        job.overall = 0;
    }
}
} // namespace

std::int64_t Job::elapsed(std::int64_t now) const {
    if (state == JobState::running) return ran_before + std::max<std::int64_t>(0, now - started);
    if (waiting(state)) return ran_before ? ran_before : -1; // the latest run is in ran_before
    if (!started) return -1;
    return ran_before + std::max<std::int64_t>(0, (finished ? finished : now) - started);
}

JobQueue::JobQueue(std::string state_dir, QueueHooks hooks)
    : state_dir_(std::move(state_dir)), hooks_(std::move(hooks)) {}

JobQueue::~JobQueue() { stop(); }

Status JobQueue::start() {
    std::string path = state_dir_ + "/jobs.json";
    if (path_exists(path)) {
        auto text = read_text(path);
        auto json = text.ok() ? parse_json(*text) : Result<JsonValue>(text.error());
        if (!json.ok()) {
            if (hooks_.log) hooks_.log("jobs.json is unreadable, starting empty: " + json.error().message);
        } else {
            next_id_ = static_cast<std::uint64_t>((*json)["next_id"].integer(1));
            for (const JsonValue& item : (*json)["jobs"].items()) {
                auto job = Job::from_json(item);
                if (!job.ok()) continue;
                if (job->state == JobState::running) {
                    remove_stale_temp_files(job->spec.output, hooks_.log);
                    if (hooks_.has_checkpoint && hooks_.has_checkpoint(job->spec) && job->auto_resumes < kMaxAutoResumes) {
                        // Continue it where its last checkpoint left off.
                        job->state = JobState::queued;
                        job->stage = "Continues from its checkpoint";
                        ++job->auto_resumes;
                        if (hooks_.log) hooks_.log("job " + std::to_string(job->id) + " continues from its checkpoint");
                    } else {
                        job->state = JobState::interrupted;
                        job->error = "the engine stopped while this job ran";
                        job->finished = unix_now();
                    }
                }
                next_id_ = std::max(next_id_, job->id + 1);
                jobs_.push_back(std::move(*job));
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = false;
        save_locked();
    }
    thread_ = std::thread([this] { worker(); });
    return {};
}

void JobQueue::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!thread_.joinable()) return;
        stopping_ = true;
        cancel_running_ = true;
    }
    wake_.notify_all();
    thread_.join();
}

void JobQueue::save_locked() const {
    JsonValue root = JsonValue::object();
    root.set("next_id", next_id_);
    JsonValue list = JsonValue::array();
    for (const Job& job : jobs_) list.push(job.to_json());
    root.set("jobs", std::move(list));
    Status s = make_parent_directories(state_dir_ + "/jobs.json");
    if (s.ok()) s = write_text(state_dir_ + "/jobs.json", root.dump());
    if (!s.ok() && hooks_.log) hooks_.log("cannot save jobs.json: " + s.error().message);
}

Job* JobQueue::find_locked(std::uint64_t id) {
    for (Job& job : jobs_)
        if (job.id == id) return &job;
    return nullptr;
}

Result<Job> JobQueue::add(JobSpec spec) {
    std::lock_guard<std::mutex> lock(mutex_);
    Job job;
    job.id = next_id_++;
    job.spec = std::move(spec);
    job.created = unix_now();
    if (!job.spec.game.empty()) job.stage = job.spec.game == "next" ? "Waiting for a game to start" : "Waiting for the game to start";
    job.plan = plan_steps(job.spec);
    jobs_.push_back(job);
    // Keep the newest finished jobs only.
    std::size_t finished_count = std::count_if(jobs_.begin(), jobs_.end(), [](const Job& j) { return finished(j.state); });
    for (auto it = jobs_.begin(); finished_count > kKeepFinished && it != jobs_.end();) {
        if (finished(it->state)) {
            it = jobs_.erase(it);
            --finished_count;
        } else {
            ++it;
        }
    }
    save_locked();
    wake_.notify_all();
    return job;
}

void JobQueue::discard(const JobSpec& spec) {
    if (!hooks_.discard_checkpoint) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const Job& j : jobs_)
            if ((waiting(j.state) || j.state == JobState::running) && j.spec.output == spec.output) return;
    }
    hooks_.discard_checkpoint(spec);
}

Status JobQueue::cancel(std::uint64_t id) {
    JobSpec dropped;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        Job* job = find_locked(id);
        if (!job) return make_error(Errc::invalid_argument, "no such job");
        if (job->state == JobState::running) {
            pause_running_ = false;
            cancel_running_ = true;
            return {};
        }
        if (!waiting(job->state)) return make_error(Errc::invalid_argument, "the job has already finished");
        job->state = JobState::cancelled;
        job->error = "cancelled";
        job->finished = unix_now();
        save_locked();
        if (hooks_.log) hooks_.log("job " + std::to_string(id) + " cancelled before it finished");
        dropped = job->spec;
    }
    discard(dropped);
    return {};
}

Status JobQueue::pause(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    Job* job = find_locked(id);
    if (!job) return make_error(Errc::invalid_argument, "no such job");
    if (job->state == JobState::running) {
        pause_running_ = true;
        cancel_running_ = true;
        job->stage = "Pausing";
        return {};
    }
    if (job->state != JobState::queued) return make_error(Errc::invalid_argument, "only queued or running jobs can be paused");
    job->state = JobState::paused;
    job->stage = "Paused";
    save_locked();
    return {};
}

Status JobQueue::resume(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    Job* job = find_locked(id);
    if (!job) return make_error(Errc::invalid_argument, "no such job");
    if (job->state != JobState::paused) return make_error(Errc::invalid_argument, "the job is not paused");
    job->state = JobState::queued;
    job->stage = "";
    save_locked();
    wake_.notify_all();
    return {};
}

Status JobQueue::move(std::uint64_t id, int direction) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(jobs_.begin(), jobs_.end(), [&](const Job& j) { return j.id == id; });
    if (it == jobs_.end()) return make_error(Errc::invalid_argument, "no such job");
    if (!waiting(it->state)) return make_error(Errc::invalid_argument, "only queued or paused jobs can be moved");
    std::ptrdiff_t i = it - jobs_.begin(), step = direction < 0 ? -1 : 1;
    for (std::ptrdiff_t k = i + step; k >= 0 && k < static_cast<std::ptrdiff_t>(jobs_.size()); k += step) {
        if (!waiting(jobs_[static_cast<std::size_t>(k)].state)) continue;
        // Keep the jobs in between (running or finished) where they are.
        std::swap(jobs_[static_cast<std::size_t>(i)], jobs_[static_cast<std::size_t>(k)]);
        save_locked();
        return {};
    }
    return make_error(Errc::invalid_argument, direction < 0 ? "it is already first" : "it is already last");
}

Status JobQueue::remove(std::uint64_t id) {
    JobSpec dropped;
    bool drop = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = std::find_if(jobs_.begin(), jobs_.end(), [&](const Job& j) { return j.id == id; });
        if (it == jobs_.end()) return make_error(Errc::invalid_argument, "no such job");
        if (!finished(it->state)) return make_error(Errc::invalid_argument, "cancel the job first");
        drop = it->state != JobState::done;
        dropped = it->spec;
        jobs_.erase(it);
        save_locked();
    }
    if (drop) discard(dropped); // a failed job's partial output
    return {};
}

Result<Job> JobQueue::retry(std::uint64_t id) {
    JobSpec spec;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        Job* job = find_locked(id);
        if (!job) return make_error(Errc::invalid_argument, "no such job");
        if (job->state != JobState::failed && job->state != JobState::cancelled && job->state != JobState::interrupted)
            return make_error(Errc::invalid_argument, "only failed, cancelled or interrupted jobs can be retried");
        spec = job->spec;
    }
    return add(std::move(spec));
}

void JobQueue::clear_finished() {
    std::vector<JobSpec> dropped;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const Job& j : jobs_)
            if (finished(j.state) && j.state != JobState::done) dropped.push_back(j.spec);
        jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [](const Job& j) { return finished(j.state); }), jobs_.end());
        save_locked();
    }
    for (const JobSpec& s : dropped) discard(s);
}

std::vector<Job> JobQueue::list() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return jobs_;
}

std::optional<Job> JobQueue::get(std::uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const Job& job : jobs_)
        if (job.id == id) return job;
    return std::nullopt;
}

void JobQueue::poke() {
    std::lock_guard<std::mutex> lock(mutex_);
    wake_.notify_all();
}

bool JobQueue::busy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_id_ != 0;
}

void JobQueue::worker() {
    for (;;) {
        JobSpec spec;
        std::uint64_t id = 0;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            // The first queued job that may start: a game dump waiting for its
            // game does not hold up the jobs behind it.
            auto startable = [&](const Job& j) { return j.state == JobState::queued && (!hooks_.ready || hooks_.ready(j.spec)); };
            wake_.wait(lock, [&] { return stopping_ || std::any_of(jobs_.begin(), jobs_.end(), startable); });
            if (stopping_) return;
            Job* job = nullptr;
            for (Job& j : jobs_)
                if (startable(j)) {
                    job = &j;
                    break;
                }
            job->state = JobState::running;
            job->started = unix_now();
            job->stage = "Starting";
            job->done = job->total = 0;
            id = running_id_ = job->id;
            spec = job->spec;
            cancel_running_ = false;
            pause_running_ = false;
            save_locked();
        }
        if (hooks_.prepare) {
            Status ready = hooks_.prepare(spec);
            std::optional<Job> failed;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (Job* job = find_locked(id)) {
                    if (ready.ok()) {
                        job->spec = spec;
                    } else {
                        job->state = JobState::failed;
                        job->error = ready.error().message;
                        job->finished = unix_now();
                        failed = *job;
                    }
                }
                if (!ready.ok()) running_id_ = 0;
                save_locked();
            }
            if (failed) {
                if (hooks_.log) hooks_.log("job " + std::to_string(id) + " failed: " + failed->error);
                if (hooks_.on_finished) hooks_.on_finished(*failed);
                continue;
            }
            if (!ready.ok()) continue; // the job was removed meanwhile
        }
        if (hooks_.log) hooks_.log("job " + std::to_string(id) + " started: " + spec.input);

        // A dump stops when its game closes (looked at every 2 s at most).
        bool game_gone = false;
        auto last_look = std::chrono::steady_clock::now();
        std::string logged_stage;
        ProgressFn progress = [&](const ProgressEvent& e) {
            // Each stage it enters, in the log with its time (where a slow one sits).
            if (hooks_.log && e.stage != logged_stage) {
                logged_stage = std::string(e.stage);
                hooks_.log("job " + std::to_string(id) + ": " + logged_stage);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (Job* job = find_locked(id)) {
                    job->stage = std::string(e.stage);
                    job->done = e.done;
                    job->total = e.total;
                    if (auto s = step_for_stage(job->stage)) job->step = static_cast<int>(place_step(job->plan, *s));
                    if (job->step >= 0) {
                        // A stage only counts within its own step: a brief one in between leaves the bar alone.
                        const bool in_step = step_for_stage(job->stage).has_value();
                        const std::uint32_t now = overall_permille(static_cast<std::size_t>(job->step), job->plan.size(),
                                                                   in_step ? e.done : 0, in_step ? e.total : 0);
                        job->overall = std::max(job->overall, now);
                    }
                }
            }
            if (hooks_.on_progress && !spec.game.empty()) { // game dumps only: a copy per report
                std::optional<Job> now = get(id);
                if (now) hooks_.on_progress(*now);
            }
            if (hooks_.while_running) hooks_.while_running();
            if (!spec.game.empty() && hooks_.game_running && !game_gone) {
                const auto now = std::chrono::steady_clock::now();
                if (now - last_look >= std::chrono::seconds(2)) {
                    last_look = now;
                    game_gone = !hooks_.game_running(spec);
                }
            }
            return !cancel_running_.load() && !game_gone;
        };
        Result<JsonValue> result = hooks_.run(spec, progress);

        // A dump whose game closed (stopped by the check above, or failed
        // reading a tree that went away) waits for the game again; a
        // cancel or pause the person asked for still counts as that.
        if (!result.ok() && !spec.game.empty() && !stopping_ && !pause_running_ && !cancel_running_ && !game_gone &&
            hooks_.game_running && !hooks_.game_running(spec))
            game_gone = true;
        // Whether the job left a checkpoint (asked before taking the lock).
        bool stopped = !result.ok() && (result.error().code == Errc::cancelled || cancel_running_ || game_gone);
        bool kept = stopped && hooks_.has_checkpoint && hooks_.has_checkpoint(spec);
        Job copy;
        bool drop = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            running_id_ = 0;
            Job* job = find_locked(id);
            if (!job) continue;
            job->finished = unix_now();
            if (result.ok()) {
                job->state = JobState::done;
                job->result = std::move(*result);
                job->stage = "Done";
            } else if (stopped && stopping_) {
                // The engine is stopping: a job with a checkpoint continues at the next start.
                job->state = kept ? JobState::queued : JobState::interrupted;
                job->error = kept ? "" : "the engine was stopped";
                job->stage = kept ? "Continues when the engine starts" : job->stage;
                if (kept) set_aside(*job);
            } else if (game_gone && !cancel_running_ && !pause_running_) {
                job->state = JobState::queued;
                job->error.clear();
                job->stage = kept ? "Game closed: continues at its next launch" : "Game closed: starts over at its next launch";
                set_aside(*job, kept);
            } else if (stopped && pause_running_) {
                job->state = JobState::paused;
                job->stage = kept ? "Paused" : "Paused; starts over when resumed";
                set_aside(*job, kept);
            } else if (stopped) {
                job->state = JobState::cancelled;
                job->error = "cancelled";
                drop = true;
            } else {
                job->state = JobState::failed;
                job->error = result.error().message;
            }
            pause_running_ = false;
            save_locked();
            copy = *job;
        }
        if (drop) discard(copy.spec);
        if (copy.state == JobState::paused || copy.state == JobState::queued) {
            if (hooks_.log) hooks_.log("job " + std::to_string(id) + " " + state_name(copy.state) + (game_gone ? " (its game closed)" : ""));
            if (game_gone && hooks_.on_game_closed) hooks_.on_game_closed(copy);
            continue;
        }
        if (hooks_.log)
            hooks_.log("job " + std::to_string(id) + " " + state_name(copy.state) +
                       (copy.error.empty() ? "" : ": " + copy.error));
        if (hooks_.on_finished) hooks_.on_finished(copy);
    }
}

} // namespace alembic::engine
