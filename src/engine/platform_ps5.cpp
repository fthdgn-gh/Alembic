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
#include <sys/un.h>
#include <sys/user.h>
#include <sys/ptrace.h>
#include <sys/thr.h>
#include <sys/wait.h>
#include <machine/reg.h>
#include <signal.h>
#include <array>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <memory>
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

// ---- process_report: kern.proc, read-only ----
namespace {

constexpr int kMaxRecordTries = 5;

// A kern.proc.* table into `out`: sized with room for what appears between
// the two calls, retried while it grows.
bool proc_table(int* mib, unsigned n, std::vector<std::uint8_t>& out, std::string* why) {
    for (int attempt = 0; attempt < kMaxRecordTries; ++attempt) {
        std::size_t size = 0;
        if (sysctl(mib, n, nullptr, &size, nullptr, 0) != 0) {
            *why = std::string("sysctl (size): ") + std::strerror(errno);
            return false;
        }
        size += size / 4 + 16 * 1024;
        out.assign(size, 0);
        if (sysctl(mib, n, out.data(), &size, nullptr, 0) == 0) {
            out.resize(size);
            return true;
        }
        if (errno != ENOMEM) {
            *why = std::string("sysctl: ") + std::strerror(errno);
            return false;
        }
    }
    *why = "sysctl: the table kept growing";
    return false;
}

std::string hex(std::uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string hex_bytes(const std::uint8_t* p, std::size_t n) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        s += digits[p[i] >> 4];
        s += digits[p[i] & 15];
    }
    return s;
}

// A fixed char array that may lack its terminator.
std::string cstr(const char* p, std::size_t max) { return std::string(p, strnlen(p, max)); }

// Records that carry their size in their first int (kinfo_proc, kinfo_file,
// kinfo_vmentry): each copied into a zeroed T, so a shorter record than the
// SDK's struct reads as zeros past its end. Stops at a size that makes no sense.
template <typename T, typename F>
std::size_t each_record(const std::vector<std::uint8_t>& table, F&& f, std::string* why) {
    std::size_t count = 0;
    for (std::size_t at = 0; at + sizeof(int) <= table.size();) {
        int record = 0;
        std::memcpy(&record, table.data() + at, sizeof record);
        if (record < static_cast<int>(2 * sizeof(int)) || at + static_cast<std::size_t>(record) > table.size()) {
            *why = "record of " + std::to_string(record) + " bytes at " + std::to_string(at) + " of " +
                   std::to_string(table.size());
            break;
        }
        auto item = std::make_unique<T>();
        std::memset(item.get(), 0, sizeof(T));
        std::memcpy(item.get(), table.data() + at, std::min<std::size_t>(record, sizeof(T)));
        f(*item, table.data() + at, static_cast<std::size_t>(record));
        at += static_cast<std::size_t>(record);
        ++count;
    }
    return count;
}

// ki_stat: sys/proc.h's SIDL..SLOCK (that header is the kernel's).
const char* proc_state(char stat) {
    switch (stat) {
    case 1: return "idle";
    case 2: return "run";
    case 3: return "sleep";
    case 4: return "stop";
    case 5: return "zombie";
    case 6: return "wait";
    case 7: return "lock";
    default: return "?";
    }
}

std::string title_of(pid_t pid) {
    if (!sceKernelGetAppInfo) return {};
    AppInfo info{};
    if (sceKernelGetAppInfo(pid, &info) != 0) return {};
    return cstr(info.title_id, sizeof info.title_id);
}

std::int64_t usec(const struct timeval& tv) {
    return static_cast<std::int64_t>(tv.tv_sec) * 1000000 + static_cast<std::int64_t>(tv.tv_usec);
}

JsonValue process_fields(const kinfo_proc& k) {
    JsonValue v = JsonValue::object();
    v.set("pid", static_cast<std::int64_t>(k.ki_pid));
    v.set("ppid", static_cast<std::int64_t>(k.ki_ppid));
    v.set("name", cstr(k.ki_comm, sizeof k.ki_comm));
    v.set("title_id", title_of(k.ki_pid));
    v.set("state", proc_state(k.ki_stat));
    v.set("wmesg", cstr(k.ki_wmesg, sizeof k.ki_wmesg));
    v.set("flags", hex(static_cast<std::uint32_t>(k.ki_flag)));
    v.set("threads", static_cast<std::int64_t>(k.ki_numthreads));
    v.set("jid", static_cast<std::int64_t>(k.ki_jid));
    v.set("uid", static_cast<std::int64_t>(k.ki_uid));
    v.set("vsize_mb", static_cast<std::int64_t>(k.ki_size >> 20));
    v.set("rss_pages", static_cast<std::int64_t>(k.ki_rssize));
    v.set("started", static_cast<std::int64_t>(k.ki_start.tv_sec));
    v.set("runtime_us", static_cast<std::int64_t>(k.ki_runtime));
    return v;
}

struct ThreadSample {
    std::int64_t runtime = 0, nvcsw = 0, nivcsw = 0, utime = 0, stime = 0;
};

JsonValue thread_fields(const kinfo_proc& k) {
    JsonValue t = JsonValue::object();
    t.set("tid", static_cast<std::int64_t>(k.ki_tid));
    t.set("name", cstr(k.ki_tdname, sizeof k.ki_tdname) + cstr(k.ki_moretdname, sizeof k.ki_moretdname));
    t.set("state", proc_state(k.ki_stat));
    t.set("wmesg", cstr(k.ki_wmesg, sizeof k.ki_wmesg));
    if (k.ki_kiflag & KI_LOCKBLOCK) t.set("lock", cstr(k.ki_lockname, sizeof k.ki_lockname));
    t.set("wchan", hex(reinterpret_cast<std::uintptr_t>(k.ki_wchan)));
    t.set("tdflags", hex(static_cast<std::uint64_t>(k.ki_tdflags)));
    t.set("kiflag", hex(static_cast<std::uint32_t>(k.ki_kiflag)));
    t.set("pri", static_cast<std::int64_t>(k.ki_pri.pri_level));
    t.set("pri_class", static_cast<std::int64_t>(k.ki_pri.pri_class));
    t.set("oncpu", static_cast<std::int64_t>(k.ki_oncpu));
    t.set("lastcpu", static_cast<std::int64_t>(k.ki_lastcpu));
    t.set("runtime_us", static_cast<std::int64_t>(k.ki_runtime));
    t.set("utime_us", usec(k.ki_rusage.ru_utime));
    t.set("stime_us", usec(k.ki_rusage.ru_stime));
    t.set("nvcsw", static_cast<std::int64_t>(k.ki_rusage.ru_nvcsw));
    t.set("nivcsw", static_cast<std::int64_t>(k.ki_rusage.ru_nivcsw));
    return t;
}

