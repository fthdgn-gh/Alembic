// SPDX-License-Identifier: GPL-3.0-or-later
// Alembic's console app: the engine's web page, drawn natively. The same
// sections (Files, Queue, Components, Settings), dialogs and texts, over the
// same API; the engine does all the work.
#pragma once

#include "app/format.hpp"
#include "app/i18n.hpp"
#include "engine/client.hpp"
#include "ui/draw.hpp"
#include "ui/ui.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <string>
#include <vector>

namespace alembic::app {

// What the platform gives the app.
struct Platform {
    // Uploads RGBA pixels as a texture; 0 on failure.
    std::function<std::uint32_t(int w, int h, const std::uint8_t* rgba)> make_texture;
    std::function<void(std::uint32_t)> free_texture;
    // Sends an engine payload to the ELF loader: the app's own, else one it
    // downloaded before, else Alembic's release of the app's version from
    // GitHub (`status` says what it is doing). False (and why) when there is
    // none or the loader does not answer. Runs on a worker thread. Empty on a PC.
    std::function<bool(std::string* why, const std::function<void(const std::string&)>& status)> start_engine;
    // Closes the app the clean way (PS5: the system closes the title).
    std::function<void()> quit;
    // Reads and writes the app's own small files (preferences).
    std::function<bool(const std::string& name, std::string* data)> read_file;
    std::function<bool(const std::string& name, const std::string& data)> write_file;
    std::uint32_t logo = 0;  // the app's icon as a texture
    bool console = false;    // running on a PS5
    std::string version;     // the app's version
};

struct Entry {
    std::string name, path, kind, peer;
    double size = -1;
    std::int64_t mtime = 0;
    bool game = false, ftp = false, shared = false;
    bool has_size() const { return size >= 0; }
};
Entry entry_from(const JsonValue& v);
bool is_convertible(const Entry& e);
// "EXFAT", "FOLDER", ... for a kind (lib/kinds.ts KIND_LABEL); "" when unknown.
const char* kind_label(const std::string& kind);

struct Meta {
    std::string title, title_id, content_id, version;
    std::string platform; // "ps4", "ps5" or "" (engines before 0.3.2 send none)
    std::string packs;    // asset packs: "lz4", "zstd" or "" (engines before 0.4.3 send none)
    bool icon = false;
    bool update = false;  // a PS5 update package: installed as it is, never converted (0.8.5)
};

enum class Tab { images, files, queue, deps, settings };

enum class Glyph { cross, circle, square, triangle, l1r1, l2r2, dpad, options };
struct Hint {
    Glyph glyph;
    std::string label;
};

class App;

// A dialog over the page (Overlay.tsx): only the top one takes input.
class Overlay {
public:
    virtual ~Overlay() = default;
    virtual void build(Ui& ui, App& app) = 0;
    virtual std::vector<Hint> hints(App& app);
    // ○: closes by default.
    virtual void back(App& app);
    // □, the dialog's second action.
    virtual void square(App&) {}
    int key = 0;
    bool closing = false;
    int opened_frame = 0;  // takes input from the frame after it opened
};

// Buttons of a dialog sheet; see sheet() in dialogs.hpp.
class FilesPage;
class QueuePage;
class DepsPage;
class ImagesPage;
class SettingsPage;

class App {
public:
    App(Engine& engine, Platform platform);
    ~App();

    // One frame: input, then everything drawn into ui.list.
    void frame(Ui& ui);

    // ---- what the engine says (state/engine.ts) ----
    Engine& engine;
    Platform platform;
    JsonValue info;          // /api/info (null until it answers)
    JsonValue space;         // /api/fs/space
    JsonValue locations;     // /api/locations
    JsonValue servers;       // /api/servers: network servers (FTP, SMB, WebDAV)
    JsonValue peer_drives;   // /api/peer-drives
    JsonValue peers;         // /api/peers
    std::vector<JsonValue> jobs;  // this engine's, then other engines' that involve it
    std::string not_connected;    // why the engine cannot be reached
    bool answered = false;        // it answered once
    bool any_paired() const;
    bool is_ps5() const { return info["platform"].str() == "ps5"; }

