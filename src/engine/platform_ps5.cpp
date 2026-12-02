// SPDX-License-Identifier: GPL-3.0-or-later
// PS5 payload side. Notifications follow ps5-payload-dev/sdk's samples/notify
// (GPL-3.0-or-later), their own icon drakmor/ShadowMountPlus's src/sm_log.c
// (GPL-3.0-or-later); keeping the console awake follows PS5-LZ4-Compression's
// src/lzc_power_guard.c (GPL-3.0-or-later).
#include <pthread.h>
#include <pthread_np.h>
#include <sys/cpuset.h>
#include "platform.hpp"
#include "https_ps5.hpp"

#include <algorithm>
#include "json_value.hpp"
#include "text_file.hpp"
#include "alembic/io.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <sys/event.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <thread>
#include <vector>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <ps5/kernel.h>

// sceAppInstUtilInstallByPackage, as in ps5-payload-dev/shsrv's
// bundles/pkg_install (GPL-3.0-or-later).
// Layouts checked against ps5-web-file-manager's src/pkg_installer.c
// (GPL-3.0-or-later), which asserts the same sizes: the system writes the
// whole PlaygoInfo, so a short one overflows.
struct PkgMetadata {
    const char* uri;
    const char* ex_uri;
    const char* playgo_scenario_id;
    const char* content_id;
    const char* content_name;
    const char* icon_url;
    std::uint32_t slot;
    std::uint32_t is_playgo_enabled;
};
static_assert(sizeof(PkgMetadata) == 0x38, "sceAppInstUtil metadata ABI");
struct PkgInfo {
    char content_id[48];
    int type;
    int platform;
};
struct PlaygoInfo {
    char languages[30][8];
    char scenario_ids[64][3];
    char content_ids[64][48];
    long unknown[810];
};
static_assert(sizeof(PlaygoInfo) == 0x2700, "sceAppInstUtil PlayGoInfo ABI");


extern "C" {
int sceAppInstUtilInitialize(void) __attribute__((weak));
int sceAppInstUtilInstallByPackage(const PkgMetadata*, PkgInfo*, PlaygoInfo*) __attribute__((weak));
int sceAppInstUtilAppInstallTitleDir(const char* title_id, const char* dir, void*) __attribute__((weak));
int sceAppInstUtilAppUnInstall(const char* title_id) __attribute__((weak));
int sceNotificationSend(int user_id, bool is_logged, const char* payload) __attribute__((weak));
// The payload SDK's layout (samples/hello_world): the text at offset 45.
struct NotifyRequest {
    char head[45];
    char message[3075];
};
int sceKernelSendNotificationRequest(int device, NotifyRequest* request, size_t size, int blocking);
// A process's application, as ShadowMount+ declares it (GPL-3.0).
struct AppInfo {
    uint32_t app_id;
    uint64_t unknown1;
    char title_id[14];
    char unknown2[0x3c];
};
int sceKernelGetAppInfo(pid_t pid, AppInfo* info) __attribute__((weak));
int sceSystemServicePowerTick(void) __attribute__((weak));
int sceSystemServiceParamGetInt(int param_id, int* value) __attribute__((weak));
int sceUserServiceInitialize(const int* priority) __attribute__((weak));
}