ThreadSample sample_of(const kinfo_proc& k) {
    return {static_cast<std::int64_t>(k.ki_runtime), static_cast<std::int64_t>(k.ki_rusage.ru_nvcsw),
            static_cast<std::int64_t>(k.ki_rusage.ru_nivcsw), usec(k.ki_rusage.ru_utime), usec(k.ki_rusage.ru_stime)};
}

std::string sockaddr_text(const sockaddr_storage& ss) {
    char buf[INET6_ADDRSTRLEN + 16] = {};
    if (ss.ss_family == AF_INET) {
        const auto* a = reinterpret_cast<const sockaddr_in*>(&ss);
        inet_ntop(AF_INET, &a->sin_addr, buf, sizeof buf);
        return std::string(buf) + ":" + std::to_string(ntohs(a->sin_port));
    }
    if (ss.ss_family == AF_INET6) {
        const auto* a = reinterpret_cast<const sockaddr_in6*>(&ss);
        inet_ntop(AF_INET6, &a->sin6_addr, buf, sizeof buf);
        return "[" + std::string(buf) + "]:" + std::to_string(ntohs(a->sin6_port));
    }
    if (ss.ss_family == AF_UNIX) {
        const auto* a = reinterpret_cast<const sockaddr_un*>(&ss);
        return "unix:" + cstr(a->sun_path, sizeof a->sun_path);
    }
    if (ss.ss_family == 0) return {};
    return "family " + std::to_string(ss.ss_family);
}

const char* file_type(int t) {
    switch (t) {
    case KF_TYPE_VNODE: return "vnode";
    case KF_TYPE_SOCKET: return "socket";
    case KF_TYPE_PIPE: return "pipe";
    case KF_TYPE_FIFO: return "fifo";
    case KF_TYPE_KQUEUE: return "kqueue";
    case KF_TYPE_CRYPTO: return "crypto";
    case KF_TYPE_MQUEUE: return "mqueue";
    case KF_TYPE_SHM: return "shm";
    case KF_TYPE_SEM: return "sem";
    case KF_TYPE_PTS: return "pts";
    case KF_TYPE_PROCDESC: return "procdesc";
    case KF_TYPE_DEV: return "dev";
    default: return "other";
    }
}

JsonValue files_part(int pid) {
    JsonValue v = JsonValue::object();
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_FILEDESC, pid};
    std::vector<std::uint8_t> table;
    std::string why;
    if (!proc_table(mib, 4, table, &why)) {
        v.set("error", why);
        return v;
    }
    JsonValue list = JsonValue::array();
    each_record<kinfo_file>(table, [&](const kinfo_file& f, const std::uint8_t*, std::size_t) {
        JsonValue e = JsonValue::object();
        e.set("fd", static_cast<std::int64_t>(f.kf_fd));
        e.set("type", file_type(f.kf_type));
        if (f.kf_path[0]) e.set("path", cstr(f.kf_path, sizeof f.kf_path));
        e.set("flags", hex(static_cast<std::uint32_t>(f.kf_flags)));
        if (f.kf_type == KF_TYPE_VNODE) e.set("offset", static_cast<std::int64_t>(f.kf_offset));
        if (f.kf_type == KF_TYPE_SOCKET) {
            e.set("domain", static_cast<std::int64_t>(f.kf_sock_domain));
            e.set("sock_type", static_cast<std::int64_t>(f.kf_sock_type));
            e.set("local", sockaddr_text(f.kf_sa_local));
            e.set("peer", sockaddr_text(f.kf_sa_peer));
        }
        list.push(std::move(e));
    }, &why);
    v.set("files", std::move(list));
    if (!why.empty()) v.set("error", why);
    return v;
}

// Mapped objects: neighbouring entries of one path merged, anonymous ones
// only counted.
JsonValue vmmap_part(int pid) {
    JsonValue v = JsonValue::object();
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    std::vector<std::uint8_t> table;
    std::string why;
    if (!proc_table(mib, 4, table, &why)) {
        v.set("error", why);
        return v;
    }
    JsonValue list = JsonValue::array();
    std::string last_path;
    std::uint64_t start = 0, end = 0;
    std::string prot;
    std::int64_t anonymous = 0, entries = 0, resident = 0;
    auto flush = [&] {
        if (last_path.empty()) return;
        JsonValue e = JsonValue::object();
        e.set("path", last_path);
        e.set("start", hex(start));
        e.set("end", hex(end));
        e.set("prot", prot);
        list.push(std::move(e));
        last_path.clear();
    };
    entries = static_cast<std::int64_t>(each_record<kinfo_vmentry>(table, [&](const kinfo_vmentry& e, const std::uint8_t*, std::size_t) {
        resident += e.kve_resident;
        std::string path = cstr(e.kve_path, sizeof e.kve_path);
        if (path.empty()) {
            ++anonymous;
            return;
        }
        std::string p;
        p += (e.kve_protection & KVME_PROT_READ) ? 'r' : '-';
        p += (e.kve_protection & KVME_PROT_WRITE) ? 'w' : '-';
        p += (e.kve_protection & KVME_PROT_EXEC) ? 'x' : '-';
        if (path == last_path && e.kve_start == end) {
            end = e.kve_end;
            if (prot.find(p) == std::string::npos) prot += "," + p;
            return;
        }
        flush();
        last_path = path;
        start = e.kve_start;
        end = e.kve_end;
        prot = p;
    }, &why));
    flush();
    v.set("entries", entries);
    v.set("anonymous", anonymous);
    v.set("resident_pages", resident);
    v.set("objects", std::move(list));
    if (!why.empty()) v.set("error", why);
    return v;
}

