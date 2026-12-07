// Host (x86-64) test: load libgame.so through the runtime, run static
// constructors, JNI_OnLoad, then drive the cocos2d-x boot natives with a fake JVM.
#include "../src/rt.h"
#include "../src/jni_guest.h"
#include "../src/logsink.h"
#include <fstream>
#include <map>
#include <chrono>
#include <set>
#include <unistd.h>

using namespace rt;

struct FakeJava : JniBackend {
    std::mutex mu;
    std::map<u32, std::string> strings;   // jstring handles
    std::map<u32, std::string> names;     // class / method handles -> description
    u32 next = 0x1000;
    std::map<std::string, int> calls;
    u32 handle(const std::string& desc) { std::lock_guard<std::mutex> l(mu); u32 h = next += 4; names[h] = desc; return h; }
    u32 jstr(const std::string& s) { std::lock_guard<std::mutex> l(mu); u32 h = next += 4; strings[h] = s; return h; }
    HleFn env_fn(int slot) override;
    bool env_deferred(int) override { return false; }
};
static FakeJava g_fj;

static HleFn call_logger(const char* kind) {
    std::string k = kind;
    return [k](Cpu&, Args& a) {
        a.u(); u32 obj = a.u(); u32 mid = a.u(); (void)obj;
        std::string m = g_fj.names.count(mid) ? g_fj.names[mid] : "?";
        if (g_fj.calls[m]++ < 2) log("  java call %s %s", k.c_str(), m.c_str());
        if (m.find("terminateProcess") != std::string::npos) {
            Cpu* c = Cpu::current(); u32 sp = c->r(13);
            log("  backtrace (lr=%08x):", c->r(14));
            for (u32 i = 0; i < 256; i++) { u32 v = mem.r32(sp + 4 * i); if (v > g_game.base + 0x22a000 && v < g_game.base + 0x5be000) log("    sp+%03x: lib+%06x", 4 * i, v - g_game.base); }
        }
        // methods returning String: hand back a plausible value
        if (k.find("Object") != std::string::npos) {
            if (m.find("PackageName") != std::string::npos) { a.ret(g_fj.jstr("com.droidhang.ph")); return; }
            if (m.find("WritablePath") != std::string::npos) { a.ret(g_fj.jstr("/tmp/ph_data")); return; }
            if (m.find("Language") != std::string::npos) { a.ret(g_fj.jstr("en")); return; }
            a.ret(g_fj.jstr(""));
            return;
        }
        a.ret(0);
    };
}

HleFn FakeJava::env_fn(int slot) {
    auto is = [&](const char* n) { return slot == jni_slot(n); };
    if (is("GetVersion")) return [](Cpu&, Args& a) { a.ret(0x10006); };
    if (is("FindClass")) return [](Cpu&, Args& a) { a.u(); const char* n = a.s(); a.ret(g_fj.handle(std::string("class ") + n)); };
    if (is("GetObjectClass")) return [](Cpu&, Args& a) { a.ret(g_fj.handle("class <obj>")); };
    if (is("GetMethodID") || is("GetStaticMethodID")) return [](Cpu&, Args& a) {
        a.u(); u32 cls = a.u(); const char* n = a.s(); const char* sig = a.s();
        a.ret(g_fj.handle(g_fj.names[cls] + "." + n + sig));
    };
    if (is("GetFieldID") || is("GetStaticFieldID")) return [](Cpu&, Args& a) { a.u(); a.u(); const char* n = a.s(); a.ret(g_fj.handle(std::string("field ") + n)); };
    if (is("NewStringUTF")) return [](Cpu&, Args& a) { a.u(); const char* s = a.s(); a.ret(g_fj.jstr(s ? s : "")); };
    if (is("GetStringUTFChars")) return [](Cpu&, Args& a) {
        a.u(); u32 h = a.u(); u32 iscopy = a.u(); if (iscopy) mem.h<u8>(iscopy)[0] = 1;
        a.ret(mem.strdup(g_fj.strings[h].c_str()));
    };
    if (is("ReleaseStringUTFChars")) return [](Cpu&, Args& a) { a.u(); a.u(); mem.free(a.u()); };
    if (is("GetStringUTFLength") || is("GetStringLength")) return [](Cpu&, Args& a) { a.u(); a.ret(u32(g_fj.strings[a.u()].size())); };
    if (is("NewGlobalRef") || is("NewLocalRef")) return [](Cpu&, Args& a) { a.u(); a.ret(a.u()); };
    if (is("RegisterNatives")) return [](Cpu&, Args& a) {
        a.u(); u32 cls = a.u(); u32 tab = a.u(); int n = a.i();
        log("RegisterNatives on %s: %d methods", g_fj.names[cls].c_str(), n);
        for (int i = 0; i < n; i++)
            log("    %s %s -> %08x", mem.str(mem.r32(tab + 12 * i)), mem.str(mem.r32(tab + 12 * i + 4)), mem.r32(tab + 12 * i + 8));
        a.ret(0);
    };
    if (is("GetJavaVM")) return [](Cpu&, Args& a) { a.u(); u32 p = a.u(); mem.w32(p, g_jni.vm); a.ret(0); };
    std::string n = slot >= 0 ? "" : "";
    for (const char* k : {"CallStaticObjectMethod", "CallStaticVoidMethod", "CallStaticIntMethod", "CallStaticBooleanMethod",
                          "CallStaticFloatMethod", "CallObjectMethod", "CallVoidMethod", "CallIntMethod", "CallBooleanMethod",
                          "CallStaticObjectMethodV", "CallStaticVoidMethodV", "CallStaticIntMethodV", "CallStaticBooleanMethodV",
                          "CallObjectMethodV", "CallVoidMethodV", "CallIntMethodV", "CallBooleanMethodV",
                          "CallStaticLongMethod", "CallStaticDoubleMethod"})
        if (is(k)) return call_logger(k);
    return {};
}