    void load_info();
    // The app's package update was asked for: once the engine has it
    // downloaded, say so and close (the engine installs it when the app is
    // gone). Runs on every tab.
    void close_for_package_update();
    // Speaks `code` once its table is here (fetched from the engine when not).
    void use_language(const std::string& code);
    void refresh_jobs(bool remote_now = false);
    // Settings > Restart the engine (after the question): the engine starts
    // a copy of itself; an engine that can't (none found, or before 0.3.0)
    // is stopped and the app's own engine started, when that is not older.
    void restart_engine();
    // Sends the app's own engine to the ELF loader (Settings, once the engine stopped).
    void start_own_engine();
    bool restarting() const { return restart_ != Restart::none; }
    void load_peers();

    // ---- requests ----
    using Done = std::function<void(const Reply&)>;
    // `lane` -1: chosen by the request (lane_for), which is what callers want.
    void api(const std::string& method, const std::string& path, const JsonValue& body, Done done, int lane = -1,
             int timeout_ms = 8000);
    static int lane_for(const std::string& method, const std::string& path);
    void get(const std::string& path, Done done, int lane = -1) { api("GET", path, JsonValue(), std::move(done), lane); }
    void post(const std::string& path, const JsonValue& body, Done done, int lane = -1) {
        api("POST", path, body, std::move(done), lane);
    }
    // Calls `done` only when the request worked; else a toast says why.
    Done or_toast(std::function<void(const Reply&)> done);

    // ---- paths (state/paths.ts) ----
    const JsonValue* root_of(const std::string& path) const;  // a drive of space or peer_drives
    const JsonValue* peer_drive_of(const std::string& path) const;
    const JsonValue* server_of(const std::string& path) const;  // the network server a path is on
    // "FTP · nas:2121", "SMB · \\pc\Games", "WebDAV · nas:5005/dav" (state/paths.ts serverAddress).
    static std::string server_address(const JsonValue& server, bool with_user = false);
    static std::string on_server_text(const JsonValue& server);  // "On an SMB share", ...
    // A paired engine that is offline, when `path` is on it (from /api/peers).
    const JsonValue* offline_peer(const std::string& path) const;
    // "/peer/<id>" of a path on another engine, else "".
    static std::string peer_root(const std::string& path);
    std::string drive_name(const std::string& root) const;
    std::string shown_path(const std::string& path) const;
    std::string here_name() const;

    // ---- jobs (state/jobs.ts) ----
    static bool is_active(const JsonValue& j);
    static std::string job_key(const JsonValue& j);
    static std::string job_path(const JsonValue& j);
    double rate_of(const JsonValue& j) const;

    // ---- game info and icons (api/meta.ts) ----
    // The cached info of a path; asks for it when unknown (two at a time).
    // null while loading or when the path has none.
    const Meta* meta(const std::string& path, std::int64_t mtime, double size);
    // A PS5 update package (Install only), once its game info has come.
    bool is_update_package(const Entry& e) {
        const Meta* m = e.kind == "fpkg" ? meta(e.path, e.mtime, e.size) : nullptr;
        return m && m->update;
    }
    // True once the engine said this path has no game info.
    bool meta_none(const std::string& path, std::int64_t mtime, double size) const;
    std::uint32_t icon(const std::string& path, std::int64_t mtime);
    void clear_meta();

    // ---- the console's games, for dumping (state/games.ts; engines from 0.6.6) ----
    JsonValue running_games = JsonValue::array();  // GET /api/games/running's list
    JsonValue installed_games;                     // GET /api/games/installed; null when none (a PC engine, an older one)
    void load_running_games();
    void load_installed_games(std::function<void()> done = nullptr);
    // A game's title, version and icon by title ID (null while asked, or when none).
    const JsonValue* game_info(const std::string& id);
    std::uint32_t game_icon(const std::string& id);  // its icon as a texture, 0 until loaded
    // A dump's game in words: its title, else its title ID; the placeholder for "next".
    std::string dump_title(const JsonValue& j);
    // This engine's dump of a title (or of "next") queued, running or paused; nullptr when none.
    const JsonValue* dump_job_of(const std::string& id) const;
    // Opens the Queue on a job of this engine's.
    void show_job(std::int64_t id);
    std::string focus_job;  // the Queue focuses this job (job_key) when it draws it
    // The dump dialog (Convert for a game of the console's): `id` a title ID or "next".
    void open_dump(const std::string& id, const std::string& title, const std::string& version, bool icon, bool running);
    // "Installed games": every installed game, to dump when launched.
    void open_installed_games();