// Kernel stacks need the kernel's stack(9) support; most likely refused.
JsonValue kstack_part(int pid) {
    JsonValue v = JsonValue::object();
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_KSTACK, pid};
    std::vector<std::uint8_t> table;
    std::string why;
    if (!proc_table(mib, 4, table, &why)) {
        v.set("error", why);
        return v;
    }
    JsonValue list = JsonValue::array();
    for (std::size_t at = 0; at + sizeof(kinfo_kstack) <= table.size(); at += sizeof(kinfo_kstack)) {
        kinfo_kstack k;
        std::memcpy(&k, table.data() + at, sizeof k);
        JsonValue e = JsonValue::object();
        e.set("tid", static_cast<std::int64_t>(k.kkst_tid));
        e.set("state", static_cast<std::int64_t>(k.kkst_state));
        e.set("trace", cstr(k.kkst_trace, sizeof k.kkst_trace));
        list.push(std::move(e));
    }
    v.set("bytes", static_cast<std::int64_t>(table.size()));
    v.set("stacks", std::move(list));
    return v;
}

bool thread_table(int pid, std::vector<std::uint8_t>& table, std::string* why) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID | KERN_PROC_INC_THREAD, pid};
    return proc_table(mib, 4, table, why);
}

JsonValue list_processes() {
    JsonValue v = JsonValue::object();
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    std::vector<std::uint8_t> table;
    std::string why;
    if (!proc_table(mib, 4, table, &why)) {
        v.set("error", why);
        return v;
    }
    JsonValue list = JsonValue::array();
    each_record<kinfo_proc>(table, [&](const kinfo_proc& k, const std::uint8_t*, std::size_t) {
        JsonValue p = JsonValue::object();
        p.set("pid", static_cast<std::int64_t>(k.ki_pid));
        p.set("name", cstr(k.ki_comm, sizeof k.ki_comm));
        p.set("title_id", title_of(k.ki_pid));
        p.set("state", proc_state(k.ki_stat));
        p.set("wmesg", cstr(k.ki_wmesg, sizeof k.ki_wmesg));
        p.set("threads", static_cast<std::int64_t>(k.ki_numthreads));
        list.push(std::move(p));
    }, &why);
    v.set("processes", std::move(list));
    if (!why.empty()) v.set("error", why);
    return v;
}

// Which kern.proc nodes this kernel has (size queries only), and whether
// KERN_PROC_ALL lists threads: Sony left several of FreeBSD's out.
JsonValue sweep_part(int pid) {
    JsonValue v = JsonValue::object();
    v.set("fw_version", hex(kernel_get_fw_version()));
    JsonValue nodes = JsonValue::array();
    for (int n = 0; n < 64; ++n) {
        for (int with_arg = 0; with_arg < 2; ++with_arg) {
            int mib[4] = {CTL_KERN, KERN_PROC, n, pid};
            std::size_t size = 0;
            const int rc = sysctl(mib, with_arg ? 4 : 3, nullptr, &size, nullptr, 0);
            const int e = rc == 0 ? 0 : errno;
            if (e == ENOENT) continue;
            JsonValue x = JsonValue::object();
            x.set("node", static_cast<std::int64_t>(n));
            x.set("arg", with_arg != 0);
            if (rc == 0) x.set("size", static_cast<std::int64_t>(size));
            else x.set("error", std::strerror(e));
            nodes.push(std::move(x));
        }
    }
    v.set("nodes", std::move(nodes));
    // KERN_PROC_ALL: records against processes (more records: threads too).
    int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL};
    std::vector<std::uint8_t> table;
    std::string why;
    if (!proc_table(mib, 3, table, &why)) {
        v.set("all_error", why);
    } else {
        std::int64_t records = 0, of_pid = 0;
        JsonValue names = JsonValue::array();
        each_record<kinfo_proc>(table, [&](const kinfo_proc& k, const std::uint8_t*, std::size_t) {
            ++records;
            if (k.ki_pid == pid) {
                ++of_pid;
                names.push(cstr(k.ki_tdname, sizeof k.ki_tdname) + " " + std::to_string(k.ki_tid));
            }
        }, &why);
        v.set("all_records", records);
        v.set("all_records_of_pid", of_pid);
        v.set("all_tdnames_of_pid", std::move(names));
    }
    // The first VMMAP records as they come (paths missing: layout?).
    int vm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    if (proc_table(vm, 4, table, &why)) {
        JsonValue raw = JsonValue::array();
        std::size_t at = 0;
        for (int i = 0; i < 4 && at + sizeof(int) <= table.size(); ++i) {
            int record = 0;
            std::memcpy(&record, table.data() + at, sizeof record);
            if (record <= 0 || at + static_cast<std::size_t>(record) > table.size()) break;
            raw.push(hex_bytes(table.data() + at, static_cast<std::size_t>(record)));
            at += static_cast<std::size_t>(record);
        }
        v.set("vmmap_raw", std::move(raw));
    }
    return v;
}

} // namespace

JsonValue process_report(const ProcessQuery& q) {
    if (q.list) return list_processes();
    if (q.sweep) return sweep_part(q.pid > 0 ? q.pid : static_cast<int>(getpid()));
    const int pid = q.pid > 0 ? q.pid : static_cast<int>(getpid());
    JsonValue v = JsonValue::object();
    v.set("pid", static_cast<std::int64_t>(pid));
    v.set("self", pid == static_cast<int>(getpid()));
    v.set("sdk_kinfo_proc_size", static_cast<std::int64_t>(sizeof(kinfo_proc)));

    // The process record.
    {
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
        std::vector<std::uint8_t> table;
        std::string why;
        if (!proc_table(mib, 4, table, &why)) {
            v.set("process_error", why);
        } else if (table.empty()) {
            v.set("process_error", "no such process");
        } else {
            each_record<kinfo_proc>(table, [&](const kinfo_proc& k, const std::uint8_t* raw, std::size_t size) {
                v.set("kinfo_proc_size", static_cast<std::int64_t>(size));
                v.set("process", process_fields(k));
                if (q.raw) v.set("process_raw", hex_bytes(raw, size));
            }, &why);
            if (!why.empty()) v.set("process_error", why);
        }
    }

    // Threads, twice `sample_ms` apart: what grew in between ran.
    {
        std::vector<std::uint8_t> before, after;
        std::string why;
        if (!thread_table(pid, before, &why)) {
            v.set("threads_error", why);
        } else {
            std::vector<std::pair<lwpid_t, ThreadSample>> first;
            each_record<kinfo_proc>(before, [&](const kinfo_proc& k, const std::uint8_t*, std::size_t) {
                first.emplace_back(k.ki_tid, sample_of(k));
            }, &why);
            const int ms = std::clamp(q.sample_ms, 0, 30000);
            if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            if (!thread_table(pid, after, &why)) {
                v.set("threads_error", why);
                after = before;
            }
            JsonValue list = JsonValue::array();
            bool raw_done = false;
            each_record<kinfo_proc>(after, [&](const kinfo_proc& k, const std::uint8_t* raw, std::size_t size) {
                JsonValue t = thread_fields(k);
                const ThreadSample now = sample_of(k);
                auto it = std::find_if(first.begin(), first.end(), [&](const auto& p) { return p.first == k.ki_tid; });
                if (it == first.end()) {
                    t.set("new", true);
                } else {
                    JsonValue d = JsonValue::object();
                    d.set("runtime_us", now.runtime - it->second.runtime);
                    d.set("utime_us", now.utime - it->second.utime);
                    d.set("stime_us", now.stime - it->second.stime);
                    d.set("nvcsw", now.nvcsw - it->second.nvcsw);
                    d.set("nivcsw", now.nivcsw - it->second.nivcsw);
                    t.set("during_sample", std::move(d));
                    first.erase(it);
                }
                if (q.raw && !raw_done) {
                    t.set("raw", hex_bytes(raw, size));
                    raw_done = true;
                }
                list.push(std::move(t));
            }, &why);
            JsonValue gone = JsonValue::array();
            for (const auto& p : first) gone.push(static_cast<std::int64_t>(p.first));
            v.set("sample_ms", static_cast<std::int64_t>(ms));
            v.set("threads", std::move(list));
            v.set("threads_gone", std::move(gone));
            if (!why.empty()) v.set("threads_error", why);
        }
    }

    v.set("files", files_part(pid));
    v.set("vmmap", vmmap_part(pid));
    v.set("kstack", kstack_part(pid));
    return v;
}