static std::vector<u8> read_file(const char* p) {
    std::ifstream f(p, std::ios::binary); return std::vector<u8>((std::istreambuf_iterator<char>(f)), {});
}

#ifdef PHRT_RENDER
bool egl_init(int w, int h);
void egl_dump(const std::string& path);
#endif

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s libgame.so game.apk\n", argv[0]); return 1; }
    auto t0 = std::chrono::steady_clock::now();
    logsink_init(nullptr);
    init_runtime();
    register_libc(); register_pthread(); register_misc(); register_gl();
    build_guest_jni(&g_fj);
    log("HLE functions registered: %zu", reg.fns.size());

    auto so = read_file(argv[1]);
    if (!load_elf(so, g_game)) return 2;
    for (auto& m : g_game.missing_imports) log("  missing import: %s", m.c_str());
    apply_game_patches(g_game);

    Cpu main_cpu; main_cpu.make_current();
    log("running %zu static constructors...", g_game.init_array.size());
    for (u32 fn : g_game.init_array) main_cpu.call(fn, {});
    log("static constructors done");

    u32 onload = g_game.sym("JNI_OnLoad");
    u32 ver = u32(main_cpu.call(onload, {g_jni.vm, 0}));
    log("JNI_OnLoad returned %08x", ver);

    // Drive the same natives Cocos2dxActivity calls on startup.
    auto nat = [&](const char* name, std::vector<u32> args) {
        u32 fn = g_game.sym(name);
        if (!fn) { log("native %s not exported", name); return; }
        log("-> %s", name);
        args.insert(args.begin(), {g_jni.env, 0x2000 /*jclass/jobject*/});
        main_cpu.call(fn, args);
        log("<- %s", name);
    };
    nat("Java_org_cocos2dx_lib_Cocos2dxHelper_nativeSetApkPath", {g_fj.jstr(argv[2])});
#ifdef PHRT_RENDER
    // --render W H FRAMES OUTPREFIX [shot:F] [tap:F:X:Y] ...
    if (argc > 7 && std::string(argv[3]) == "--render") {
        int W = atoi(argv[4]), H = atoi(argv[5]), N = atoi(argv[6]); std::string out = argv[7];
        if (!egl_init(W, H)) return 3;
        std::map<int, std::pair<int, int>> taps; std::set<int> shots;
        for (int i = 8; i < argc; i++) {
            std::string a = argv[i];
            if (a.rfind("shot:", 0) == 0) shots.insert(atoi(a.c_str() + 5));
            else if (a.rfind("tap:", 0) == 0) { int f, x, y; sscanf(a.c_str(), "tap:%d:%d:%d", &f, &x, &y); taps[f] = {x, y}; shots.insert(f - 1); }
        }
        shots.insert(N - 1);
        nat("Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeInit", {u32(W), u32(H)});
        u32 render = g_game.sym("Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeRender");
        u32 tb = g_game.sym("Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeTouchesBegin");
        u32 te = g_game.sym("Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeTouchesEnd");
        auto fb = [](float f) { u32 x; memcpy(&x, &f, 4); return x; };
        std::pair<int, int> pending{-1, -1}; int release_at = -1;
        for (int f = 0; f < N; f++) {
            if (taps.count(f)) { auto [x, y] = taps[f]; main_cpu.call(tb, {g_jni.env, 0x2000, 0, fb(float(x)), fb(float(y))}); pending = {x, y}; release_at = f + 3; log("tap (%d,%d) at frame %d", x, y, f); }
            if (f == release_at) main_cpu.call(te, {g_jni.env, 0x2000, 0, fb(float(pending.first)), fb(float(pending.second))});
            { auto t0 = std::chrono::steady_clock::now(); main_cpu.call(render, {g_jni.env, 0x2000}); auto el = std::chrono::steady_clock::now() - t0; if (el < std::chrono::microseconds(16667)) usleep(useconds_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::microseconds(16667) - el).count())); }
            if (shots.count(f)) { char b[64]; snprintf(b, sizeof b, "_%04d.ppm", f); egl_dump(out + b); log("shot %s%s", out.c_str(), b); }
        }
        // report the engine's geometry
        float fw, fh;
        u32 sz = mem.malloc(16);
        main_cpu.call(g_game.sym("_ZN7cocos2d10CCDirector10getWinSizeEv"), {sz, u32(main_cpu.call(g_game.sym("_ZN7cocos2d10CCDirector14sharedDirectorEv"), {}))});
        memcpy(&fw, mem.h(sz), 4); memcpy(&fh, mem.h(sz + 4), 4);
        log("engine winSize = %.0f x %.0f", fw, fh);
        return 0;
    }
#endif
    if (argc > 3 && std::string(argv[3]) == "--boot") {
        nat("Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeInit", {1280, 720});
        for (int i = 0; i < 120; i++) nat(i == 0 ? "Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeRender" : "Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeRender", {});
    }
    if (argc > 3 && std::string(argv[3]) == "--crash") {
        log("deliberately crashing inside guest code (test)");
        main_cpu.call(g_game.sym("_ZN7cocos2d14CCTextureCache8addImageEPKc"), {0, 0});
    }
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    log("host test finished OK in %.2fs", secs);
    return 0;
}