namespace alembic::engine::platform {

namespace {
constexpr int kSystemUser = 0xFE; // SCE_NOTIFICATION_LOCAL_USER_ID_SYSTEM
std::mutex g_icon_mutex;
std::string g_icon_url; // "" = the predefined download icon
}

const char* name() { return "ps5"; }

std::string os_description() { return "PS5"; }

void pause_before_exit() {}

// The loader names a payload with thr_set_name on its main thread
// (ps5-payload-dev/elfldr, elfldr_set_procname); process lists show that
// thread's name. Called from the main thread, so -1 (this thread) is it.
void set_process_name(const char* name) { syscall(SYS_thr_set_name, -1, name); }



void set_notification_icon(const std::string& path, const std::uint8_t* png, std::size_t size) {
    // Written only when it differs (the same file every start).
    std::string data(reinterpret_cast<const char*>(png), size);
    auto old = read_text(path, size + 1);
    if (!old.ok() || *old != data) {
        if (Status s = write_text(path, data); !s.ok()) {
            std::fprintf(stderr, "notification icon not written: %s\n", s.error().message.c_str());
            return;
        }
    }
    // Earlier icons (other names in the same folder: notify_icon*.png) go.
    std::string dir = path.substr(0, path.rfind('/')), name = base_name(path);
    if (auto names = list_directory(dir); names.ok())
        for (const std::string& n : *names)
            if (n != name && n.rfind("notify_icon", 0) == 0 && n.size() > 4 && n.compare(n.size() - 4, 4, ".png") == 0)
                (void)remove_file(dir + "/" + n);
    // The notification service sees the internal drive as /user/data, as
    // ShadowMount+ (/user/data/shadowmount/smp_icon.png) and the installer do.
    std::lock_guard<std::mutex> lock(g_icon_mutex);
    g_icon_url = path.rfind("/data/", 0) == 0 ? "/user" + path : path;
}

void notify(const std::string& message) {
    std::fprintf(stderr, "[notify] %s\n", message.c_str());
    if (!sceNotificationSend) return;
    std::string icon;
    {
        std::lock_guard<std::mutex> lock(g_icon_mutex);
        icon = g_icon_url.empty() ? "{\"type\":\"Predefined\",\"parameters\":{\"icon\":\"download\"}}"
                                  : "{\"type\":\"Url\",\"parameters\":{\"url\":" + json_quote(g_icon_url) + "}}";
    }
    // A plain toast with Alembic's icon (or the predefined download icon).
    std::string payload = "{\"rawData\":{\"viewTemplateType\":\"InteractiveToastTemplateB\","
                          "\"channelType\":\"Downloads\",\"useCaseId\":\"IDC\",\"toastOverwriteType\":\"No\","
                          "\"isImmediate\":true,\"priority\":100,\"viewData\":{"
                          "\"icon\":" + icon + ","
                          "\"message\":{\"body\":" +
                          json_quote(message) +
                          "},\"subMessage\":{\"body\":\"Alembic\"}}},"
                          "\"createdDateTime\":\"2026-01-01T00:00:00.000Z\",\"localNotificationId\":\"5940\"}";
    sceNotificationSend(kSystemUser, true, payload.c_str());
}

void debug_notify(const std::string& message) {
    std::fprintf(stderr, "[debug notify] %s\n", message.c_str());
    NotifyRequest req{};
    const std::size_t n = std::min(message.size(), sizeof(req.message) - 1);
    std::memcpy(req.message, message.data(), n);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

int game_process(const std::string& title_id) {
    if (!sceKernelGetAppInfo || title_id.empty()) return -1;
    // Every process (struct kinfo_proc each, its size first, the pid at 72:
    // ShadowMount+'s offsets for this kernel).
    constexpr std::size_t kPidOffset = 72;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    std::size_t size = 0;
    if (sysctl(mib, 4, nullptr, &size, nullptr, 0) != 0) return -1;
    std::vector<std::uint8_t> buf(size + 64 * 1024); // room for processes started meanwhile
    size = buf.size();
    if (sysctl(mib, 4, buf.data(), &size, nullptr, 0) != 0) return -1;
    for (std::size_t at = 0; at + sizeof(int) <= size;) {
        int record = 0;
        std::memcpy(&record, buf.data() + at, sizeof record);
        if (record <= static_cast<int>(kPidOffset + sizeof(pid_t)) || at + static_cast<std::size_t>(record) > size) return -1;
        pid_t pid = 0;
        std::memcpy(&pid, buf.data() + at + kPidOffset, sizeof pid);
        at += static_cast<std::size_t>(record);
        AppInfo info{};
        if (pid > 0 && sceKernelGetAppInfo(pid, &info) == 0 &&
            std::strncmp(info.title_id, title_id.c_str(), sizeof(info.title_id)) == 0)
            return static_cast<int>(pid);
    }
    return 0;
}

namespace {
struct ExitWatch {
    std::atomic<bool> stop{false};
    std::thread thread;
    ~ExitWatch() {
        stop = true;
        if (thread.joinable()) thread.join();
    }
};
} // namespace

std::shared_ptr<void> watch_process_exit(int pid, std::function<void()> on_exit) {
    if (pid <= 0) return nullptr;
    const int kq = kqueue();
    if (kq < 0) return nullptr;
    struct kevent change;
    EV_SET(&change, static_cast<uintptr_t>(pid), EVFILT_PROC, EV_ADD | EV_ENABLE, NOTE_EXIT, 0, nullptr);
    if (kevent(kq, &change, 1, nullptr, 0, nullptr) != 0) { // gone already, or refused
        close(kq);
        return nullptr;
    }
    auto watch = std::make_shared<ExitWatch>();
    ExitWatch* w = watch.get();
    w->thread = std::thread([w, kq, on_exit = std::move(on_exit)] {
        while (!w->stop) {
            struct kevent event;
            struct timespec wait = {0, 200 * 1000 * 1000};
            const int n = kevent(kq, nullptr, 0, &event, 1, &wait);
            if (n > 0 && event.filter == EVFILT_PROC && (event.fflags & NOTE_EXIT)) {
                on_exit();
                break;
            }
        }
        close(kq);
    });
    return watch;
}

void keep_awake() {
    // At most once every 20 seconds.
    static std::mutex mutex;
    static std::chrono::steady_clock::time_point last{};
    std::lock_guard<std::mutex> lock(mutex);
    auto now = std::chrono::steady_clock::now();
    if (last != std::chrono::steady_clock::time_point{} && now - last < std::chrono::seconds(20)) return;
    last = now;
    if (sceSystemServicePowerTick) sceSystemServicePowerTick();
}

std::string downloads_folder() { return "/data/downloads"; }

std::vector<std::string> default_roots() {
    std::vector<std::string> roots{"/data"};
    for (int i = 0; i < 8; ++i) roots.push_back("/mnt/usb" + std::to_string(i));
    for (int i = 0; i < 2; ++i) roots.push_back("/mnt/ext" + std::to_string(i));
    return roots;
}

bool root_available(const std::string& root) {
    struct stat st{};
    if (::stat(root.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    if (root.rfind("/mnt/", 0) != 0) return true;
    // A drive is mounted exactly on this folder.
    struct statfs fs{};
    return ::statfs(root.c_str(), &fs) == 0 && std::strcmp(fs.f_mntonname, root.c_str()) == 0;
}

std::vector<Location> suggested_locations() {
    // ShadowMount+ scans /data/homebrew and, on drives, <drive>/homebrew.
    std::vector<Location> out{{"Internal · homebrew (ShadowMount+)", "/data/homebrew"}, {"Internal storage", "/data"}};
    auto drive = [&](const std::string& root, const std::string& name) {
        if (!root_available(root)) return;
        out.push_back({name + " · homebrew", root + "/homebrew"});
        out.push_back({name, root});
    };
    for (int i = 0; i < 8; ++i) drive("/mnt/usb" + std::to_string(i), "USB " + std::to_string(i));
    for (int i = 0; i < 2; ++i) drive("/mnt/ext" + std::to_string(i), "Extended storage " + std::to_string(i));
    return out;
}

namespace {

std::string hex_code(int rc) {
    char code[16];
    std::snprintf(code, sizeof code, "0x%08x", static_cast<unsigned>(rc));
    return code;
}

} // namespace

Result<std::vector<std::uint8_t>> http_get(const std::string& url, std::size_t max_bytes) {
    return https_get(url, max_bytes);
}

namespace {



// The system installer's functions. The loader may leave the weak imports
// empty (seen on a console: the shortcut never ran), so they are also looked
// up at run time, loading the library first when needed, as
// PS5-LZ4-Compression's src/lzc_app_installer.c (GPL-3.0-or-later) does.
struct AppInstApi {
    int (*initialize)(void) = nullptr;
    int (*install_by_package)(const PkgMetadata*, PkgInfo*, PlaygoInfo*) = nullptr;
    int (*install_title_dir)(const char*, const char*, void*) = nullptr;
    int (*install_all)(void*) = nullptr;
    int (*uninstall)(const char*) = nullptr;
    int (*user_service_initialize)(const int*) = nullptr;
    std::string note; // how they were found, or why not
};

extern "C" int sceKernelLoadStartModule(const char*, std::size_t, const void*, std::uint32_t, void*, int*);

bool module_handle(const char* name, const char* path, std::uint32_t& handle, std::string& note) {
    if (kernel_dynlib_handle(-1, name, &handle) == 0) return true;
    int rc = sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr, nullptr);
    if (rc > 0 && kernel_dynlib_handle(-1, name, &handle) == 0) {
        note += std::string(name) + " loaded; ";
        return true;
    }
    note += std::string("cannot load ") + path + " (" + hex_code(rc) + "); ";
    return false;
}

template <typename F>
void pick(F& out, F linked, std::uint32_t handle, bool have, const char* symbol, const char* nid) {
    if (linked) { out = linked; return; }
    if (!have) return;
    intptr_t a = kernel_dynlib_dlsym(-1, handle, symbol);
    if (!a && nid) a = kernel_dynlib_resolve(-1, handle, nid);
    out = reinterpret_cast<F>(a);
}

const AppInstApi& appinst() {
    static AppInstApi api;
    static std::once_flag once;
    std::call_once(once, [] {
        std::uint32_t h = 0, uh = 0;
        bool have = module_handle("libSceAppInstUtil.sprx", "/system/common/lib/libSceAppInstUtil.sprx", h, api.note);
        bool uhave = module_handle("libSceUserService.sprx", "/system/common/lib/libSceUserService.sprx", uh, api.note);
        bool linked = sceAppInstUtilAppInstallTitleDir != nullptr;
        pick(api.initialize, sceAppInstUtilInitialize ? &sceAppInstUtilInitialize : nullptr, h, have, "sceAppInstUtilInitialize", nullptr);
        pick(api.install_by_package, sceAppInstUtilInstallByPackage ? &sceAppInstUtilInstallByPackage : nullptr, h, have, "sceAppInstUtilInstallByPackage", nullptr);
        pick(api.install_title_dir, sceAppInstUtilAppInstallTitleDir ? &sceAppInstUtilAppInstallTitleDir : nullptr, h, have, "sceAppInstUtilAppInstallTitleDir", "Wudg3Xe3heE");
        pick(api.install_all, decltype(api.install_all)(nullptr), h, have, "sceAppInstUtilAppInstallAll", nullptr);
        pick(api.uninstall, sceAppInstUtilAppUnInstall ? &sceAppInstUtilAppUnInstall : nullptr, h, have, "sceAppInstUtilAppUnInstall", nullptr);
        pick(api.user_service_initialize, sceUserServiceInitialize ? &sceUserServiceInitialize : nullptr, uh, uhave, "sceUserServiceInitialize", nullptr);
        api.note += linked ? "imports linked" : "imports looked up at run time";
        const std::pair<const char*, bool> found[] = {
            {"Initialize", api.initialize != nullptr}, {"AppInstallTitleDir", api.install_title_dir != nullptr},
            {"AppInstallAll", api.install_all != nullptr}, {"AppUnInstall", api.uninstall != nullptr},
            {"InstallByPackage", api.install_by_package != nullptr}};
        std::string missing;
        for (const auto& f : found)
            if (!f.second) missing += std::string(missing.empty() ? "" : ", ") + f.first;
        if (!missing.empty()) api.note += "; missing: " + missing;
    });
    return api;
}

int appinst_init() {
    static std::once_flag once;
    static int rc = 0;
    std::call_once(once, [] {
        // websrv, ps5-web-file-manager and Payload Manager all start the user
        // service before registering their shortcut.
        const AppInstApi& api = appinst();
        if (api.user_service_initialize) {
            int priority = 256;
            api.user_service_initialize(&priority);
        }
        rc = api.initialize ? api.initialize() : -1;
    });
    return rc;
}

} // namespace

Status install_package(const std::string& path, const std::string& content_id, const std::string& title,
                       const std::string& icon_url) {
    if (!appinst().initialize || !appinst().install_by_package)
        return make_error(Errc::unsupported, "the system installer is not available");
    int init = appinst_init();
    if (init) {
        char code[16];
        std::snprintf(code, sizeof code, "0x%08x", static_cast<unsigned>(init));
        return make_error(Errc::io, std::string("sceAppInstUtilInitialize failed: ") + code);
    }
    PkgMetadata meta{};
    std::string name = title.empty() ? path.substr(path.rfind('/') + 1) : title;
    // The installer runs in another process that sees the internal drive as
    // /user/data, not /data: ps5-web-file-manager's src/pkg_installer.c
    // (GPL-3.0-or-later) passes it that way. Given /data/..., it refuses the
    // package with 0x80b2150f (tried on a console, 2026-10-24).
    std::string uri = path.rfind("/data/", 0) == 0 ? "/user" + path : path;
    meta.uri = uri.c_str();
    meta.ex_uri = meta.playgo_scenario_id = "";
    // The download item's picture: an http:// URL the installer fetches, as
    // ps5-web-file-manager's src/pkg_installer.c (GPL-3.0-or-later) passes
    // the package's icon from its own server; "" leaves it blank.
    meta.icon_url = icon_url.c_str();
    meta.content_id = content_id.c_str();
    meta.content_name = name.c_str();
    PkgInfo info{};
    static PlaygoInfo playgo; // ~10 KB; one install at a time (the queue runs jobs in order)
    playgo = PlaygoInfo{};
    int rc = appinst().install_by_package(&meta, &info, &playgo);
    if (rc) {
        char code[16];
        std::snprintf(code, sizeof code, "0x%08x", static_cast<unsigned>(rc));
        return make_error(Errc::io, std::string("the system installer refused the package: ") + code);
    }
    return {};
}

// SCE_SYSTEM_SERVICE_PARAM_ID_LANG (1), as in the public PS4 headers.
std::string system_language() {
    int value = -1;
    if (!sceSystemServiceParamGetInt || sceSystemServiceParamGetInt(1, &value) != 0) return "en";
    switch (value) {
    case 0: return "ja";
    case 2: return "fr";
    case 3: case 20: return "es"; // Spain, Latin America
    case 4: return "de";
    case 8: return "ru";
    case 10: case 11: return "zh"; // Traditional, Simplified: only Simplified is translated
    case 19: return "tr";
    case 24: return "hu";
    default: return "en";
    }
}

// SCE_SYSTEM_SERVICE_PARAM_ID_ENTER_BUTTON_ASSIGN: 0 is ○, 1 is ✕.
std::string enter_button() {
    int value = -1;
    if (!sceSystemServiceParamGetInt || sceSystemServiceParamGetInt(1000, &value) != 0) return "";
    return value == 0 ? "circle" : value == 1 ? "cross" : "";
}

std::string default_state_dir() { return "/data/alembic"; }

// The Media-tab shortcut, as ps5-payload-dev/websrv (src/ps5/sys.c) and
// ps5-web-file-manager (src/app_installer.c) install theirs (both
// GPL-3.0-or-later): a title folder in /user/app with only sce_sys/param.json
// and icon0.png, registered with sceAppInstUtilAppInstallTitleDir.
// applicationCategoryType 65536 ("native media app") puts it in Media instead
// of Games; deeplinkUri makes the console open that URL in its browser.
namespace {

const std::string kAppDir = std::string("/user/app/") + kLauncherTitleId;
const std::string kMetaParam = std::string("/user/appmeta/") + kLauncherTitleId + "/param.json";

std::string launcher_param(std::uint16_t port) {
    return std::string("{\n  \"applicationCategoryType\": 65536,\n  \"titleId\": \"") + kLauncherTitleId +
           "\",\n  \"deeplinkUri\": \"http://127.0.0.1:" + std::to_string(port) +
           "/\",\n  \"localizedParameters\": {\n    \"defaultLanguage\": \"en-US\",\n"
           "    \"en-US\": {\n      \"titleName\": \"Alembic\"\n    }\n  }\n}\n";
}

bool read_small_file(const std::string& path, std::string& out, std::size_t max = 1 << 20) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[4096];
    std::size_t n;
    out.clear();
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && out.size() <= max) out.append(buf, n);
    std::fclose(f);
    return true;
}

bool write_whole_file(const std::string& path, const void* data, std::size_t size) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(data, 1, size, f) == size;
    return std::fclose(f) == 0 && ok;
}


std::mutex g_launcher_mutex;

// websrv sets its auth ID to this one before registering its shortcut
// (src/ps5/sys.c). Here only for the call, then the old one is restored, as
// ShadowMountPlus's src/sm_shellcore_remote.c does around its own calls.
constexpr std::uint64_t kShellCoreAuthId = 0x4801000000000013ULL;
class AuthIdScope {
public:
    AuthIdScope() : saved_(kernel_get_ucred_authid(-1)) { changed_ = kernel_set_ucred_authid(-1, kShellCoreAuthId) == 0; }
    ~AuthIdScope() { if (changed_) kernel_set_ucred_authid(-1, saved_); }
    std::uint64_t saved() const { return saved_; }
    bool changed() const { return changed_; }

private:
    std::uint64_t saved_;
    bool changed_ = false;
};

std::string hex64(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%016llx", static_cast<unsigned long long>(v));
    return b;
}

} // namespace

