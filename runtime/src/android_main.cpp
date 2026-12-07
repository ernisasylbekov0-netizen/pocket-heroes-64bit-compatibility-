// arm64 libgame.so shim: what System.loadLibrary("game") actually loads.
#include "jni_host.h"
#include "logsink.h"
#include <dlfcn.h>
#include <fstream>
#include <string>

namespace rt {
struct NativeDef { const char* cls; const char* name; const char* sig; void* fn; const char* guest_sym; u32 guest; };
extern NativeDef g_natives[];
extern const int g_native_count;
}
using namespace rt;

static std::string self_dir() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&self_dir), &info) && info.dli_fname) {
        std::string p = info.dli_fname; auto s = p.rfind('/');
        if (s != std::string::npos) return p.substr(0, s);
    }
    return ".";
}

static bool read_file(const std::string& p, std::vector<u8>& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return !out.empty();
}

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void*) {
    g_vm = vm;
    JNIEnv* env = host_env();
    logsink_init(env);
    log("phrt: Pocket Heroes arm64 runtime starting");

    init_runtime();
    register_libc(); register_pthread(); register_misc(); register_gl();
    build_guest_jni(host_jni_backend());

    std::string path = self_dir() + "/libgame_arm32.so";
    std::vector<u8> so;
    if (!read_file(path, so)) fatal("cannot read %s (is extractNativeLibs enabled?)", path.c_str());
    if (!load_elf(so, g_game)) fatal("failed to load guest library");
    for (auto& m : g_game.missing_imports) log("missing import: %s", m.c_str());
    apply_game_patches(g_game);

    {
        NativeScope scope(env);
        log("running %zu guest constructors", g_game.init_array.size());
        for (u32 fn : g_game.init_array) scope.cpu->call(fn, {});
        u32 onload = g_game.sym("JNI_OnLoad");
        if (onload) {
            u32 v = u32(scope.cpu->call(onload, {g_jni.vm, 0}));
            log("guest JNI_OnLoad -> %08x", v);
        }
    }

    int ok = 0;
    for (int i = 0; i < g_native_count; i++) {
        NativeDef& d = g_natives[i];
        d.guest = g_game.sym(d.guest_sym);
        if (!d.guest) { log("guest native missing: %s", d.guest_sym); continue; }
        jclass c = env->FindClass(d.cls);
        if (!c) { env->ExceptionClear(); log("class not found: %s", d.cls); continue; }
        JNINativeMethod m{const_cast<char*>(d.name), const_cast<char*>(d.sig), d.fn};
        if (env->RegisterNatives(c, &m, 1) != 0) { env->ExceptionClear(); log("RegisterNatives failed: %s.%s", d.cls, d.name); }
        else ok++;
        env->DeleteLocalRef(c);
    }
    log("phrt: registered %d/%d natives; handing over to the game", ok, g_native_count);
    return JNI_VERSION_1_6;
}
