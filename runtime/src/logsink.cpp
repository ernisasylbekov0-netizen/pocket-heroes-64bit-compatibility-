// Session log file. On Android 10+ the file is created through MediaStore in
// Download/PocketHeroes-arm64/ (no storage permission needed); older Android
// uses the public Download folder directly, then the app's own folders.
// Content: a device header, the previous session's tail (to catch crashes),
// this process's logcat stream (Java + native + game logs), crash reports and
// frame-time statistics.
#include "logsink.h"
#include "rt.h"
#include <mutex>
#include <thread>
#include <vector>
#include <algorithm>
#include <ctime>
#include <cstdio>
#include <cstdarg>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <chrono>
#include <map>
#include <cctype>
#ifdef __ANDROID__
#include <jni.h>
#include <android/log.h>
#endif

namespace rt {

static const char* kFolder = "PocketHeroes-arm64";
static const int kKeep = 10;
static const size_t kCap = 32u << 20;  // stop after 32 MiB per session

static std::mutex g_mu;
static int g_fd = -1;
static size_t g_written = 0;
static bool g_logcat_mode = false;
static bool g_capped = false;
static std::string g_where = "(no log file)";
static std::string g_internal_dir;

const std::string& logsink_location() { return g_where; }

// ---------------------------------------------------------------- settings.txt
static std::map<std::string, std::string> g_settings;
static std::string g_settings_where = "(defaults)";
static const char* kDefaultSettings =
    "# Pocket Heroes arm64 port - settings (Developed by chardteezy)\n"
    "# Edit with any text editor, keep the file name, then restart the game.\n"
    "\n"
    "# How the game fills wide (18:9 / 20:9) screens:\n"
    "#   balanced - full screen, backgrounds stretched at most 12%, small crop (default)\n"
    "#   fill     - full screen, no stretching, backgrounds cropped top/bottom\n"
    "#   stretch  - original game behaviour, backgrounds stretched to fit\n"
    "#   fit      - no stretching or crop, wider layout, black bars beside some backgrounds\n"
    "aspect = balanced\n";
static void parse_settings(const std::string& text) {
    size_t p = 0;
    while (p < text.size()) {
        size_t e = text.find('\n', p); if (e == std::string::npos) e = text.size();
        std::string l = text.substr(p, e - p); p = e + 1;
        if (auto h = l.find('#'); h != std::string::npos) l.resize(h);
        auto eq = l.find('='); if (eq == std::string::npos) continue;
        auto trim = [](std::string v) { size_t a = v.find_first_not_of(" \t\r"), b = v.find_last_not_of(" \t\r"); return a == std::string::npos ? std::string() : v.substr(a, b - a + 1); };
        std::string k = trim(l.substr(0, eq)), v = trim(l.substr(eq + 1));
        for (auto& ch : k) ch = char(tolower((unsigned char)ch));
        for (auto& ch : v) ch = char(tolower((unsigned char)ch));
        if (!k.empty()) g_settings[k] = v;
    }
}
std::string setting(const char* key, const char* def) {
    std::string env = std::string("PHRT_") + key;
    for (auto& ch : env) ch = char(toupper((unsigned char)ch));
    if (const char* v = getenv(env.c_str())) return v;
    auto it = g_settings.find(key);
    return it != g_settings.end() && !it->second.empty() ? it->second : def;
}
static std::string read_fd_all(int fd) { std::string r; char b[4096]; ssize_t n; while ((n = read(fd, b, sizeof b)) > 0) r.append(b, size_t(n)); return r; }

static void raw_write(const char* s, size_t n) {
    if (g_fd < 0 || g_capped) return;
    if (g_written + n > kCap) {
        const char* m = "\n*** log size limit reached (32 MiB); further output dropped ***\n";
        (void)!write(g_fd, m, strlen(m)); g_capped = true; return;
    }
    while (n > 0) { ssize_t w = write(g_fd, s, n); if (w <= 0) return; s += w; n -= size_t(w); g_written += size_t(w); }
}
void logsink_line(const char* line) {
    std::lock_guard<std::mutex> l(g_mu);
    raw_write(line, strlen(line)); raw_write("\n", 1);
}
static std::string stamp() {
    struct timeval tv; gettimeofday(&tv, nullptr);
    struct tm t; localtime_r(&tv.tv_sec, &t);
    char b[64]; snprintf(b, sizeof b, "%02d-%02d %02d:%02d:%02d.%03d %5d %5d ", t.tm_mon + 1, t.tm_mday, t.tm_hour,
                         t.tm_min, t.tm_sec, int(tv.tv_usec / 1000), int(getpid()), int(gettid()));
    return b;
}
void logsink_from_rtlog(const char* msg) {
    if (g_logcat_mode || g_fd < 0) return;
    std::string s = stamp() + "I phrt: " + msg;
    logsink_line(s.c_str());
}
void logsink_fatal(const char* msg) {
    std::string s = stamp() + "F CRASH: " + msg;
    std::lock_guard<std::mutex> l(g_mu);
    raw_write(s.data(), s.size()); raw_write("\n", 1);
    if (g_fd >= 0) fsync(g_fd);
}

static void hline(const char* fmt, ...) {
    char b[1024]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    logsink_line(b);
}

// ---------------------------------------------------------------- perf stats
void logsink_perf_frame(double ms) {
    static std::mutex mu;
    static int frames = 0; static double sum = 0, mx = 0, slow = 0;
    static auto t0 = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> l(mu);
    frames++; sum += ms; mx = std::max(mx, ms); if (ms > 33.4) slow++;
    double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (el >= 10.0) {
        log("perf: %d frames in %.1fs (%.1f fps) | game+JIT time per frame avg %.2f ms, max %.2f ms, %d frames over 33 ms",
            frames, el, frames / el, sum / frames, mx, int(slow));
        frames = 0; sum = mx = slow = 0; t0 = std::chrono::steady_clock::now();
    }
}

// ---------------------------------------------------------------- previous session
static int read_last_pid() {
    if (g_internal_dir.empty()) return 0;
    FILE* f = fopen((g_internal_dir + "/phrt_last_pid").c_str(), "r");
    int pid = 0; if (f) { if (fscanf(f, "%d", &pid) != 1) pid = 0; fclose(f); }
    return pid;
}
static void write_last_pid() {
    if (g_internal_dir.empty()) return;
    FILE* f = fopen((g_internal_dir + "/phrt_last_pid").c_str(), "w");
    if (f) { fprintf(f, "%d\n", int(getpid())); fclose(f); }
}
static void dump_previous_session() {
    int old = read_last_pid();
    write_last_pid();
    if (old <= 0 || old == getpid()) return;
#ifdef __ANDROID__
    char cmd[128]; snprintf(cmd, sizeof cmd, "logcat -d -v threadtime --pid=%d 2>/dev/null", old);
    FILE* p = popen(cmd, "r");
    if (!p) return;
    std::vector<std::string> lines; char buf[2048];
    while (fgets(buf, sizeof buf, p)) { size_t n = strlen(buf); if (n && buf[n - 1] == '\n') buf[n - 1] = 0; lines.emplace_back(buf); }
    pclose(p);
    if (lines.empty()) { hline("(previous session pid %d: no lines left in the system log buffer)", old); return; }
    bool crashed = false;
    for (auto& l : lines) if (l.find("FATAL EXCEPTION") != std::string::npos || l.find("Fatal signal") != std::string::npos || l.find("CRASH") != std::string::npos || l.find("FATAL:") != std::string::npos) crashed = true;
    size_t from = lines.size() > 400 ? lines.size() - 400 : 0;
    hline("===== PREVIOUS SESSION (pid %d)%s: last %zu lines =====", old, crashed ? " - ENDED WITH A CRASH" : "", lines.size() - from);
    for (size_t i = from; i < lines.size(); i++) logsink_line(lines[i].c_str());
    hline("===== END OF PREVIOUS SESSION =====");
    hline("");
#endif
}

// ---------------------------------------------------------------- logcat capture
static void start_logcat_capture(int sdk) {
#ifdef __ANDROID__
    if (sdk < 24) return;  // logcat --pid needs Android 7
    char cmd[96]; snprintf(cmd, sizeof cmd, "logcat -v threadtime --pid=%d 2>/dev/null", int(getpid()));
    FILE* p = popen(cmd, "r");
    if (!p) return;
    g_logcat_mode = true;
    std::thread([p] {
        char buf[4096];
        while (fgets(buf, sizeof buf, p)) { size_t n = strlen(buf); if (n && buf[n - 1] == '\n') buf[n - 1] = 0; logsink_line(buf); }
        g_logcat_mode = false;  // logcat died: fall back to direct writes
        pclose(p);
    }).detach();
#else
    (void)sdk;
#endif
}

// ---------------------------------------------------------------- directory helpers
static bool mkdirs(const std::string& p) {
    std::string cur;
    for (size_t i = 0; i <= p.size(); i++) {
        if (i == p.size() || p[i] == '/') { if (!cur.empty()) mkdir(cur.c_str(), 0775); }
        if (i < p.size()) cur += p[i];
    }
    struct stat st; return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
static void prune_dir(const std::string& dir) {
    DIR* d = opendir(dir.c_str()); if (!d) return;
    std::vector<std::string> v;
    while (auto e = readdir(d)) { std::string n = e->d_name; if (n.rfind("ph_", 0) == 0 && n.size() > 4 && n.substr(n.size() - 4) == ".txt") v.push_back(n); }
    closedir(d);
    std::sort(v.begin(), v.end());
    for (size_t i = 0; i + (kKeep - 1) < v.size(); i++) unlink((dir + "/" + v[i]).c_str());
}
static bool open_in_dir(const std::string& dir, const std::string& name) {
    if (!mkdirs(dir)) return false;
    prune_dir(dir);
    int fd = open((dir + "/" + name).c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0664);
    if (fd < 0) return false;
    g_fd = fd; g_where = dir + "/" + name; return true;
}

#ifdef __ANDROID__
// ---------------------------------------------------------------- JNI helpers
struct J {
    JNIEnv* e;
    bool ok() { if (e->ExceptionCheck()) { e->ExceptionClear(); return false; } return true; }
    jclass cls(const char* n) { jclass c = e->FindClass(n); return ok() ? c : nullptr; }
    std::string str(jobject s) {
        if (!s) return "";
        const char* c = e->GetStringUTFChars((jstring)s, nullptr); std::string r = c ? c : "";
        if (c) e->ReleaseStringUTFChars((jstring)s, c);
        return r;
    }
    std::string sfield(const char* cn, const char* fn) {
        jclass c = cls(cn); if (!c) return "?";
        jfieldID f = e->GetStaticFieldID(c, fn, "Ljava/lang/String;"); if (!ok() || !f) return "?";
        jobject v = e->GetStaticObjectField(c, f); if (!ok()) return "?";
        return str(v);
    }
    int ifield(const char* cn, const char* fn) {
        jclass c = cls(cn); if (!c) return 0;
        jfieldID f = e->GetStaticFieldID(c, fn, "I"); if (!ok() || !f) return 0;
        int v = e->GetStaticIntField(c, f); return ok() ? v : 0;
    }
    std::string path_of(jobject file) {
        if (!file) return "";
        jclass fc = e->GetObjectClass(file);
        jmethodID m = e->GetMethodID(fc, "getAbsolutePath", "()Ljava/lang/String;");
        jobject s = e->CallObjectMethod(file, m); if (!ok()) return "";
        return str(s);
    }
};

static jobject app_context(J& j) {
    jclass at = j.cls("android/app/ActivityThread"); if (!at) return nullptr;
    jmethodID m = j.e->GetStaticMethodID(at, "currentApplication", "()Landroid/app/Application;"); if (!j.ok()) return nullptr;
    jobject app = j.e->CallStaticObjectMethod(at, m); if (!j.ok()) return nullptr;
    return app;
}

// MediaStore.Downloads (Android 10+): returns a writable fd, or -1
static int mediastore_open(J& j, jobject ctx, const std::string& name) {
    JNIEnv* e = j.e;
    const std::string rel = std::string("Download/") + kFolder + "/";
    jclass ctxc = e->GetObjectClass(ctx);
    jobject cr = e->CallObjectMethod(ctx, e->GetMethodID(ctxc, "getContentResolver", "()Landroid/content/ContentResolver;"));
    if (!j.ok() || !cr) return -1;
    jclass dl = j.cls("android/provider/MediaStore$Downloads"); if (!dl) return -1;
    jobject base = e->GetStaticObjectField(dl, e->GetStaticFieldID(dl, "EXTERNAL_CONTENT_URI", "Landroid/net/Uri;"));
    if (!j.ok() || !base) return -1;
    jclass crc = e->GetObjectClass(cr);

    // keep only the newest logs: delete our older ph_*.txt entries
    {
        jclass strc = j.cls("java/lang/String");
        jobjectArray proj = e->NewObjectArray(1, strc, e->NewStringUTF("_id"));
        jobjectArray args = e->NewObjectArray(1, strc, e->NewStringUTF(rel.c_str()));
        jmethodID q = e->GetMethodID(crc, "query", "(Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;");
        jobject cur = e->CallObjectMethod(cr, q, base, proj, e->NewStringUTF("relative_path=? AND _display_name LIKE 'ph\\_%' ESCAPE '\\'"), args, e->NewStringUTF("date_added DESC"));
        if (j.ok() && cur) {
            jclass cc = e->GetObjectClass(cur);
            jmethodID next = e->GetMethodID(cc, "moveToNext", "()Z"), getl = e->GetMethodID(cc, "getLong", "(I)J"), close = e->GetMethodID(cc, "close", "()V");
            jclass cu = j.cls("android/content/ContentUris");
            jmethodID with = e->GetStaticMethodID(cu, "withAppendedId", "(Landroid/net/Uri;J)Landroid/net/Uri;");
            jmethodID del = e->GetMethodID(crc, "delete", "(Landroid/net/Uri;Ljava/lang/String;[Ljava/lang/String;)I");
            int idx = 0;
            while (e->CallBooleanMethod(cur, next) && j.ok()) {
                jlong id = e->CallLongMethod(cur, getl, 0);
                if (++idx >= kKeep) {
                    jobject u = e->CallStaticObjectMethod(cu, with, base, id);
                    if (j.ok()) { e->CallIntMethod(cr, del, u, nullptr, nullptr); j.ok(); }
                }
            }
            e->CallVoidMethod(cur, close); j.ok();
        }
    }

    jclass cvc = j.cls("android/content/ContentValues"); if (!cvc) return -1;
    jobject cv = e->NewObject(cvc, e->GetMethodID(cvc, "<init>", "()V"));
    jmethodID put = e->GetMethodID(cvc, "put", "(Ljava/lang/String;Ljava/lang/String;)V");
    e->CallVoidMethod(cv, put, e->NewStringUTF("_display_name"), e->NewStringUTF(name.c_str()));
    e->CallVoidMethod(cv, put, e->NewStringUTF("mime_type"), e->NewStringUTF("text/plain"));
    e->CallVoidMethod(cv, put, e->NewStringUTF("relative_path"), e->NewStringUTF(rel.c_str()));
    if (!j.ok()) return -1;
    jobject uri = e->CallObjectMethod(cr, e->GetMethodID(crc, "insert", "(Landroid/net/Uri;Landroid/content/ContentValues;)Landroid/net/Uri;"), base, cv);
    if (!j.ok() || !uri) return -1;
    jobject pfd = e->CallObjectMethod(cr, e->GetMethodID(crc, "openFileDescriptor", "(Landroid/net/Uri;Ljava/lang/String;)Landroid/os/ParcelFileDescriptor;"), uri, e->NewStringUTF("w"));
    if (!j.ok() || !pfd) return -1;
    jclass pc = e->GetObjectClass(pfd);
    int fd = e->CallIntMethod(pfd, e->GetMethodID(pc, "detachFd", "()I"));
    if (!j.ok()) return -1;
    e->CallVoidMethod(pfd, e->GetMethodID(pc, "close", "()V")); j.ok();
    return fd;
}

// settings.txt in Download/PocketHeroes-arm64 via MediaStore (own file); created with defaults
static void mediastore_settings(J& j, jobject ctx) {
    JNIEnv* e = j.e;
    const std::string rel = std::string("Download/") + kFolder + "/";
    jclass ctxc = e->GetObjectClass(ctx);
    jobject cr = e->CallObjectMethod(ctx, e->GetMethodID(ctxc, "getContentResolver", "()Landroid/content/ContentResolver;"));
    if (!j.ok() || !cr) return;
    jclass dl = j.cls("android/provider/MediaStore$Downloads"); if (!dl) return;
    jobject base = e->GetStaticObjectField(dl, e->GetStaticFieldID(dl, "EXTERNAL_CONTENT_URI", "Landroid/net/Uri;"));
    if (!j.ok() || !base) return;
    jclass crc = e->GetObjectClass(cr);
    jclass strc = j.cls("java/lang/String");
    jobjectArray proj = e->NewObjectArray(1, strc, e->NewStringUTF("_id"));
    jobjectArray args = e->NewObjectArray(2, strc, nullptr);
    e->SetObjectArrayElement(args, 0, e->NewStringUTF(rel.c_str()));
    e->SetObjectArrayElement(args, 1, e->NewStringUTF("settings.txt"));
    jmethodID q = e->GetMethodID(crc, "query", "(Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;");
    jobject cur = e->CallObjectMethod(cr, q, base, proj, e->NewStringUTF("relative_path=? AND _display_name=?"), args, nullptr);
    jlong id = -1;
    if (j.ok() && cur) {
        jclass cc = e->GetObjectClass(cur);
        if (e->CallBooleanMethod(cur, e->GetMethodID(cc, "moveToNext", "()Z")) && j.ok()) id = e->CallLongMethod(cur, e->GetMethodID(cc, "getLong", "(I)J"), 0);
        j.ok(); e->CallVoidMethod(cur, e->GetMethodID(cc, "close", "()V")); j.ok();
    }
    jmethodID ofd = e->GetMethodID(crc, "openFileDescriptor", "(Landroid/net/Uri;Ljava/lang/String;)Landroid/os/ParcelFileDescriptor;");
    auto fd_of = [&](jobject uri, const char* mode) -> int {
        jobject pfd = e->CallObjectMethod(cr, ofd, uri, e->NewStringUTF(mode));
        if (!j.ok() || !pfd) return -1;
        jclass pc = e->GetObjectClass(pfd);
        int fd = e->CallIntMethod(pfd, e->GetMethodID(pc, "detachFd", "()I")); if (!j.ok()) return -1;
        e->CallVoidMethod(pfd, e->GetMethodID(pc, "close", "()V")); j.ok();
        return fd;
    };
    if (id >= 0) {
        jclass cu = j.cls("android/content/ContentUris");
        jobject uri = e->CallStaticObjectMethod(cu, e->GetStaticMethodID(cu, "withAppendedId", "(Landroid/net/Uri;J)Landroid/net/Uri;"), base, id);
        if (!j.ok()) return;
        int fd = fd_of(uri, "r");
        if (fd >= 0) { parse_settings(read_fd_all(fd)); close(fd); g_settings_where = rel + "settings.txt"; }
        return;
    }
    // create with defaults
    jclass cvc = j.cls("android/content/ContentValues"); if (!cvc) return;
    jobject cv = e->NewObject(cvc, e->GetMethodID(cvc, "<init>", "()V"));
    jmethodID put = e->GetMethodID(cvc, "put", "(Ljava/lang/String;Ljava/lang/String;)V");
    e->CallVoidMethod(cv, put, e->NewStringUTF("_display_name"), e->NewStringUTF("settings.txt"));
    e->CallVoidMethod(cv, put, e->NewStringUTF("mime_type"), e->NewStringUTF("text/plain"));
    e->CallVoidMethod(cv, put, e->NewStringUTF("relative_path"), e->NewStringUTF(rel.c_str()));
    if (!j.ok()) return;
    jobject uri = e->CallObjectMethod(cr, e->GetMethodID(crc, "insert", "(Landroid/net/Uri;Landroid/content/ContentValues;)Landroid/net/Uri;"), base, cv);
    if (!j.ok() || !uri) return;
    int fd = fd_of(uri, "w");
    if (fd >= 0) { (void)!write(fd, kDefaultSettings, strlen(kDefaultSettings)); close(fd); g_settings_where = rel + "settings.txt (created with defaults)"; }
    parse_settings(kDefaultSettings);
}
#endif

static void file_settings(const std::string& dir) {
    std::string p = dir + "/settings.txt";
    int fd = open(p.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { parse_settings(read_fd_all(fd)); close(fd); g_settings_where = p; return; }
    if (mkdirs(dir)) {
        fd = open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0664);
        if (fd >= 0) { (void)!write(fd, kDefaultSettings, strlen(kDefaultSettings)); close(fd); g_settings_where = p + " (created with defaults)"; }
    }
    parse_settings(kDefaultSettings);
}

// ---------------------------------------------------------------- init
void logsink_init(void* envp) {
    time_t now = time(nullptr); struct tm t; localtime_r(&now, &t);
    char name[64]; strftime(name, sizeof name, "ph_%Y%m%d_%H%M%S.txt", &t);
    char when[64]; strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S %z", &t);
    int sdk = 0;
    std::string device, android, soc, abis, version;

#ifdef __ANDROID__
    JNIEnv* env = static_cast<JNIEnv*>(envp);
    if (env) {
        J j{env};
        env->PushLocalFrame(256);
        sdk = j.ifield("android/os/Build$VERSION", "SDK_INT");
        android = j.sfield("android/os/Build$VERSION", "RELEASE");
        device = j.sfield("android/os/Build", "MANUFACTURER") + " " + j.sfield("android/os/Build", "MODEL") +
                 " (" + j.sfield("android/os/Build", "DEVICE") + ")";
        soc = "hardware=" + j.sfield("android/os/Build", "HARDWARE") + " board=" + j.sfield("android/os/Build", "BOARD");
        if (sdk >= 31) soc += " soc=" + j.sfield("android/os/Build", "SOC_MANUFACTURER") + " " + j.sfield("android/os/Build", "SOC_MODEL");
        if (jclass b = j.cls("android/os/Build")) {
            jfieldID f = env->GetStaticFieldID(b, "SUPPORTED_ABIS", "[Ljava/lang/String;");
            if (j.ok() && f) {
                auto arr = (jobjectArray)env->GetStaticObjectField(b, f);
                for (jsize i = 0; arr && i < env->GetArrayLength(arr); i++) { if (i) abis += ","; abis += j.str(env->GetObjectArrayElement(arr, i)); }
            }
        }
        jobject ctx = app_context(j);
        if (ctx) {
            jclass cc = env->GetObjectClass(ctx);
            g_internal_dir = j.path_of(env->CallObjectMethod(ctx, env->GetMethodID(cc, "getFilesDir", "()Ljava/io/File;")));
            j.ok();
            jobject pm = env->CallObjectMethod(ctx, env->GetMethodID(cc, "getPackageManager", "()Landroid/content/pm/PackageManager;"));
            jobject pn = env->CallObjectMethod(ctx, env->GetMethodID(cc, "getPackageName", "()Ljava/lang/String;"));
            if (j.ok() && pm && pn) {
                jobject pi = env->CallObjectMethod(pm, env->GetMethodID(env->GetObjectClass(pm), "getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;"), pn, 0);
                if (j.ok() && pi) version = j.str(env->GetObjectField(pi, env->GetFieldID(env->GetObjectClass(pi), "versionName", "Ljava/lang/String;")));
                j.ok();
            }
            // 1) MediaStore Download/ (Android 10+, no permission needed)
            if (sdk >= 29) {
                mediastore_settings(j, ctx);
                int fd = mediastore_open(j, ctx, name);
                if (fd >= 0) { g_fd = fd; g_where = std::string("Download/") + kFolder + "/" + name; }
            }
            // 2) public Download folder by path (Android 9 and older, needs storage permission)
            if (g_fd < 0) {
                if (jclass envc = j.cls("android/os/Environment")) {
                    jmethodID m = env->GetStaticMethodID(envc, "getExternalStoragePublicDirectory", "(Ljava/lang/String;)Ljava/io/File;");
                    jobject dir = env->CallStaticObjectMethod(envc, m, env->NewStringUTF("Download"));
                    if (j.ok()) { std::string d = j.path_of(dir) + "/" + kFolder; if (sdk < 29) file_settings(d); open_in_dir(d, name); }
                }
            }
            // 3) app-specific external folder: Android/data/com.droidhang.ph/files/logs
            if (g_fd < 0) {
                jobject dir = env->CallObjectMethod(ctx, env->GetMethodID(cc, "getExternalFilesDir", "(Ljava/lang/String;)Ljava/io/File;"), env->NewStringUTF("logs"));
                if (j.ok() && dir) open_in_dir(j.path_of(dir), name);
            }
        }
        // 4) internal storage as a last resort
        if (g_fd < 0 && !g_internal_dir.empty()) open_in_dir(g_internal_dir + "/logs", name);
        env->PopLocalFrame(nullptr);
    }
#else
    (void)envp;
    const char* dir = getenv("PH_LOG_DIR");
    std::string d = dir ? dir : "/tmp/ph_logs";
    g_internal_dir = d;
    file_settings(d);
    open_in_dir(d, name);
    device = "host test build"; android = "-";
#endif

    hline("==================================================================");
    hline(" Pocket Heroes arm64 port - session log");
    hline(" Developed by chardteezy | runtime phrt (dynarmic ARM32->ARM64 JIT)");
    hline("==================================================================");
    hline("started     : %s", when);
    hline("app version : %s", version.empty() ? "?" : version.c_str());
    hline("runtime     : built %s %s", __DATE__, __TIME__);
    hline("device      : %s", device.c_str());
    hline("android     : %s (API %d)", android.c_str(), sdk);
    hline("chipset     : %s", soc.c_str());
    hline("ABIs        : %s", abis.c_str());
    hline("log file    : %s", g_where.c_str());
    if (g_settings.empty()) parse_settings(kDefaultSettings);
    hline("settings    : %s", g_settings_where.c_str());
    hline("  aspect=%s", setting("aspect", "balanced").c_str());
    hline("(GPU name/driver is logged below when the game first queries OpenGL)");
    hline("");
    dump_previous_session();
    start_logcat_capture(sdk);
    if (!g_logcat_mode) hline("(logcat capture unavailable: writing runtime log lines directly)");
    log("log file: %s", g_where.c_str());
}
}  // namespace rt