// websrv, ps5-web-file-manager and Payload Manager register their shortcut
// with AppInstallTitleDir and, where a firmware lacks it, AppInstallAll (which
// registers every title folder in /user/app).
bool launcher_supported() { return appinst().initialize && (appinst().install_title_dir || appinst().install_all); }
std::string launcher_problem() { return appinst().note; }

bool launcher_installed() {
    struct stat st{};
    return ::stat((kAppDir + "/sce_sys/param.json").c_str(), &st) == 0;
}

bool launcher_recorded() {
    struct stat st{};
    return ::stat(kMetaParam.c_str(), &st) == 0;
}

bool launcher_current(std::uint16_t port, const std::uint8_t* icon_png, std::size_t icon_size) {
    std::string param, icon;
    return read_small_file(kAppDir + "/sce_sys/param.json", param) && param == launcher_param(port) &&
           read_small_file(kAppDir + "/sce_sys/icon0.png", icon) &&
           icon == std::string(reinterpret_cast<const char*>(icon_png), icon_size);
}

std::string launcher_record_note() {
    std::string dir = std::string("/user/appmeta/") + kLauncherTitleId;
    DIR* d = ::opendir(dir.c_str());
    if (!d) return "no " + dir + " (" + std::strerror(errno) + ")";
    std::string names;
    int n = 0;
    while (dirent* e = ::readdir(d)) {
        if (!std::strcmp(e->d_name, ".") || !std::strcmp(e->d_name, "..")) continue;
        if (n++ < 8) names += (names.empty() ? "" : ", ") + std::string(e->d_name);
    }
    ::closedir(d);
    return dir + " holds " + (n ? names + (n > 8 ? ", ..." : "") : std::string("nothing"));
}