// ---- process_stacks: a ptrace snapshot of every thread ----
// privileged_ptrace follows drakmor/ShadowMountPlus's src/sm_shellcore_remote.c
// (GPL-3.0-or-later): the console allows ptrace with the debugger's auth ID
// and every capability, which this process takes only around each call.
namespace {

constexpr std::uint64_t kAuthIdDebugger = 0x4800000000010003ull;

int privileged_ptrace(int request, pid_t pid, caddr_t address, int data) {
    static const std::uint8_t all_caps[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                              0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const pid_t self = getpid();
    std::uint8_t saved_caps[16];
    const std::uint64_t saved_authid = kernel_get_ucred_authid(self);
    if (!saved_authid || kernel_get_ucred_caps(self, saved_caps) != 0) return -1;
    const bool change_authid = saved_authid != kAuthIdDebugger;
    const bool change_caps = std::memcmp(saved_caps, all_caps, sizeof saved_caps) != 0;
    if ((change_authid && kernel_set_ucred_authid(self, kAuthIdDebugger) != 0) ||
        (change_caps && kernel_set_ucred_caps(self, all_caps) != 0)) {
        const int e = errno;
        if (change_authid) (void)kernel_set_ucred_authid(self, saved_authid);
        if (change_caps) (void)kernel_set_ucred_caps(self, saved_caps);
        errno = e;
        return -1;
    }
    const int result = ptrace(request, pid, address, data);
    const int e = errno;
    if (change_authid) (void)kernel_set_ucred_authid(self, saved_authid);
    if (change_caps) (void)kernel_set_ucred_caps(self, saved_caps);
    errno = e;
    return result;
}

struct Module {
    std::string name;
    std::uint64_t base = 0, text_end = 0;
};

// Mapped ranges (start, end, prot) from kern.proc.vmmap; paths are not given.
std::vector<std::array<std::uint64_t, 3>> vm_ranges(int pid) {
    std::vector<std::array<std::uint64_t, 3>> out;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    std::vector<std::uint8_t> table;
    std::string why;
    if (!proc_table(mib, 4, table, &why)) return out;
    each_record<kinfo_vmentry>(table, [&](const kinfo_vmentry& e, const std::uint8_t*, std::size_t) {
        out.push_back({e.kve_start, e.kve_end, static_cast<std::uint64_t>(e.kve_protection)});
    }, &why);
    return out;
}

void add_names(const std::string& dir, std::vector<std::string>& names) {
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        const auto dot = n.rfind('.');
        if (dot == std::string::npos) continue;
        const std::string ext = n.substr(dot);
        if (ext == ".sprx" || ext == ".prx" || ext == ".elf" || ext == ".self") names.push_back(n);
    }
    closedir(d);
}

// The process's modules: by name (its own sce_module, the system's
// libraries), then any handle 0-255 not found by name.
std::vector<Module> modules_of(int pid, const std::string& title_id,
                               const std::vector<std::array<std::uint64_t, 3>>& ranges) {
    std::vector<std::string> names = {"eboot.bin"};
    if (!title_id.empty()) add_names("/mnt/sandbox/pfsmnt/" + title_id + "-app0/sce_module", names);
    for (const char* d : {"/system/common/lib", "/system/priv/lib", "/system_ex/common_ex/lib", "/system_ex/priv_ex/lib"})
        add_names(d, names);
    std::vector<std::pair<std::uint32_t, std::string>> handles;
    for (const std::string& n : names) {
        std::uint32_t h = 0;
        if (kernel_dynlib_handle(pid, n.c_str(), &h) != 0) continue;
        if (std::none_of(handles.begin(), handles.end(), [&](const auto& p) { return p.first == h; }))
            handles.emplace_back(h, n);
    }
    for (std::uint32_t h = 0; h < 256; ++h) {
        if (std::any_of(handles.begin(), handles.end(), [&](const auto& p) { return p.first == h; })) continue;
        const intptr_t base = kernel_dynlib_mapbase_addr(pid, h);
        if (base > 0 && base != -1) handles.emplace_back(h, "handle " + std::to_string(h));
    }
    std::vector<Module> out;
    for (const auto& [h, n] : handles) {
        const intptr_t base = kernel_dynlib_mapbase_addr(pid, h);
        if (base <= 0 || base == -1) continue;
        Module m{n, static_cast<std::uint64_t>(base), 0};
        // The executable ranges that run on from the base.
        std::uint64_t end = m.base;
        for (const auto& r : ranges) {
            if (r[0] <= end && end < r[1] && (r[2] & KVME_PROT_EXEC)) end = r[1];
        }
        m.text_end = end > m.base ? end : m.base;
        out.push_back(std::move(m));
    }
    std::sort(out.begin(), out.end(), [](const Module& a, const Module& b) { return a.base < b.base; });
    return out;
}

const Module* module_at(const std::vector<Module>& mods, std::uint64_t addr) {
    for (const Module& m : mods)
        if (addr >= m.base && addr < m.text_end) return &m;
    return nullptr;
}

std::string where(const std::vector<Module>& mods, std::uint64_t addr) {
    if (const Module* m = module_at(mods, addr)) return m->name + "+" + hex(addr - m->base);
    return hex(addr);
}

// Reads of another process's memory: through ptrace while attached, else
// through the kernel (process_kthreads, which never attaches).
thread_local bool t_read_via_kernel = false;

bool read_mem(pid_t pid, std::uint64_t addr, void* buf, std::size_t len, std::size_t* got) {
    if (t_read_via_kernel) {
        if (kernel_proc_copyout(pid, static_cast<intptr_t>(addr), buf, len) != 0) return false;
        if (got) *got = len;
        return true;
    }
    struct ptrace_io_desc io{};
    io.piod_op = PIOD_READ_D;
    io.piod_offs = reinterpret_cast<void*>(addr);
    io.piod_addr = buf;
    io.piod_len = len;
    if (privileged_ptrace(PT_IO, pid, reinterpret_cast<caddr_t>(&io), 0) != 0) return false;
    if (got) *got = io.piod_len;
    return true;
}

// Code bytes of the process. System libraries can be execute-only there;
// then the same library's bytes at the same offset in this process (loaded
// from the same file), read through the kernel so a refusal is an error,
// not a fault.
bool read_code(pid_t pid, const std::vector<Module>& mods, std::uint64_t addr, void* buf, std::size_t len) {
    std::size_t got = 0;
    if (read_mem(pid, addr, buf, len, &got) && got == len) return true;
    const Module* m = module_at(mods, addr);
    if (!m || m->name.rfind("handle ", 0) == 0 || m->name == "eboot.bin") return false;
    static std::mutex mutex;
    static std::vector<std::pair<std::string, std::uint64_t>> own; // name -> base here (0: not loaded)
    std::uint64_t base = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = std::find_if(own.begin(), own.end(), [&](const auto& p) { return p.first == m->name; });
        if (it == own.end()) {
            std::uint32_t h = 0;
            intptr_t b = 0;
            if (kernel_dynlib_handle(-1, m->name.c_str(), &h) == 0) b = kernel_dynlib_mapbase_addr(-1, h);
            own.emplace_back(m->name, b > 0 && b != -1 ? static_cast<std::uint64_t>(b) : 0);
            it = own.end() - 1;
        }
        base = it->second;
    }
    if (!base) return false;
    return kernel_proc_copyout(getpid(), static_cast<intptr_t>(base + (addr - m->base)), buf, len) == 0;
}

