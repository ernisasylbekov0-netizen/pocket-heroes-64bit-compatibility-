// Host JNI bridge implementation.
#include "jni_host.h"
#include <map>
#include <atomic>

namespace rt {
JavaVM* g_vm = nullptr;
static thread_local JNIEnv* t_env = nullptr;
static thread_local bool t_attached_by_us = false;

JNIEnv* host_env() {
    if (t_env) return t_env;
    JNIEnv* e = nullptr;
    if (g_vm->GetEnv(reinterpret_cast<void**>(&e), JNI_VERSION_1_6) != JNI_OK) {
#ifdef __ANDROID__
        g_vm->AttachCurrentThread(&e, nullptr);
#else
        g_vm->AttachCurrentThread(reinterpret_cast<void**>(&e), nullptr);
#endif
        t_attached_by_us = true;
    }
    t_env = e;
    return e;
}

// ------------------------------------------------------------ handle table
enum : u8 { R_FREE = 0, R_LOCAL = 1, R_GLOBAL = 2, R_WEAK = 3 };
struct Ref { jobject obj; u8 kind; };
constexpr u32 MAX_REFS = 1u << 18;
static Ref* g_refs = new Ref[MAX_REFS]();
static std::mutex g_ref_mu;
static std::vector<u32> g_ref_free;
static u32 g_ref_top = 1;  // slot 0 unused so handle 0 == null
static thread_local std::vector<std::vector<u32>> t_frames;

static u32 slot_to_h(u32 s) { return 0x40000000u | (s << 2); }
static u32 h_to_slot(u32 h) { return (h & 0x3FFFFFFFu) >> 2; }

static u32 alloc_ref(jobject o, u8 kind) {
    u32 s;
    {
        std::lock_guard<std::mutex> l(g_ref_mu);
        if (!g_ref_free.empty()) { s = g_ref_free.back(); g_ref_free.pop_back(); }
        else { s = g_ref_top++; if (s >= MAX_REFS) fatal("JNI handle table exhausted"); }
        g_refs[s] = {o, kind};
    }
    if (kind == R_LOCAL && !t_frames.empty()) t_frames.back().push_back(s);
    return slot_to_h(s);
}
static void free_slot(u32 s) {
    std::lock_guard<std::mutex> l(g_ref_mu);
    if (g_refs[s].kind == R_FREE) return;
    g_refs[s] = {nullptr, R_FREE};
    g_ref_free.push_back(s);
}
u32 to_guest(jobject o, bool global) {
    if (!o) return 0;
    return alloc_ref(o, global ? R_GLOBAL : R_LOCAL);
}
jobject to_host(u32 h) {
    if (!h) return nullptr;
    u32 s = h_to_slot(h);
    if ((h & 0xC0000003u) != 0x40000000u || s >= MAX_REFS || g_refs[s].kind == R_FREE) {
        log("warning: bad JNI handle %08x from guest", h); return nullptr;
    }
    return g_refs[s].obj;
}
static u8 kind_of(u32 h) { u32 s = h_to_slot(h); return (h && s < MAX_REFS) ? g_refs[s].kind : R_FREE; }

// ------------------------------------------------------------ native scope
Cpu* thread_cpu() {
    static thread_local std::unique_ptr<Cpu> cpu;
    if (!cpu) { cpu = std::make_unique<Cpu>(); }
    cpu->make_current();
    return cpu.get();
}
NativeScope::NativeScope(JNIEnv* e) {
    t_env = e;
    t_frames.emplace_back();
    cpu = thread_cpu();
}
NativeScope::~NativeScope() {
    for (u32 s : t_frames.back()) free_slot(s);
    t_frames.pop_back();
}
jobject NativeScope::ret_obj(u32 h) {
    jobject o = to_host(h);
    if (!o) return nullptr;
    // locals belong to this JVM frame already; globals need a fresh local to return
    return kind_of(h) == R_LOCAL ? o : host_env()->NewLocalRef(o);
}

// ------------------------------------------------------------ method / field ids
struct MInfo { jmethodID id; char ret; std::string args; };
struct FInfo { jfieldID id; char type; };
static std::mutex g_id_mu;
static std::vector<MInfo> g_methods(1);
static std::vector<FInfo> g_fields(1);
static std::map<jmethodID, u32> g_mid_index;
static std::map<jfieldID, u32> g_fid_index;

static char type_char(const char*& p) {
    char c = *p;
    if (c == 'L') { while (*p && *p != ';') p++; if (*p) p++; return 'L'; }
    if (c == '[') { while (*p == '[') p++; if (*p == 'L') { while (*p && *p != ';') p++; } if (*p) p++; return 'L'; }
    p++; return c;
}
static u32 add_method(jmethodID id, const char* sig) {
    if (!id) return 0;
    std::lock_guard<std::mutex> l(g_id_mu);
    auto it = g_mid_index.find(id); if (it != g_mid_index.end()) return it->second;
    MInfo m{id, 'V', ""};
    const char* p = sig; if (*p == '(') p++;
    while (*p && *p != ')') m.args += type_char(p);
    if (*p == ')') { p++; m.ret = type_char(p); }
    u32 h = 0x60000000u | u32(g_methods.size());
    g_methods.push_back(m); g_mid_index[id] = h; return h;
}
static const MInfo* method(u32 h) {
    u32 i = h & 0x0FFFFFFFu; std::lock_guard<std::mutex> l(g_id_mu);
    if ((h & 0xF0000000u) != 0x60000000u || i >= g_methods.size()) { log("warning: bad jmethodID %08x", h); return nullptr; }
    return &g_methods[i];
}
static u32 add_field(jfieldID id, const char* sig) {
    if (!id) return 0;
    std::lock_guard<std::mutex> l(g_id_mu);
    auto it = g_fid_index.find(id); if (it != g_fid_index.end()) return it->second;
    const char* p = sig; char t = type_char(p);
    u32 h = 0x70000000u | u32(g_fields.size());
    g_fields.push_back({id, t}); g_fid_index[id] = h; return h;
}
static jfieldID field(u32 h) {
    u32 i = h & 0x0FFFFFFFu; std::lock_guard<std::mutex> l(g_id_mu);
    return ((h & 0xF0000000u) == 0x70000000u && i < g_fields.size()) ? g_fields[i].id : nullptr;
}

// ------------------------------------------------------------ value marshalling
enum class Src { Varargs, VaList, Array };
static jvalue read_value(char t, Args& a, Src src) {
    jvalue v{};
    switch (t) {
    case 'Z': v.z = jboolean(a.u() & 0xFF); break;
    case 'B': v.b = jbyte(a.u()); break;
    case 'C': v.c = jchar(a.u()); break;
    case 'S': v.s = jshort(a.u()); break;
    case 'I': v.i = jint(a.u()); break;
    case 'J': v.j = jlong(a.i64()); break;
    case 'F': v.f = (src == Src::Array) ? a.f() : float(a.d()); break;  // C varargs promote float->double
    case 'D': v.d = a.d(); break;
    default: v.l = to_host(a.u()); break;
    }
    return v;
}
static std::vector<jvalue> read_args(const MInfo& m, Args& a, Src src) {
    std::vector<jvalue> v(m.args.size() + 1);
    if (src == Src::Array) {
        u32 base = a.u();
        for (size_t i = 0; i < m.args.size(); i++) {
            u32 p = base + 8 * u32(i); jvalue x{};
            switch (m.args[i]) {
            case 'Z': x.z = *mem.h<u8>(p); break;
            case 'B': x.b = *mem.h<s8>(p); break;
            case 'C': x.c = *mem.h<u16>(p); break;
            case 'S': x.s = *mem.h<s16>(p); break;
            case 'I': x.i = *mem.h<s32>(p); break;
            case 'J': memcpy(&x.j, mem.h(p), 8); break;
            case 'F': memcpy(&x.f, mem.h(p), 4); break;
            case 'D': memcpy(&x.d, mem.h(p), 8); break;
            default: x.l = to_host(mem.r32(p)); break;
            }
            v[i] = x;
        }
        return v;
    }
    Args va = a;
    if (src == Src::VaList) va = Args::from_va(*a.cpu, a.u());
    for (size_t i = 0; i < m.args.size(); i++) v[i] = read_value(m.args[i], va, src);
    return v;
}
static void ret_value(Args& a, char t, jvalue v) {
    switch (t) {
    case 'V': break;
    case 'Z': a.ret(v.z); break;
    case 'B': a.ret(u32(s32(v.b))); break;
    case 'C': a.ret(v.c); break;
    case 'S': a.ret(u32(s32(v.s))); break;
    case 'I': a.ret(u32(v.i)); break;
    case 'J': a.ret64(u64(v.j)); break;
    case 'F': a.retf(v.f); break;
    case 'D': a.retd(v.d); break;
    default: a.ret(to_guest(v.l)); break;
    }
}
static char word_type(const std::string& w) {
    static const std::map<std::string, char> m = {{"Object", 'L'}, {"Boolean", 'Z'}, {"Byte", 'B'}, {"Char", 'C'},
        {"Short", 'S'}, {"Int", 'I'}, {"Long", 'J'}, {"Float", 'F'}, {"Double", 'D'}, {"Void", 'V'}};
    auto it = m.find(w); return it == m.end() ? 0 : it->second;
}
static int elem_size(char t) { switch (t) { case 'Z': case 'B': return 1; case 'C': case 'S': return 2; case 'J': case 'D': return 8; default: return 4; } }

// Call<Kind><Type>Method[V|A]
static jvalue invoke(JNIEnv* e, int kind, char t, jobject obj, jclass cls, jmethodID id, const jvalue* args) {
    jvalue r{};
#define CASE(T, F, M) case T: \
    if (kind == 0) r.F = e->Call##M##MethodA(obj, id, args); \
    else if (kind == 1) r.F = e->CallNonvirtual##M##MethodA(obj, cls, id, args); \
    else r.F = e->CallStatic##M##MethodA(cls, id, args); break;
    switch (t) {
    CASE('L', l, Object) CASE('Z', z, Boolean) CASE('B', b, Byte) CASE('C', c, Char) CASE('S', s, Short)
    CASE('I', i, Int) CASE('J', j, Long) CASE('F', f, Float) CASE('D', d, Double)
    case 'V':
        if (kind == 0) e->CallVoidMethodA(obj, id, args);
        else if (kind == 1) e->CallNonvirtualVoidMethodA(obj, cls, id, args);
        else e->CallStaticVoidMethodA(cls, id, args);
        break;
    }
#undef CASE
    return r;
}

// guest buffers handed out by Get*ArrayElements / GetStringChars etc.
struct Pinned { jobject array; char type; u32 len; };
static std::mutex g_pin_mu;
static std::map<u32, Pinned> g_pinned;

static void array_region(JNIEnv* e, bool get, char t, jarray arr, jsize start, jsize len, void* buf) {
    switch (t) {
#define R(T, J, N) case T: if (get) e->Get##N##ArrayRegion((J##Array)arr, start, len, (J*)buf); else e->Set##N##ArrayRegion((J##Array)arr, start, len, (const J*)buf); break;
    R('Z', jboolean, Boolean) R('B', jbyte, Byte) R('C', jchar, Char) R('S', jshort, Short)
    R('I', jint, Int) R('J', jlong, Long) R('F', jfloat, Float) R('D', jdouble, Double)
#undef R
    }
}
static jarray new_array(JNIEnv* e, char t, jsize n) {
    switch (t) {
    case 'Z': return e->NewBooleanArray(n); case 'B': return e->NewByteArray(n); case 'C': return e->NewCharArray(n);
    case 'S': return e->NewShortArray(n); case 'I': return e->NewIntArray(n); case 'J': return e->NewLongArray(n);
    case 'F': return e->NewFloatArray(n); case 'D': return e->NewDoubleArray(n);
    }
    return nullptr;
}
static char array_type(JNIEnv* e, jobject arr) {
    static const char* names[] = {"[B", "[I", "[F", "[S", "[C", "[J", "[D", "[Z"};
    static const char types[] = {'B', 'I', 'F', 'S', 'C', 'J', 'D', 'Z'};
    for (int i = 0; i < 8; i++) {
        jclass c = e->FindClass(names[i]);
        bool is = c && e->IsInstanceOf(arr, c);
        if (c) e->DeleteLocalRef(c);
        if (is) return types[i];
    }
    return 'B';
}

struct HostBackend : JniBackend {
    void attach_thread() override { host_env(); }
    void detach_thread() override {
        if (t_attached_by_us) { g_vm->DetachCurrentThread(); t_env = nullptr; t_attached_by_us = false; }
    }
    bool env_deferred(int slot) override {
        std::string n = jni_slot_name(slot);
        // anything that can run Java code (and so re-enter native code) leaves the JIT first
        return n.rfind("Call", 0) == 0 || n.rfind("NewObject", 0) == 0 || n == "AllocObject" || n == "FindClass" ||
               n.find("MethodID") != std::string::npos || n.find("FieldID") != std::string::npos ||
               n.rfind("GetStatic", 0) == 0 || n.rfind("SetStatic", 0) == 0 || n.rfind("Throw", 0) == 0;
    }
    HleFn env_fn(int slot) override;
};

HleFn HostBackend::env_fn(int slot) {
    const std::string n = jni_slot_name(slot);
    auto E = [] { return host_env(); };

    // ---- Call* family
    if (n.rfind("Call", 0) == 0 && n.find("Method") != std::string::npos) {
        int kind = n.find("Static") != std::string::npos ? 2 : n.find("Nonvirtual") != std::string::npos ? 1 : 0;
        std::string rest = n.substr(4);
        if (kind == 2) rest = rest.substr(6); else if (kind == 1) rest = rest.substr(10);
        std::string tw = rest.substr(0, rest.find("Method"));
        char t = word_type(tw);
        char suffix = n.back();
        Src src = suffix == 'V' ? Src::VaList : suffix == 'A' ? Src::Array : Src::Varargs;
        return [kind, t, src](Cpu&, Args& a) {
            a.u();  // env
            jobject obj = nullptr; jclass cls = nullptr;
            if (kind == 0) obj = to_host(a.u());
            else if (kind == 1) { obj = to_host(a.u()); cls = (jclass)to_host(a.u()); }
            else cls = (jclass)to_host(a.u());
            const MInfo* m = method(a.u());
            if (!m) { a.ret64(0); return; }
            auto args = read_args(*m, a, src);
            ret_value(a, t, invoke(host_env(), kind, t, obj, cls, m->id, args.data()));
        };
    }
    if (n == "NewObject" || n == "NewObjectV" || n == "NewObjectA") {
        Src src = n == "NewObjectV" ? Src::VaList : n == "NewObjectA" ? Src::Array : Src::Varargs;
        return [src](Cpu&, Args& a) {
            a.u(); jclass cls = (jclass)to_host(a.u()); const MInfo* m = method(a.u());
            if (!m) { a.ret(0); return; }
            auto args = read_args(*m, a, src);
            a.ret(to_guest(host_env()->NewObjectA(cls, m->id, args.data())));
        };
    }
    // ---- fields
    auto field_op = [&](bool is_static, bool set) -> HleFn {
        std::string w = n.substr(3 + (is_static ? 6 : 0)); w = w.substr(0, w.size() - 5);
        char t = word_type(w);
        return [is_static, set, t](Cpu&, Args& a) {
            a.u(); jobject o = to_host(a.u()); jfieldID f = field(a.u()); JNIEnv* e = host_env();
            jclass c = (jclass)o;
            if (!f) { a.ret64(0); return; }
            if (!set) {
                jvalue v{};
                switch (t) {
#define G(T, F, N) case T: v.F = is_static ? e->GetStatic##N##Field(c, f) : e->Get##N##Field(o, f); break;
                G('L', l, Object) G('Z', z, Boolean) G('B', b, Byte) G('C', c, Char) G('S', s, Short)
                G('I', i, Int) G('J', j, Long) G('F', f, Float) G('D', d, Double)
#undef G
                }
                ret_value(a, t, v);
            } else {
                jvalue v{};
                switch (t) {
                case 'J': v.j = a.i64(); break; case 'D': v.d = a.d(); break; case 'F': v.f = a.f(); break;
                case 'L': v.l = to_host(a.u()); break; default: v.i = a.i(); break;
                }
                switch (t) {
#define S(T, F, N, J) case T: if (is_static) e->SetStatic##N##Field(c, f, (J)v.F); else e->Set##N##Field(o, f, (J)v.F); break;
                S('L', l, Object, jobject) S('Z', i, Boolean, jboolean) S('B', i, Byte, jbyte) S('C', i, Char, jchar)
                S('S', i, Short, jshort) S('I', i, Int, jint) S('J', j, Long, jlong) S('F', f, Float, jfloat) S('D', d, Double, jdouble)
#undef S
                }
            }
        };
    };
    if (n.rfind("GetStatic", 0) == 0 && n.size() > 14 && n.compare(n.size() - 5, 5, "Field") == 0 && n != "GetStaticFieldID") return field_op(true, false);
    if (n.rfind("SetStatic", 0) == 0 && n.compare(n.size() - 5, 5, "Field") == 0) return field_op(true, true);
    if (n.rfind("Get", 0) == 0 && n.compare(n.size() - 5, 5, "Field") == 0 && n != "GetFieldID" && n.rfind("GetStatic", 0) != 0) return field_op(false, false);
    if (n.rfind("Set", 0) == 0 && n.compare(n.size() - 5, 5, "Field") == 0 && n.rfind("SetStatic", 0) != 0) return field_op(false, true);

    // ---- primitive arrays
    auto ptype = [&](const std::string& pre, const std::string& post) -> char {
        if (n.rfind(pre, 0) != 0 || n.size() < pre.size() + post.size() || n.compare(n.size() - post.size(), post.size(), post) != 0) return 0;
        return word_type(n.substr(pre.size(), n.size() - pre.size() - post.size()));
    };
    if (char t = ptype("New", "Array"); t && t != 'L') return [t](Cpu&, Args& a) { a.u(); a.ret(to_guest(new_array(host_env(), t, a.i()))); };
    if (char t = ptype("Get", "ArrayRegion")) return [t](Cpu&, Args& a) {
        a.u(); jarray arr = (jarray)to_host(a.u()); jsize st = a.i(); jsize len = a.i(); u32 buf = a.u();
        array_region(host_env(), true, t, arr, st, len, mem.h(buf));
    };
    if (char t = ptype("Set", "ArrayRegion")) return [t](Cpu&, Args& a) {
        a.u(); jarray arr = (jarray)to_host(a.u()); jsize st = a.i(); jsize len = a.i(); u32 buf = a.u();
        array_region(host_env(), false, t, arr, st, len, mem.h(buf));
    };
    if (char t = ptype("Get", "ArrayElements"); t && n != "GetObjectArrayElement") return [t](Cpu&, Args& a) {
        a.u(); jobject arr = to_host(a.u()); u32 iscopy = a.u(); JNIEnv* e = host_env();
        jsize len = e->GetArrayLength((jarray)arr);
        u32 buf = mem.malloc(u32(len) * elem_size(t) + 8);
        array_region(e, true, t, (jarray)arr, 0, len, mem.h(buf));
        if (iscopy) *mem.h<u8>(iscopy) = 1;
        { std::lock_guard<std::mutex> l(g_pin_mu); g_pinned[buf] = {e->NewGlobalRef(arr), t, u32(len)}; }
        a.ret(buf);
    };
    if (char t = ptype("Release", "ArrayElements")) { (void)t; return [](Cpu&, Args& a) {
        a.u(); a.u(); u32 buf = a.u(); int mode = a.i(); JNIEnv* e = host_env();
        Pinned p; { std::lock_guard<std::mutex> l(g_pin_mu); auto it = g_pinned.find(buf); if (it == g_pinned.end()) return; p = it->second; if (mode != 1) g_pinned.erase(it); }
        if (mode != 2 /*JNI_ABORT*/) array_region(e, false, p.type, (jarray)p.array, 0, jsize(p.len), mem.h(buf));
        if (mode != 1 /*JNI_COMMIT*/) { e->DeleteGlobalRef(p.array); mem.free(buf); }
    }; }
    if (n == "GetPrimitiveArrayCritical") return [](Cpu&, Args& a) {
        a.u(); jobject arr = to_host(a.u()); u32 iscopy = a.u(); JNIEnv* e = host_env();
        char t = array_type(e, arr); jsize len = e->GetArrayLength((jarray)arr);
        u32 buf = mem.malloc(u32(len) * elem_size(t) + 8);
        array_region(e, true, t, (jarray)arr, 0, len, mem.h(buf));
        if (iscopy) *mem.h<u8>(iscopy) = 1;
        { std::lock_guard<std::mutex> l(g_pin_mu); g_pinned[buf] = {e->NewGlobalRef(arr), t, u32(len)}; }
        a.ret(buf);
    };
    if (n == "ReleasePrimitiveArrayCritical") return [](Cpu&, Args& a) {
        a.u(); a.u(); u32 buf = a.u(); int mode = a.i(); JNIEnv* e = host_env();
        Pinned p; { std::lock_guard<std::mutex> l(g_pin_mu); auto it = g_pinned.find(buf); if (it == g_pinned.end()) return; p = it->second; if (mode != 1) g_pinned.erase(it); }
        if (mode != 2) array_region(e, false, p.type, (jarray)p.array, 0, jsize(p.len), mem.h(buf));
        if (mode != 1) { e->DeleteGlobalRef(p.array); mem.free(buf); }
    };
    if (n == "GetArrayLength") return [](Cpu&, Args& a) { a.u(); a.ret(u32(host_env()->GetArrayLength((jarray)to_host(a.u())))); };
    if (n == "NewObjectArray") return [](Cpu&, Args& a) {
        a.u(); jsize len = a.i(); jclass c = (jclass)to_host(a.u()); jobject init = to_host(a.u());
        a.ret(to_guest(host_env()->NewObjectArray(len, c, init)));
    };
    if (n == "GetObjectArrayElement") return [](Cpu&, Args& a) { a.u(); jobjectArray arr = (jobjectArray)to_host(a.u()); jsize i = a.i(); a.ret(to_guest(host_env()->GetObjectArrayElement(arr, i))); };
    if (n == "SetObjectArrayElement") return [](Cpu&, Args& a) { a.u(); jobjectArray arr = (jobjectArray)to_host(a.u()); jsize i = a.i(); jobject v = to_host(a.u()); host_env()->SetObjectArrayElement(arr, i, v); };

    // ---- strings
    if (n == "NewStringUTF") return [](Cpu&, Args& a) { a.u(); const char* s = a.s(); a.ret(s ? to_guest(host_env()->NewStringUTF(s)) : 0); };
    if (n == "NewString") return [](Cpu&, Args& a) { a.u(); u32 p = a.u(); jsize len = a.i(); a.ret(to_guest(host_env()->NewString(mem.h<jchar>(p), len))); };
    if (n == "GetStringUTFLength") return [](Cpu&, Args& a) { a.u(); a.ret(u32(host_env()->GetStringUTFLength((jstring)to_host(a.u())))); };
    if (n == "GetStringLength") return [](Cpu&, Args& a) { a.u(); a.ret(u32(host_env()->GetStringLength((jstring)to_host(a.u())))); };
    if (n == "GetStringUTFChars") return [](Cpu&, Args& a) {
        a.u(); jstring s = (jstring)to_host(a.u()); u32 iscopy = a.u(); JNIEnv* e = host_env();
        if (!s) { a.ret(0); return; }
        const char* c = e->GetStringUTFChars(s, nullptr);
        u32 g = mem.strdup(c ? c : ""); if (c) e->ReleaseStringUTFChars(s, c);
        if (iscopy) *mem.h<u8>(iscopy) = 1;
        a.ret(g);
    };
    if (n == "ReleaseStringUTFChars" || n == "ReleaseStringChars" || n == "ReleaseStringCritical")
        return [](Cpu&, Args& a) { a.u(); a.u(); mem.free(a.u()); };
    if (n == "GetStringChars" || n == "GetStringCritical") return [](Cpu&, Args& a) {
        a.u(); jstring s = (jstring)to_host(a.u()); u32 iscopy = a.u(); JNIEnv* e = host_env();
        jsize len = e->GetStringLength(s);
        u32 g = mem.malloc(u32(len) * 2 + 2);
        e->GetStringRegion(s, 0, len, mem.h<jchar>(g)); mem.h<jchar>(g)[len] = 0;
        if (iscopy) *mem.h<u8>(iscopy) = 1;
        a.ret(g);
    };
    if (n == "GetStringRegion") return [](Cpu&, Args& a) { a.u(); jstring s = (jstring)to_host(a.u()); jsize st = a.i(); jsize len = a.i(); u32 b = a.u(); host_env()->GetStringRegion(s, st, len, mem.h<jchar>(b)); };
    if (n == "GetStringUTFRegion") return [](Cpu&, Args& a) { a.u(); jstring s = (jstring)to_host(a.u()); jsize st = a.i(); jsize len = a.i(); u32 b = a.u(); host_env()->GetStringUTFRegion(s, st, len, mem.h<char>(b)); };

    // ---- classes, ids
    if (n == "GetVersion") return [](Cpu&, Args& a) { a.ret(JNI_VERSION_1_6); };
    if (n == "FindClass") return [](Cpu&, Args& a) {
        a.u(); const char* name = a.s(); a.ret(to_guest(host_env()->FindClass(name)));
    };
    if (n == "GetMethodID" || n == "GetStaticMethodID") {
        bool st = n == "GetStaticMethodID";
        return [st](Cpu&, Args& a) {
            a.u(); jclass c = (jclass)to_host(a.u()); const char* name = a.s(); const char* sig = a.s(); JNIEnv* e = host_env();
            jmethodID id = st ? e->GetStaticMethodID(c, name, sig) : e->GetMethodID(c, name, sig);
            a.ret(add_method(id, sig));
        };
    }
    if (n == "GetFieldID" || n == "GetStaticFieldID") {
        bool st = n == "GetStaticFieldID";
        return [st](Cpu&, Args& a) {
            a.u(); jclass c = (jclass)to_host(a.u()); const char* name = a.s(); const char* sig = a.s(); JNIEnv* e = host_env();
            jfieldID id = st ? e->GetStaticFieldID(c, name, sig) : e->GetFieldID(c, name, sig);
            a.ret(add_field(id, sig));
        };
    }
    if (n == "GetObjectClass") return [](Cpu&, Args& a) { a.u(); a.ret(to_guest(host_env()->GetObjectClass(to_host(a.u())))); };
    if (n == "GetSuperclass") return [](Cpu&, Args& a) { a.u(); a.ret(to_guest(host_env()->GetSuperclass((jclass)to_host(a.u())))); };
    if (n == "IsAssignableFrom") return [](Cpu&, Args& a) { a.u(); jclass x = (jclass)to_host(a.u()); jclass y = (jclass)to_host(a.u()); a.ret(host_env()->IsAssignableFrom(x, y)); };
    if (n == "IsInstanceOf") return [](Cpu&, Args& a) { a.u(); jobject o = to_host(a.u()); jclass c = (jclass)to_host(a.u()); a.ret(host_env()->IsInstanceOf(o, c)); };
    if (n == "IsSameObject") return [](Cpu&, Args& a) { a.u(); jobject x = to_host(a.u()); jobject y = to_host(a.u()); a.ret(host_env()->IsSameObject(x, y)); };
    if (n == "AllocObject") return [](Cpu&, Args& a) { a.u(); a.ret(to_guest(host_env()->AllocObject((jclass)to_host(a.u())))); };

    // ---- references
    if (n == "NewGlobalRef") return [](Cpu&, Args& a) { a.u(); jobject o = to_host(a.u()); a.ret(o ? to_guest(host_env()->NewGlobalRef(o), true) : 0); };
    if (n == "NewWeakGlobalRef") return [](Cpu&, Args& a) { a.u(); jobject o = to_host(a.u()); a.ret(o ? alloc_ref(host_env()->NewWeakGlobalRef(o), R_WEAK) : 0); };
    if (n == "NewLocalRef") return [](Cpu&, Args& a) { a.u(); jobject o = to_host(a.u()); a.ret(o ? to_guest(host_env()->NewLocalRef(o)) : 0); };
    if (n == "DeleteGlobalRef" || n == "DeleteWeakGlobalRef" || n == "DeleteLocalRef") {
        u8 want = n == "DeleteGlobalRef" ? R_GLOBAL : n == "DeleteWeakGlobalRef" ? R_WEAK : R_LOCAL;
        return [want](Cpu&, Args& a) {
            a.u(); u32 h = a.u(); if (!h) return;
            u8 k = kind_of(h); if (k != want) return;  // tolerate mismatched deletes
            jobject o = to_host(h); JNIEnv* e = host_env();
            if (k == R_GLOBAL) e->DeleteGlobalRef(o); else if (k == R_WEAK) e->DeleteWeakGlobalRef(o); else e->DeleteLocalRef(o);
            free_slot(h_to_slot(h));
        };
    }
    if (n == "EnsureLocalCapacity") return [](Cpu&, Args& a) { a.u(); a.ret(u32(host_env()->EnsureLocalCapacity(a.i()))); };
    if (n == "PushLocalFrame") return [](Cpu&, Args& a) { a.u(); jint r = host_env()->PushLocalFrame(a.i()); t_frames.emplace_back(); a.ret(u32(r)); };
    if (n == "PopLocalFrame") return [](Cpu&, Args& a) {
        a.u(); jobject res = to_host(a.u());
        if (!t_frames.empty()) { for (u32 s : t_frames.back()) free_slot(s); t_frames.pop_back(); }
        a.ret(to_guest(host_env()->PopLocalFrame(res)));
    };
    if (n == "GetObjectRefType") return [](Cpu&, Args& a) { a.u(); a.ret(u32(host_env()->GetObjectRefType(to_host(a.u())))); };

    // ---- exceptions
    if (n == "ExceptionCheck") return [](Cpu&, Args& a) { a.ret(host_env()->ExceptionCheck()); };
    if (n == "ExceptionOccurred") return [](Cpu&, Args& a) { a.ret(to_guest(host_env()->ExceptionOccurred())); };
    if (n == "ExceptionClear") return [](Cpu&, Args&) { host_env()->ExceptionClear(); };
    if (n == "ExceptionDescribe") return [](Cpu&, Args&) { host_env()->ExceptionDescribe(); };
    if (n == "Throw") return [](Cpu&, Args& a) { a.u(); a.ret(u32(host_env()->Throw((jthrowable)to_host(a.u())))); };
    if (n == "ThrowNew") return [](Cpu&, Args& a) { a.u(); jclass c = (jclass)to_host(a.u()); const char* m = a.s(); a.ret(u32(host_env()->ThrowNew(c, m))); };
    if (n == "FatalError") return [](Cpu&, Args& a) { a.u(); fatal("guest JNI FatalError: %s", a.s()); };

    // ---- misc
    if (n == "GetJavaVM") return [](Cpu&, Args& a) { a.u(); u32 p = a.u(); mem.w32(p, g_jni.vm); a.ret(0); };
    if (n == "MonitorEnter") return [](Cpu&, Args& a) { a.u(); a.ret(u32(host_env()->MonitorEnter(to_host(a.u())))); };
    if (n == "MonitorExit") return [](Cpu&, Args& a) { a.u(); a.ret(u32(host_env()->MonitorExit(to_host(a.u())))); };
    if (n == "NewDirectByteBuffer") return [](Cpu&, Args& a) { a.u(); u32 p = a.u(); s64 cap = a.i64(); a.ret(to_guest(host_env()->NewDirectByteBuffer(mem.h(p), cap))); };
    if (n == "GetDirectBufferAddress") return [](Cpu&, Args& a) { a.u(); void* p = host_env()->GetDirectBufferAddress(to_host(a.u())); a.ret(p && mem.is_guest(p) ? mem.g(p) : 0); };
    if (n == "GetDirectBufferCapacity") return [](Cpu&, Args& a) { a.u(); a.ret64(u64(host_env()->GetDirectBufferCapacity(to_host(a.u())))); };
    if (n == "RegisterNatives") return [](Cpu&, Args& a) { a.u(); a.u(); u32 tab = a.u(); int k = a.i(); log("guest RegisterNatives (%d methods, first %s) not supported", k, k > 0 ? mem.str(mem.r32(tab)) : ""); a.ret(0); };
    if (n == "UnregisterNatives") return [](Cpu&, Args& a) { a.ret(0); };
    return {};  // falls back to the logging stub
}

JniBackend* host_jni_backend() { static HostBackend b; return &b; }
}  // namespace rt