Status install_launcher(std::uint16_t port, const std::uint8_t* icon_png, std::size_t icon_size, bool again) {
    std::lock_guard<std::mutex> lock(g_launcher_mutex);
    if (!launcher_supported()) return make_error(Errc::unsupported, "the system installer is not available");
    // /user/appmeta/<id> is no sign of success: some firmwares never write it.
    if (!again && launcher_current(port, icon_png, icon_size)) return {};
    std::string param = launcher_param(port);
    std::string param_path = kAppDir + "/sce_sys/param.json";
    if (int rc = appinst_init(); rc != 0) return make_error(Errc::io, "sceAppInstUtilInitialize failed: " + hex_code(rc));
    // Registering again: drop the old registration first, as
    // PS5-LZ4-Compression's src/lzc_app_installer.c does.
    if (again && (launcher_recorded() || launcher_installed()) && appinst().uninstall) {
        AuthIdScope auth;
        appinst().uninstall(kLauncherTitleId);
    }
    for (const std::string& d : {std::string("/user/app"), kAppDir, kAppDir + "/sce_sys"})
        if (::mkdir(d.c_str(), 0755) != 0 && errno != EEXIST) return make_error(Errc::io, "cannot create " + d);
    if (!write_whole_file(param_path, param.data(), param.size()) ||
        !write_whole_file(kAppDir + "/sce_sys/icon0.png", icon_png, icon_size))
        return make_error(Errc::io, "cannot write the shortcut's files in " + kAppDir);
    AuthIdScope auth;
    const char* call = appinst().install_title_dir ? "sceAppInstUtilAppInstallTitleDir" : "sceAppInstUtilAppInstallAll";
    int rc = appinst().install_title_dir ? appinst().install_title_dir(kLauncherTitleId, "/user/app/", nullptr)
                                         : appinst().install_all(nullptr);
    std::string how = " (auth ID " + hex64(auth.saved()) + (auth.changed() ? ", raised for the call)" : ", could not be raised)");
    if (rc != 0) {
        ::unlink(param_path.c_str()); // so the next start tries again
        return make_error(Errc::io, std::string(call) + " failed: " + hex_code(rc) + how);
    }
    // The system may write its copy a moment later, or (on some firmwares)
    // elsewhere: the shortcut can show in Media without it, so this is no error.
    for (int i = 0; i < 50 && !launcher_recorded(); ++i) ::usleep(100 * 1000);
    return {};
}