// A return address: the bytes before it are a call (e8 rel32, or ff /2).
bool after_call(pid_t pid, const std::vector<Module>& mods, std::uint64_t addr) {
    std::uint8_t b[8] = {};
    if (!read_code(pid, mods, addr - 8, b, 8)) return false;
    if (b[3] == 0xe8) return true;                                       // call rel32
    if (b[6] == 0xff && (b[7] & 0x38) == 0x10) return true;              // call *reg
    if (b[5] == 0xff && (b[6] & 0x38) == 0x10) return true;              // call *[reg+d8] / *[reg]
    if (b[2] == 0xff && (b[3] & 0x38) == 0x10) return true;              // call *[rip+d32] / *[reg+d32]
    if (b[1] == 0xff && (b[2] & 0x38) == 0x10) return true;              // with a SIB byte
    return false;
}

bool wait_stopped(pid_t pid, int ms) {
    for (int waited = 0; waited <= ms; waited += 10) {
        int status = 0;
        const pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) return WIFSTOPPED(status);
        if (r < 0 && errno != EINTR) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

} // namespace

JsonValue process_stacks(int pid, int scan_bytes, int stop_ms) {
    JsonValue v = JsonValue::object();
    if (pid <= 0 || pid == static_cast<int>(getpid())) {
        v.set("error", "not this process");
        return v;
    }
    const std::string title = title_of(pid);
    const auto ranges = vm_ranges(pid);
    const std::vector<Module> mods = modules_of(pid, title, ranges);
    JsonValue ml = JsonValue::array();
    for (const Module& m : mods) {
        JsonValue x = JsonValue::object();
        x.set("name", m.name);
        x.set("base", hex(m.base));
        x.set("text_end", hex(m.text_end));
        ml.push(std::move(x));
    }
    v.set("modules", std::move(ml));

    // A process attached earlier that had not stopped yet: this engine is
    // still its tracer (ptrace detaches only a stopped process whose stop was
    // collected), so collect the stop now and go on.
    static std::mutex pending_mutex;
    static std::vector<int> pending;
    bool resumed = false;
    {
        std::lock_guard<std::mutex> lock(pending_mutex);
        auto it = std::find(pending.begin(), pending.end(), pid);
        if (it != pending.end()) {
            pending.erase(it);
            resumed = true;
        }
    }
    const auto t0 = std::chrono::steady_clock::now();
    if (!resumed && privileged_ptrace(PT_ATTACH, pid, nullptr, 0) != 0) {
        v.set("error", std::string("PT_ATTACH: ") + std::strerror(errno));
        return v;
    }
    v.set("attached_earlier", resumed);
    if (!wait_stopped(pid, std::clamp(stop_ms, 100, 120000))) {
        std::lock_guard<std::mutex> lock(pending_mutex);
        pending.push_back(pid);
        v.set("error", "the process has not stopped yet (a thread in a sleep a signal does not end); "
                       "still attached: ask again to take the snapshot once it has");
        v.set("waited_ms", static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - t0).count()));
        return v;
    }
    v.set("stop_took_ms", static_cast<std::int64_t>(
                              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()));
    JsonValue threads = JsonValue::array();
    const int n = privileged_ptrace(PT_GETNUMLWPS, pid, nullptr, 0);
    std::vector<lwpid_t> lwps(n > 0 ? static_cast<std::size_t>(n) : 0);
    int listed = n > 0 ? privileged_ptrace(PT_GETLWPLIST, pid, reinterpret_cast<caddr_t>(lwps.data()), n) : 0;
    if (listed < 0) {
        v.set("lwp_error", std::string("PT_GETLWPLIST: ") + std::strerror(errno));
        listed = 0;
    }
    lwps.resize(static_cast<std::size_t>(listed));
    const std::size_t scan = static_cast<std::size_t>(std::clamp(scan_bytes, 0, 256 * 1024)) & ~std::size_t(7);
    std::vector<std::uint64_t> stack(scan / 8);
    for (lwpid_t lwp : lwps) {
        JsonValue t = JsonValue::object();
        t.set("tid", static_cast<std::int64_t>(lwp));
        struct ptrace_lwpinfo info{};
        if (privileged_ptrace(PT_LWPINFO, lwp, reinterpret_cast<caddr_t>(&info), sizeof info) == 0) {
            t.set("name", cstr(info.pl_tdname, sizeof info.pl_tdname));
            t.set("pl_flags", hex(static_cast<std::uint32_t>(info.pl_flags)));
        }
        struct reg r{};
        if (privileged_ptrace(PT_GETREGS, lwp, reinterpret_cast<caddr_t>(&r), 0) != 0) {
            t.set("error", std::string("PT_GETREGS: ") + std::strerror(errno));
            threads.push(std::move(t));
            continue;
        }
        const auto rip = static_cast<std::uint64_t>(r.r_rip), rsp = static_cast<std::uint64_t>(r.r_rsp);
        t.set("rip", where(mods, rip));
        t.set("rsp", hex(rsp));
        t.set("rbp", hex(static_cast<std::uint64_t>(r.r_rbp)));
        // A system call: stopped right after its `syscall` (it returned,
        // usually EINTR: rax is then the result, carry set on an error) or
        // rewound onto it to restart (rax still its number). Sony's stubs
        // load the number just before (mov eax/rax, imm32): read it there.
        std::uint8_t code[24] = {};
        std::uint64_t sc_at = 0;
        if (read_code(pid, mods, rip - 18, code, sizeof code)) {
            if (code[16] == 0x0f && code[17] == 0x05) sc_at = rip - 2;      // just after it
            else if (code[18] == 0x0f && code[19] == 0x05) sc_at = rip;     // on it (restart)
        }
        if (sc_at) {
            const std::size_t end = static_cast<std::size_t>(sc_at - (rip - 18)); // index of 0f 05 in code
            std::int64_t number = -1;
            for (std::size_t i = end; i-- > 0;) { // the nearest load before the syscall
                std::uint32_t imm = 0;
                if (code[i] == 0xb8 && i + 5 <= end) {
                    std::memcpy(&imm, code + i + 1, 4);
                } else if (i + 7 <= end && code[i] == 0x48 && code[i + 1] == 0xc7 && code[i + 2] == 0xc0) {
                    std::memcpy(&imm, code + i + 3, 4);
                } else {
                    continue;
                }
                number = imm;
                break;
            }
            JsonValue sc = JsonValue::object();
            sc.set("number", number); // -1: not found in the code before it
            sc.set("rewound", sc_at == rip);
            sc.set("rax", hex(static_cast<std::uint64_t>(r.r_rax)));
            sc.set("carry", (r.r_rflags & 1) != 0);
            sc.set("code", hex_bytes(code, end + 2));
            JsonValue args = JsonValue::array();
            for (auto a : {r.r_rdi, r.r_rsi, r.r_rdx, r.r_r10, r.r_r8, r.r_r9}) args.push(hex(static_cast<std::uint64_t>(a)));
            sc.set("args", std::move(args));
            t.set("syscall", std::move(sc));
        } else {
            JsonValue regs = JsonValue::object();
            regs.set("rax", hex(static_cast<std::uint64_t>(r.r_rax)));
            regs.set("rdi", hex(static_cast<std::uint64_t>(r.r_rdi)));
            regs.set("rsi", hex(static_cast<std::uint64_t>(r.r_rsi)));
            regs.set("rflags", hex(static_cast<std::uint64_t>(r.r_rflags)));
            t.set("regs", std::move(regs));
        }
        // Return addresses on the stack: words pointing into a module's code
        // right after a call. A scan, not an unwind: some are stale.
        JsonValue frames = JsonValue::array();
        std::size_t have = 0;
        // Page by page up to the scan's length: a read past the stack's top fails whole.
        for (std::uint64_t at = rsp; have < scan;) {
            const std::size_t chunk = std::min<std::size_t>(scan - have, 4096 - (at & 4095));
            std::size_t n = 0;
            if (!read_mem(pid, at, reinterpret_cast<std::uint8_t*>(stack.data()) + have, chunk, &n) || n == 0) break;
            have += n;
            at += n;
            if (n < chunk) break;
        }
        if (have) {
            int kept = 0;
            for (std::size_t i = 0; i < have / 8 && kept < 32; ++i) {
                const std::uint64_t a = stack[i];
                if (!module_at(mods, a) || !after_call(pid, mods, a)) continue;
                frames.push(where(mods, a));
                ++kept;
            }
        }
        t.set("stack_read", static_cast<std::int64_t>(have));
        t.set("frames", std::move(frames));
        threads.push(std::move(t));
    }
    const int detached = privileged_ptrace(PT_DETACH, pid, reinterpret_cast<caddr_t>(1), 0);
    const auto stopped_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    v.set("detached", detached == 0);
    if (detached != 0) v.set("detach_error", std::strerror(errno));
    v.set("stopped_ms", static_cast<std::int64_t>(stopped_ms));
    v.set("threads", std::move(threads));
    return v;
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

