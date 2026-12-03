// SPDX-License-Identifier: GPL-3.0-or-later
// What differs between the PS5 payload and a PC build of the engine.
#pragma once

#include "alembic/result.hpp"
#include "alembic/self_extract.hpp"
#include "json_value.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace alembic::engine::platform {

const char* name(); // "ps5" or "host"
// The system it runs on, for people: "macOS 15.4 (arm64)", "Windows 11
// (build 26100, x64)", "Ubuntu 24.04 LTS (x86_64)", "PS5".
std::string os_description();
// A system notification on the PS5; a line on stderr elsewhere.
void notify(const std::string& message);
// The console's plain text toast (sceKernelSendNotificationRequest, as the
// payload SDK's samples and ampr-emu-ng send): not kept in the notification
// list, for a running dump's progress. A line on stderr elsewhere.
void debug_notify(const std::string& message);
// The process of a running game, by its title ID: > 0 its pid, 0 when no
// process has it, -1 when the system cannot say (a PC). Lists processes and
// asks each one's title ID (sceKernelGetAppInfo), as ShadowMount+ does.
int game_process(const std::string& title_id);
// Calls `on_exit` (from a thread of its own) as soon as process `pid` ends;
// it stops watching when the returned object is destroyed. Null when it
// cannot watch (a PC, or the system refused).
std::shared_ptr<void> watch_process_exit(int pid, std::function<void()> on_exit);
// What a process is doing, read-only (sysctl kern.proc, nothing attaches to
// it): its record, every thread's state and what it waits on (wait message,
// lock, wait channel) with how much each ran during `sample_ms`, its open
// files, its mapped objects and, if the kernel offers them, kernel stacks.
// Each part carries its own error. `pid` 0 is this process; `list` instead
// lists every process (pid, name, title ID, state). `raw` adds the first
// records as hex, for checking the struct layout. On a PC: {"error": ...}.
struct ProcessQuery {
    int pid = 0;
    int sample_ms = 1000;
    bool list = false;
    bool raw = false;
    bool sweep = false; // which kern.proc nodes exist, instead of the report
};
JsonValue process_report(const ProcessQuery& query);
// Every thread of process `pid` at one moment, through ptrace (the game
// stops for that moment, then goes on): its name, where it is (module +
// offset), the system call it waits in with its arguments, and the return
// addresses found in the first `scan_bytes` of its stack. The process's
// modules first. On a PC, or for this process: {"error": ...}.
// `stop_ms`: how long to wait for it to stop; past that it stays attached
// and the next call for the same pid collects the stop and goes on.
JsonValue process_stacks(int pid, int scan_bytes, int stop_ms);
// The same without stopping anything: every thread's saved registers read
// from kernel memory (offsets found on this engine's own thread first),
// for a thread ptrace cannot stop. `pid` 0: the calibration alone.
JsonValue process_kthreads(int pid, int scan_bytes, int tid_window);
// The icon notifications show from now on: the PNG is written to `path` (in
// the state folder) for the console's notification service to read. Until
// then, or when writing fails, they show the console's download icon. Does
// nothing on a PC.
void set_notification_icon(const std::string& path, const std::uint8_t* png, std::size_t size);
// Keeps the console out of rest mode while a job runs; call every few seconds.
void keep_awake();
// The console's "Enter button" setting: "cross" or "circle" ("" when unknown,
// or not on a PS5). The page shows its button hints to match.
std::string enter_button();
// The console's (or the PC's) language as a two-letter code: "tr", "ja", ...
std::string system_language();
// Where browsing, inputs and outputs are allowed by default.
std::vector<std::string> default_roots();
// Whether a root can be used now. On the PS5 the /mnt/usbN and /mnt/extN
// folders always exist; only a mounted drive counts (writing into an empty
// mount folder would land on the system storage).
bool root_available(const std::string& root);
// Suggested destinations: label + folder (it may not exist yet; outputs
// create their folders). Only for available roots.
struct Location {
    std::string label;
    std::string path;
};
std::vector<Location> suggested_locations();
// Hands a .pkg file to the system installer (it appears in Downloads and
// installs in the background). `content_id` and `title` (from the package's
// param.json; may be empty) name it in Downloads, `icon_url` (http://127.0.0.1/...
// of an icon0.png, pkg_sources::add_icon; may be empty) pictures it there.
// Not available on a PC.
Status install_package(const std::string& path, const std::string& content_id, const std::string& title,
                       const std::string& icon_url = "");