Status remove_launcher() {
    std::lock_guard<std::mutex> lock(g_launcher_mutex);
    if (!appinst().uninstall) return make_error(Errc::unsupported, "the system installer is not available");
    if (int rc = appinst_init(); rc != 0) return make_error(Errc::io, "sceAppInstUtilInitialize failed: " + hex_code(rc));
    AuthIdScope auth;
    int rc = launcher_recorded() || launcher_installed() ? appinst().uninstall(kLauncherTitleId) : 0;
    for (const char* f : {"/sce_sys/param.json", "/sce_sys/icon0.png"}) ::unlink((kAppDir + f).c_str());
    ::rmdir((kAppDir + "/sce_sys").c_str());
    ::rmdir(kAppDir.c_str());
    if (rc != 0) return make_error(Errc::io, "sceAppInstUtilAppUnInstall failed: " + hex_code(rc));
    return {};
}

#ifdef ALEMBIC_EXPERIMENTS
Result<int> experiment_install_all() {
    std::lock_guard<std::mutex> lock(g_launcher_mutex);
    if (!appinst().initialize || !appinst().install_all) return make_error(Errc::unsupported, "no sceAppInstUtilAppInstallAll");
    if (int rc = appinst_init(); rc != 0) return make_error(Errc::io, "sceAppInstUtilInitialize failed: " + hex_code(rc));
    AuthIdScope auth;
    return appinst().install_all(nullptr);
}