    // ---- Files (pages/files/browse.ts) ----
    std::string cwd;
    std::vector<Entry> entries;
    std::vector<Entry> image_entries;  // the Images tab's rows (ImagesPage fills it)
    // Which entries Files shows (issue #6, state/view.ts fileFilter): "all",
    // "packages", "images", "games" or "other" (prefs.json "filter.files").
    // Plain folders stay in every filter, to move around; the drives list is
    // never filtered. `shown` is what the list draws; `matching` the shown
    // ones a selection is made from (without the plain folders under a filter).
    std::vector<Entry> shown, matching;
    std::string file_filter() const;
    void set_file_filter(const std::string& f);
    void apply_filter();
    // The rows a selection is made from: the folder's shown ones in Files, the list's in Images.
    const std::vector<Entry>& rows() const { return tab == Tab::images ? image_entries : shown; }
    // What Select all ticks: the same, less a filter's plain folders.
    const std::vector<Entry>& all_rows() const { return tab == Tab::images ? image_entries : matching; }
    // "list" or "grid" for "files" or "images" (prefs.json; Files starts as
    // a list, Images as a grid).
    std::string view_mode(const std::string& which) const;
    void set_view_mode(const std::string& which, const std::string& mode);
    // Reads the Images tab's folders again (after a change made from it).
    void refresh_images();
    bool listing_loaded = false;
    std::string listing_path;
    std::string focus_after;  // the row to focus when the listing arrives
    bool focus_list = false;  // put the focus in the list then
    void browse(const std::string& path, const std::string& focus_key = "");
    void refresh_listing();
    // Selecting several entries (state/selection.ts): ✕ ticks a row, □ opens
    // the actions for the ticked ones (bulk.cpp), ○ ends it. One folder's.
    bool selecting = false;
    std::vector<std::string> selected;  // paths
    bool is_selected(const std::string& path) const;
    void toggle_selected(const std::string& path);
    void start_selecting(const Entry& e);
    void stop_selecting();
    std::vector<Entry> selected_entries() const;  // in list order
    void open_bulk_actions();

    // ---- sections, dialogs, toasts ----
    Tab tab = Tab::files;
    bool home_chosen_ = false;  // the first info said which tab to start on (Images on a PS5 engine)
    void show_tab(Tab t);
    void open(std::unique_ptr<Overlay> overlay);
    void close(Overlay* overlay);
    Overlay* top() const { return overlays_.empty() ? nullptr : overlays_.back().get(); }
    bool overlay_alive(int key) const;
    enum class Toast { info, ok, bad };
    void toast(const std::string& text, Toast kind = Toast::info);

    // ---- the page's per-browser settings, kept by the app ----
    JsonValue prefs;
    void save_prefs();
    std::vector<std::string> recent() const;
    void remember_folder(const std::string& path);

    // ---- actions shared by pages and dialogs ----
    // In Images (`lib`, the tab's item): the same, less what moves or renames
    // files, plus the update of the game's AMPR emulator.
    void open_actions(const Entry& e, const JsonValue* lib = nullptr);
    // Selecting a game: Install or Convert when it can be installed here, else
    // Convert at once (the page's openGame).
    void open_game(const Entry& e);
    // A package handed to the console's installer (the page's installPkg).
    void install_pkg(const Entry& e);
    void open_convert(const Entry& e);
    void open_convert(const std::vector<Entry>& list); // several games, a job each
    void open_dest(const Entry* e, const std::string& kind, const std::string& start,
                   std::function<void(const std::string& folder)> picked = nullptr);
    // Copy or move several entries into one folder, each keeping its name; `done` once queued.
    void open_dest_many(const std::vector<Entry>& list, const std::string& kind, const std::string& start,
                        std::function<void()> done);
    // `smp`: an image ShadowMount+ uses (it rescans and the toast says so).
    void toggle_hidden(const std::string& path, bool quiet = false, bool smp = true);
    void rename_entry(const Entry& e);
    void set_place(const std::string& path, bool add);
    void job_actions(const JsonValue& j);
    void clear_history();
    void get_needs(const JsonValue& plan, const std::string& intro, std::function<void(bool ok)> done);
    // Install… on images and game folders: each installed with no package file
    // (the page's install.tsx); `done` once some were queued.
    void install_games(const std::vector<Entry>& list, std::function<void()> done = {});
    // ShadowMount+'s backports of games about to be installed (install.tsx
    // backportsToRemove): asks whether to delete them once installed, then
    // calls `go` with the paths whose jobs get remove_backport (none when no
    // game has one); not at all when cancelled.
    void backports_to_remove(const std::vector<Entry>& list, std::function<void(std::vector<std::string>)> go);
    // What Install… asks after its confirmation (install.tsx installOptions),
    // each only where it applies: the backport, hiding an image ShadowMount+
    // mounts from where it is, keeping the AMPR emulator the game carries.
    // `go` gets each path's job fields; not called when cancelled.
    void install_options(const std::vector<Entry>& list, std::function<void(std::map<std::string, JsonValue>)> go);