// ---- process_kthreads: every thread's saved registers, from kernel memory ----
// Nothing attaches: the thread structures are read through the SDK's kernel
// copyout (a bad address is an error there, not a fault). The few offsets in
// struct thread and struct proc this needs are found on this engine's own
// calling thread first (known tid, a marker name, its own stack and
// libkernel); when any is not found, it stops before reading the target.
namespace {

struct KOffsets {
    bool ok = false;
    std::string why;
    std::size_t td_proc = 0, td_tid = 0, td_name = 0, td_frame = 0, td_kstack = 0;
    std::size_t need = 0; // bytes of struct thread to read
};

constexpr std::size_t kTdSearch = 0x1000; // bytes of this engine's own struct thread searched
// The trapframe on firmware 0x12600006: FreeBSD's registers from rdi to
// rax where FreeBSD has them (the engine's own read: rdi the fd, rdx the
// length, rax 3), then 0x50 bytes more than FreeBSD before the hardware
// part: rip 0xE8, cs 0xF0 (0x43), rflags 0xF8, rsp 0x100, ss 0x108.
constexpr std::size_t kTfSize = 0x110;
constexpr std::size_t kTfRdi = 0x00, kTfRsi = 0x08, kTfRdx = 0x10, kTfR8 = 0x20, kTfR9 = 0x28, kTfRax = 0x30,
                      kTfRbp = 0x40, kTfR10 = 0x48, kTfRip = 0xE8, kTfCs = 0xF0, kTfRflags = 0xF8, kTfRsp = 0x100;

bool kread(std::uint64_t addr, void* buf, std::size_t len) {
    return kernel_copyout(static_cast<intptr_t>(addr), buf, len) == 0;
}

std::uint64_t q_at(const std::vector<std::uint8_t>& b, std::size_t off) {
    std::uint64_t v = 0;
    std::memcpy(&v, b.data() + off, 8);
    return v;
}

bool kernel_pointer(std::uint64_t v) { return (v >> 48) == 0xFFFF && (v & 7) == 0; }

// The frame pointer of a thread whose struct is `b`, if it lies inside the
// thread's own kernel stack (td_kstack, 16 bytes after td_frame): only then
// is it read. On firmware 0x12600006 the engine's own thread has td_frame at
// 0x460, td_kstack at 0x470, the int after it 1 (not a page count) and its
// frame 0x3930 into a 16 KiB stack; so: within 16 KiB, past the first 4.
constexpr std::uint64_t kKstackBytes = 0x4000;
std::uint64_t frame_in_stack(const std::vector<std::uint8_t>& b, const KOffsets& k) {
    const std::uint64_t base = q_at(b, k.td_kstack), frame = q_at(b, k.td_frame);
    if (!kernel_pointer(base) || (base & 0xFFF)) return 0;
    if (frame < base + 0x1000 || frame + kTfSize > base + kKstackBytes || (frame & 7)) return 0;
    return frame;
}

// Offsets in struct thread, from values only (nothing they point to is read
// until it is shown to be inside this thread's own stack).
KOffsets calibrate() {
    KOffsets k;
    long tid = 0;
    if (thr_self(&tid) != 0) { k.why = "thr_self failed"; return k; }
    const std::uint64_t proc = static_cast<std::uint64_t>(kernel_get_proc(getpid()));
    const std::uint64_t td = static_cast<std::uint64_t>(kernel_get_proc_thread(getpid(), static_cast<pid_t>(tid)));
    if (!kernel_pointer(proc) || !kernel_pointer(td)) { k.why = "no proc or thread address for this engine"; return k; }

    std::vector<std::uint8_t> before(kTdSearch), b(kTdSearch);
    if (!kread(td, before.data(), before.size())) { k.why = "struct thread not readable"; return k; }
    const char* marker = "AlmbCal7q";
    pthread_set_name_np(pthread_self(), marker);
    const bool read_ok = kread(td, b.data(), b.size());
    for (std::size_t i = 0; read_ok && i + 10 <= b.size(); ++i)
        if (std::memcmp(b.data() + i, marker, 10) == 0) { k.td_name = i; break; }
    pthread_set_name_np(pthread_self(), k.td_name ? cstr(reinterpret_cast<const char*>(before.data() + k.td_name), 19).c_str() : "");
    if (!k.td_name) { k.why = "thread name not found"; return k; }
    for (std::size_t i = 0; i + 8 <= 0x100; i += 8)
        if (q_at(b, i) == proc) { k.td_proc = i; break; }
    if (!k.td_proc) { k.why = "td_proc not found"; return k; }
    for (std::size_t i = k.td_proc + 8; i + 4 <= 0x400; i += 4) {
        std::int32_t v = 0;
        std::memcpy(&v, b.data() + i, 4);
        if (v == tid) { k.td_tid = i; break; }
    }
    if (!k.td_tid) { k.why = "td_tid not found"; return k; }

    // FreeBSD 11 order: td_frame, td_kstack_obj, td_kstack, td_kstack_pages.
    // The one place where a page-aligned stack with a small page count has a
    // frame pointer 16 bytes before it pointing inside it, whose saved stack
    // pointer is just below a local of this function.
    const auto here = reinterpret_cast<std::uintptr_t>(&tid);
    for (std::size_t x = 0x10; x + 8 <= 0x800 && !k.td_kstack; x += 8) {
        KOffsets c = k;
        c.td_kstack = x;
        c.td_frame = x - 0x10;
        const std::uint64_t frame = frame_in_stack(b, c);
        if (!frame) continue;
        std::uint8_t tf[kTfSize];
        if (!kread(frame, tf, sizeof tf)) continue;
        std::uint64_t rip = 0, rsp = 0, cs = 0;
        std::memcpy(&rip, tf + kTfRip, 8);
        std::memcpy(&rsp, tf + kTfRsp, 8);
        std::memcpy(&cs, tf + kTfCs, 8);
        if (cs == 0x43 && rip > 0x10000 && rip < 0x800000000000ULL && rsp < here && here - rsp < 0x10000) k = c;
    }
    if (!k.td_kstack) { k.why = "td_frame / td_kstack not found"; return k; }
    k.need = std::max({k.td_proc + 8, k.td_tid + 4, k.td_name + 20, k.td_kstack + 8});
    k.need = (k.need + 0xFF) & ~std::size_t(0xFF);
    k.ok = true;
    return k;
}

// Inside a readable mapping of the process, `len` bytes from `addr`.
bool readable(const std::vector<std::array<std::uint64_t, 3>>& ranges, std::uint64_t addr, std::size_t len) {
    for (const auto& r : ranges)
        if (addr >= r[0] && addr + len <= r[1]) return (r[2] & KVME_PROT_READ) != 0;
    return false;
}

std::string user_string(pid_t pid, const std::vector<std::array<std::uint64_t, 3>>& ranges, std::uint64_t addr) {
    if (!readable(ranges, addr, 95)) return {};
    char buf[96] = {};
    if (kernel_proc_copyout(pid, static_cast<intptr_t>(addr), buf, sizeof buf - 1) != 0) return {};
    std::size_t n = 0;
    while (n < sizeof buf - 1 && buf[n] >= 0x20 && buf[n] < 0x7F) ++n;
    if (n < 4 || (n < sizeof buf - 1 && buf[n] != 0)) return {};
    return std::string(buf, n);
}

} // namespace