Result<ExperimentPkgResult> experiment_install_pkg(const std::string& path, bool shellcore_auth) {
    std::lock_guard<std::mutex> lock(g_launcher_mutex);
    std::uint32_t handle = 0;
    std::string note;
    if (!appinst().initialize || !module_handle("libSceAppInstUtil.sprx", "/system/common/lib/libSceAppInstUtil.sprx", handle, note))
        return make_error(Errc::unsupported, "no libSceAppInstUtil: " + note);
    using Fn = int (*)(const char*, PkgInfo*);
    auto fn = reinterpret_cast<Fn>(kernel_dynlib_dlsym(-1, handle, "sceAppInstUtilAppInstallPkg"));
    if (!fn) return make_error(Errc::unsupported, "no sceAppInstUtilAppInstallPkg");
    if (int rc = appinst_init(); rc != 0) return make_error(Errc::io, "sceAppInstUtilInitialize failed: " + hex_code(rc));
    PkgInfo info{};
    ExperimentPkgResult r;
    if (shellcore_auth) {
        AuthIdScope auth;
        r.rc = fn(path.c_str(), &info);
    } else {
        r.rc = fn(path.c_str(), &info);
    }
    r.content_id.assign(info.content_id, strnlen(info.content_id, sizeof info.content_id));
    r.type = info.type;
    r.platform = info.platform;
    return r;
}