    float time = 0.0f;

private:
    struct ToastItem {
        std::string text;
        Toast kind;
        float left;
        float age;
    };
    struct MetaSlot {
        bool done = false;
        bool has = false;
        Meta meta;
    };
    struct IconSlot {
        bool done = false;
        std::uint32_t texture = 0;
    };
    void pump_meta();
    void pump_icons();
    void draw_header(Ui& ui);
    void draw_hints(Ui& ui, const std::vector<Hint>& hints);
    void draw_toasts(Ui& ui);
    void draw_connecting(Ui& ui);
    std::vector<Hint> page_hints();
    void handle_global(Ui& ui);
    void tick(float dt);
    void sample(const JsonValue& j);
    void watch_incoming();
    void notice_update();

    std::function<void(hui::audio::Cue)> feedback_hook_;  // sounds while a frame runs
    std::vector<std::unique_ptr<Overlay>> overlays_;
    int next_key_ = 1;
    int frame_no_ = 0;
    std::vector<ToastItem> toasts_;
    std::map<std::string, MetaSlot> meta_;
    std::vector<std::string> meta_queue_;
    int meta_active_ = 0;
    std::map<std::string, IconSlot> icons_;
    int icons_active_ = 0;
    std::vector<std::pair<std::string, std::string>> icon_queue_;  // key, URL
    std::map<std::string, JsonValue> game_infos_;  // by title ID (null: asked, or none)
    float games_timer_ = 0.0f;
    bool close_for_package_ = false;
    float close_poll_ = 0.0f, close_waited_ = 0.0f, close_in_ = -1.0f;

    // jobs.ts bookkeeping
    struct Speed {
        double t = 0, done = 0, rate = 0;
        std::string stage;
    };
    std::map<std::string, Speed> speeds_;
    std::set<std::string> was_active_, known_, listed_;
    std::vector<JsonValue> remote_jobs_;
    double remote_at_ = -100;
    bool remote_busy_ = false;
    bool jobs_busy_ = false;
    bool info_busy_ = false;

    float jobs_timer_ = 0.0f, info_timer_ = 0.0f, incoming_timer_ = 0.0f, peers_timer_ = 0.0f;
    double clock_ = 0.0;  // seconds since start

    // starting the engine
    enum class Start { waiting, launching, sent, failed, none };
    Start start_ = Start::waiting;
    float start_timer_ = 0.0f;
    std::string start_error_;
    // restarting the engine: until it went away and answers again
    enum class Restart { none, waiting, start_own, launching };
    Restart restart_ = Restart::none;
    float restart_timer_ = 0.0f;
    bool restart_gone_ = false;
    std::string restart_from_;  // the engine's "started" before the restart
    // platform.start_engine on a worker (a download can take a while); `done`
    // runs on the main thread. False when one is already running.
    bool launch(std::function<void(bool ok, const std::string& why)> done);
    void finish_launch();
    std::thread launch_thread_;
    std::mutex launch_mutex_;
    bool launching_ = false, launch_finished_ = false, launch_ok_ = false;
    std::string launch_why_, launch_status_;
    std::function<void(bool, const std::string&)> launch_done_;
    float restart_poll_ = 0.0f;
    std::string lang_wanted_;   // the language use_language was last asked for
    std::string lang_loading_;  // the one being fetched
    bool first_browse_ = false;
    std::string update_told_;
    std::string mismatch_told_;  // the engine version the app-is-older notice was shown for
    int incoming_key_ = 0;
    std::string incoming_from_;

    std::unique_ptr<FilesPage> files_;
    std::unique_ptr<QueuePage> queue_;
    std::unique_ptr<DepsPage> deps_;
    std::unique_ptr<ImagesPage> images_;
    std::unique_ptr<SettingsPage> settings_;

    friend class FilesPage;
    friend class QueuePage;
    friend class DepsPage;
    friend class ImagesPage;
    friend class SettingsPage;
};

}  // namespace alembic::app