// Downloads `url` (HTTPS, redirects followed) into memory, at most
// `max_bytes`. On the PS5 the trust anchors are the GitHub CA certificates in
// github_ca.inc; on a PC it runs curl.
Result<std::vector<std::uint8_t>> http_get(const std::string& url, std::size_t max_bytes);
// Windows: when the engine has a console window of its own (started by a
// double-click), waits for Enter so an error at start stays readable.
// Elsewhere it does nothing.
void pause_before_exit();
// The name the console's process list shows for the payload (the ELF
// loader names every payload "payload.elf"). Does nothing on a PC.
void set_process_name(const char* name);
// Fills `out` from the system's random generator (for keys); fails rather
// than give weaker bytes.
Status secure_random(std::uint8_t* out, std::size_t size);

// Decrypts a game's SELF executables through the console's own loader, for the
// convert `decrypt_self` option (self_extract.hpp). Returns a callback on the
// PS5 when the firmware is known; null otherwise, with `why` set (a PC, or an
// unrecognised firmware). The callback patches live kernel memory for each
// segment it maps, under a lock; use it only on a folder of a running game.
self_extract::Decryptor self_decryptor(std::string* why);

// The CPUs this thread may run on ("0-3,8"), or "" when the system does not say.
std::string cpu_affinity();

// This thread's core mask and priority as the console's kernel reports them
// ("mask 0x..., prio N"), and changing them (`mask` 0 or `prio` < 0: left
// alone); the text says what each call returned. For /api/bench's
// experiments; "" on PCs.
std::string thread_cpu();
std::string set_thread_cpu(std::uint64_t mask, int prio);
// Where apps and browsers download files (the Images tab lists the packages
// there): /data/downloads on the PS5; on a PC the system's own Downloads
// folder (Windows' known folder, Linux's XDG_DOWNLOAD_DIR, ~/Downloads).
std::string downloads_folder();
// Where the engine keeps its queue and log.
std::string default_state_dir();

// The home-screen shortcut: a stub title in the Media tab whose param.json
// has a deeplinkUri, so the console opens the engine's page in its browser.
// Only on the PS5.
inline constexpr const char* kLauncherTitleId = "ALEM00001";
bool launcher_supported();
// How the system installer was found, or why not (for Settings).
std::string launcher_problem();
// Whether the shortcut is in place: its files in /user/app are there (the
// system keeps no record Alembic can rely on across firmwares).
bool launcher_installed();
// Whether the system's copy in /user/appmeta/<id>/param.json exists.
bool launcher_recorded();
// What /user/appmeta/<id> holds, for Settings ("no folder", or its files).
std::string launcher_record_note();
// Whether /user/app/<id>/sce_sys holds exactly the files install_launcher
// would write for this port and icon (it removes them when registering fails).
bool launcher_current(std::uint16_t port, const std::uint8_t* icon_png, std::size_t icon_size);
// Writes /user/app/<id>/sce_sys/{param.json,icon0.png} pointing at
// http://127.0.0.1:<port>/ and registers it. Does nothing when those files are
// already current, unless `again` (then it unregisters and registers it anew):
// on firmwares without AppInstallTitleDir, registering re-registers every app
// in /user/app, which has crashed a game that was starting at the time.
Status install_launcher(std::uint16_t port, const std::uint8_t* icon_png, std::size_t icon_size, bool again = false);
// Unregisters the shortcut and deletes its files.
Status remove_launcher();

#ifdef ALEMBIC_EXPERIMENTS
// Dev builds only (src/engine/experiment.hpp).
// sceAppInstUtilAppInstallAll(NULL) with ShellCore's auth ID for the call:
// its return code. Registers every title folder in /user/app.
Result<int> experiment_install_all();
// sceAppInstUtilAppInstallPkg(path, &info): ps5-patchdl (GPL-3.0) notes it
// "only writes the app metadata, no content". `shellcore_auth` raises the
// auth ID for the call.
struct ExperimentPkgResult {
    int rc = 0;
    std::string content_id;
    int type = 0, platform = 0;
};
Result<ExperimentPkgResult> experiment_install_pkg(const std::string& path, bool shellcore_auth);
// For each name, whether `module` (loaded from `path` when it is not yet)
// exports it, looked up by name.
Result<std::vector<bool>> experiment_symbols(const std::string& module, const std::string& path,
                                             const std::vector<std::string>& names);
#endif

} // namespace alembic::engine::platform