Result<std::vector<bool>> experiment_symbols(const std::string& module, const std::string& path,
                                             const std::vector<std::string>& names) {
    std::uint32_t handle = 0;
    std::string note;
    if (!module_handle(module.c_str(), path.c_str(), handle, note)) return make_error(Errc::io, note);
    std::vector<bool> found;
    for (const std::string& n : names) found.push_back(kernel_dynlib_dlsym(-1, handle, n.c_str()) != 0);
    return found;
}
#endif

// The system's random generator (libSceRandom), found like the installer
// above: the weak import, else the module loaded now; failing both, libc's
// arc4random_buf (the kernel's generator).
// The kernel's own thread calls (libkernel), as drakmor/ampr_emu uses them
// for its workers: a 64-bit core mask and a priority per thread. The SDK
// has no stubs for them, so they are looked up in libkernel.
struct ThreadApi {
    void* (*self)(void) = nullptr;
    int (*get_affinity)(void*, std::uint64_t*) = nullptr;
    int (*set_affinity)(void*, std::uint64_t) = nullptr;
    int (*get_prio)(void*, int*) = nullptr;
    int (*set_prio)(void*, int) = nullptr;
    std::string note;
};

const ThreadApi& thread_api() {
    static ThreadApi api;
    static std::once_flag once;
    std::call_once(once, [] {
        std::uint32_t h = 0;
        bool have = module_handle("libkernel.sprx", "/system/common/lib/libkernel.sprx", h, api.note);
        if (!have) have = module_handle("libkernel_sys.sprx", "/system/common/lib/libkernel_sys.sprx", h, api.note);
        pick(api.self, decltype(api.self)(nullptr), h, have, "scePthreadSelf", nullptr);
        pick(api.get_affinity, decltype(api.get_affinity)(nullptr), h, have, "scePthreadGetaffinity", nullptr);
        pick(api.set_affinity, decltype(api.set_affinity)(nullptr), h, have, "scePthreadSetaffinity", nullptr);
        pick(api.get_prio, decltype(api.get_prio)(nullptr), h, have, "scePthreadGetprio", nullptr);
        pick(api.set_prio, decltype(api.set_prio)(nullptr), h, have, "scePthreadSetprio", nullptr);
    });
    return api;
}