JsonValue process_kthreads(int pid, int scan_bytes, int tid_window) {
    JsonValue v = JsonValue::object();
    static std::mutex mutex;
    static KOffsets k;
    std::lock_guard<std::mutex> lock(mutex);
    if (!k.ok) k = calibrate();
    JsonValue off = JsonValue::object();
    off.set("td_proc", hex(k.td_proc));
    off.set("td_tid", hex(k.td_tid));
    off.set("td_name", hex(k.td_name));
    off.set("td_frame", hex(k.td_frame));
    off.set("td_kstack", hex(k.td_kstack));
    off.set("read", hex(k.need));
    v.set("offsets", std::move(off));
    if (!k.ok) {
        v.set("error", "calibration: " + k.why);
        k = KOffsets{};
        return v;
    }
    if (pid <= 0) return v; // calibration only

    // The threads: every tid in a window around the process's first thread's
    // (kern.proc) the SDK finds in this process.
    // (The console's record is 8 bytes longer than the SDK's: a table read.)
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    std::vector<std::uint8_t> table;
    std::string why;
    kinfo_proc kp{};
    bool have_kp = false;
    if (proc_table(mib, 4, table, &why))
        each_record<kinfo_proc>(table, [&](const kinfo_proc& r, const std::uint8_t*, std::size_t) { kp = r; have_kp = true; }, &why);
    if (!have_kp) {
        v.set("error", "no such process");
        return v;
    }
    const std::int64_t want = kp.ki_numthreads;
    const std::string title = title_of(pid);
    const auto ranges = vm_ranges(pid);
    const std::vector<Module> mods = modules_of(pid, title, ranges);
    JsonValue ml = JsonValue::array();
    for (const Module& m : mods) {
        JsonValue x = JsonValue::object();
        x.set("name", m.name);
        x.set("base", hex(m.base));
        x.set("text_end", hex(m.text_end));
        ml.push(std::move(x));
    }
    v.set("modules", std::move(ml));

    t_read_via_kernel = true;
    const std::size_t scan = static_cast<std::size_t>(std::clamp(scan_bytes, 0, 256 * 1024)) & ~std::size_t(7);
    std::vector<std::uint64_t> stack(scan / 8 + 1);
    JsonValue threads = JsonValue::array();
    std::int64_t found = 0;
    const int window = std::clamp(tid_window, 1, 200000);
    // Threads can have lower tids than the first one listed: both sides.
    for (std::int64_t tid = std::max<std::int64_t>(100000, kp.ki_tid - window); tid < kp.ki_tid + window && found < want; ++tid) {
        const std::uint64_t td = static_cast<std::uint64_t>(kernel_get_proc_thread(pid, static_cast<pid_t>(tid)));
        if (!kernel_pointer(td)) continue;
        ++found;
        JsonValue t = JsonValue::object();
        t.set("tid", tid);
        std::vector<std::uint8_t> b(k.need);
        if (!kread(td, b.data(), b.size())) {
            t.set("error", "struct thread not readable");
            threads.push(std::move(t));
            continue;
        }
        t.set("name", cstr(reinterpret_cast<const char*>(b.data() + k.td_name), 20));
        const std::uint64_t frame = frame_in_stack(b, k);
        std::uint8_t tf[kTfSize] = {};
        if (!frame || !kread(frame, tf, sizeof tf)) {
            t.set("error", "frame not inside its kernel stack");
            threads.push(std::move(t));
            continue;
        }
        auto reg = [&](std::size_t o) {
            std::uint64_t x = 0;
            std::memcpy(&x, tf + o, 8);
            return x;
        };
        const std::uint64_t rip = reg(kTfRip), rsp = reg(kTfRsp);
        t.set("rip", where(mods, rip));
        t.set("rsp", hex(rsp));
        t.set("rbp", hex(reg(kTfRbp)));
        t.set("rax", static_cast<std::int64_t>(reg(kTfRax)));
        t.set("rflags", hex(reg(kTfRflags)));
        // The system call from Sony's stub before rip, and its arguments
        // (with any that point at text in the process).
        std::uint8_t code[24] = {};
        std::int64_t number = -1;
        if (module_at(mods, rip - 18) && read_code(pid, mods, rip - 18, code, sizeof code) && code[16] == 0x0f && code[17] == 0x05) {
            for (std::size_t i = 16; i-- > 0;) {
                std::uint32_t imm = 0;
                if (code[i] == 0xb8 && i + 5 <= 16) std::memcpy(&imm, code + i + 1, 4);
                else if (i + 7 <= 16 && code[i] == 0x48 && code[i + 1] == 0xc7 && code[i + 2] == 0xc0) std::memcpy(&imm, code + i + 3, 4);
                else continue;
                number = imm;
                break;
            }
        }
        t.set("syscall", number);
        JsonValue args = JsonValue::array();
        JsonValue strings = JsonValue::object();
        int ai = 0;
        for (std::size_t o : {kTfRdi, kTfRsi, kTfRdx, kTfR10, kTfR8, kTfR9}) {
            const std::uint64_t a = reg(o);
            args.push(hex(a));
            if (std::string str = user_string(pid, ranges, a); !str.empty()) strings.set("arg" + std::to_string(ai), str);
            ++ai;
        }
        t.set("args", std::move(args));
        if (!strings.fields().empty()) t.set("arg_strings", std::move(strings));
        JsonValue frames = JsonValue::array();
        std::size_t have = 0;
        for (std::uint64_t at = rsp; have < scan;) {
            const std::size_t chunk = std::min<std::size_t>(scan - have, 4096 - (at & 4095));
            if (!readable(ranges, at, chunk)) break;
            if (kernel_proc_copyout(pid, static_cast<intptr_t>(at), reinterpret_cast<std::uint8_t*>(stack.data()) + have, chunk) != 0) break;
            have += chunk;
            at += chunk;
        }
        int kept = 0;
        for (std::size_t i = 0; i < have / 8 && kept < 32; ++i) {
            const std::uint64_t a = stack[i];
            if (!module_at(mods, a) || !after_call(pid, mods, a)) continue;
            frames.push(where(mods, a));
            ++kept;
        }
        t.set("stack_read", static_cast<std::int64_t>(have));
        t.set("frames", std::move(frames));
        threads.push(std::move(t));
    }
    t_read_via_kernel = false;
    v.set("threads_expected", want);
    v.set("threads", std::move(threads));
    return v;
}

} // namespace alembic::engine::platform