std::string thread_cpu() {
    const ThreadApi& t = thread_api();
    if (!t.self) return "scePthreadSelf not found (" + t.note + ")";
    void* self = t.self();
    std::uint64_t mask = 0;
    int prio = -1;
    const int a = t.get_affinity ? t.get_affinity(self, &mask) : -1;
    const int p = t.get_prio ? t.get_prio(self, &prio) : -1;
    char text[96];
    std::snprintf(text, sizeof text, "mask 0x%llx (rc 0x%x), prio %d (rc 0x%x)", static_cast<unsigned long long>(mask),
                  static_cast<unsigned>(a), prio, static_cast<unsigned>(p));
    return std::string(text) + ", auth ID " + hex64(kernel_get_ucred_authid(-1));
}

std::string set_thread_cpu(std::uint64_t mask, int prio) {
    const ThreadApi& t = thread_api();
    if (!t.self) return "scePthreadSelf not found (" + t.note + ")";
    void* self = t.self();
    std::string out;
    char text[64];
    if (mask) {
        // Never with a raised auth ID: that goes through the payload's kernel
        // read/write helpers, and bench threads doing it at once hung the
        // engine on the console (2026-10-31).
        const int rc = t.set_affinity ? t.set_affinity(self, mask) : -1;
        std::snprintf(text, sizeof text, "setaffinity 0x%llx rc 0x%x", static_cast<unsigned long long>(mask), static_cast<unsigned>(rc));
        out += text;
    }
    if (prio >= 0) {
        const int rc = t.set_prio ? t.set_prio(self, prio) : -1;
        std::snprintf(text, sizeof text, "%ssetprio %d rc 0x%x", out.empty() ? "" : "; ", prio, static_cast<unsigned>(rc));
        out += text;
    }
    return out;
}

// pthread_getaffinity_np (FreeBSD's, in the payload SDK's libc): for /api/bench.
std::string cpu_affinity() {
    cpuset_t set;
    CPU_ZERO(&set);
    if (pthread_getaffinity_np(pthread_self(), sizeof set, &set) != 0) return "";
    std::string out;
    for (int c = 0; c < CPU_SETSIZE; ++c) {
        if (!CPU_ISSET(c, &set)) continue;
        int end = c;
        while (end + 1 < CPU_SETSIZE && CPU_ISSET(end + 1, &set)) ++end;
        out += (out.empty() ? "" : ",") + std::to_string(c) + (end > c ? "-" + std::to_string(end) : "");
        c = end;
    }
    return out;
}

extern "C" int sceRandomGetRandomNumber(void* buffer, std::size_t size) __attribute__((weak));
extern "C" void arc4random_buf(void* buffer, std::size_t size);

Status secure_random(std::uint8_t* out, std::size_t size) {
    using Fn = int (*)(void*, std::size_t);
    static Fn fn = [] {
        Fn f = sceRandomGetRandomNumber ? &sceRandomGetRandomNumber : nullptr;
        std::uint32_t handle = 0;
        std::string note;
        if (!f && module_handle("libSceRandom.sprx", "/system/common/lib/libSceRandom.sprx", handle, note))
            f = reinterpret_cast<Fn>(kernel_dynlib_dlsym(-1, handle, "sceRandomGetRandomNumber"));
        return f;
    }();
    if (!fn) {
        arc4random_buf(out, size);
        return {};
    }
    for (std::size_t done = 0; done < size;) {
        std::size_t n = std::min<std::size_t>(size - done, 64); // the most it gives per call
        if (fn(out + done, n) != 0) return make_error(Errc::io, "the system's random generator failed");
        done += n;
    }
    return {};
}

} // namespace alembic::engine::platform
