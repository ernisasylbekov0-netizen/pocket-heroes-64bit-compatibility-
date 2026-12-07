// phrt - Pocket Heroes ARM32-on-ARM64 runtime
// Core declarations: guest memory, CPU (dynarmic) wrapper, HLE registry.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <functional>
#include <unordered_map>
#include <mutex>
#include <array>
#include <memory>

namespace dynarmic_fwd {}
namespace Dynarmic { namespace A32 { class Jit; } }

namespace rt {

using u8 = uint8_t; using u16 = uint16_t; using u32 = uint32_t; using u64 = uint64_t;
using s8 = int8_t; using s16 = int16_t; using s32 = int32_t; using s64 = int64_t;

void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
[[noreturn]] void fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// ---------------------------------------------------------------- memory
// The whole 32-bit guest address space is one contiguous 4 GiB host
// reservation, so guest address g lives at host address base + g.
namespace layout {
constexpr u32 DATA_BASE  = 0x0E000000;  // HLE-owned static data (__sF, ctype tables, JNI tables)
constexpr u32 DATA_SIZE  = 0x00800000;
constexpr u32 THUNK_BASE = 0x0F000000;  // svc stubs for imported functions
constexpr u32 THUNK_SIZE = 0x00100000;
constexpr u32 LIB_BASE   = 0x10000000;  // libgame.so
constexpr u32 HEAP_BASE  = 0x20000000;  // dlmalloc mspace
constexpr u32 HEAP_SIZE  = 0xC0000000;  // 3 GiB of reserve, committed lazily by the OS
constexpr u32 KUSER_PAGE = 0xFFFF0000;  // ARM Linux kuser helpers
}

struct Mem {
    u8* base = nullptr;
    std::array<u8*, (1u << 20)>* page_table = nullptr;  // dynarmic page table
    void init();
    void map(u32 addr, u32 size);                         // commit RW and publish to page table
    template <class T = u8> T* h(u32 g) const { return reinterpret_cast<T*>(base + g); }
    u32 g(const void* host) const { return u32(reinterpret_cast<const u8*>(host) - base); }
    bool is_guest(const void* host) const {
        auto p = reinterpret_cast<const u8*>(host); return p >= base && p < base + 0x100000000ull;
    }
    u32 r32(u32 a) const { u32 v; memcpy(&v, base + a, 4); return v; }
    void w32(u32 a, u32 v) const { memcpy(base + a, &v, 4); }
    const char* str(u32 a) const { return a ? reinterpret_cast<const char*>(base + a) : nullptr; }

    // guest heap
    u32 malloc(u32 n);
    u32 calloc(u32 n, u32 sz);
    u32 realloc(u32 p, u32 n);
    u32 memalign(u32 al, u32 n);
    void free(u32 p);
    u32 strdup(const char* s);

    // bump allocator for permanent HLE data in DATA area
    u32 data_alloc(u32 n, u32 align = 8);
    u32 data_top = layout::DATA_BASE;
};
extern Mem mem;

// ---------------------------------------------------------------- CPU
// One Cpu per guest thread.  HLE functions are reached via "svc #id" thunks.
struct Cpu;
struct Args;   // argument reader, see below

// An HLE function reads its arguments from Args and writes results with
// Args::ret*(). "Deferred" functions run outside dynarmic's Run() loop, so they
// may re-enter guest code (callbacks) or change PC/SP (longjmp).
using HleFn = std::function<void(Cpu&, Args&)>;
struct Hle { std::string name; HleFn fn; bool deferred = false; };

struct Cpu {
    Cpu();
    ~Cpu();
    std::unique_ptr<Dynarmic::A32::Jit> jit;
    struct Callbacks* cb = nullptr;
    u32& r(int i);
    u32 cpsr() const;
    void set_cpsr(u32);
    // Call a guest function (thumb bit honoured) with up to N word args.
    // Extra args beyond 4 are pushed to the stack. Returns r0 (r1 in hi word).
    u64 call(u32 fn, std::initializer_list<u32> args);
    u64 call(u32 fn, const std::vector<u32>& args);
    u32 stack_base = 0, stack_size = 0;
    u32 tls = 0;              // guest TLS block (bionic slots)
    u32 errno_addr = 0;
    int pending_hle = -1;     // deferred HLE id requested by svc
    int depth = 0;
    void run_until_return();
    static Cpu* current();
    void make_current();
};

// HLE registry
struct Registry {
    std::vector<Hle> fns;
    std::unordered_map<std::string, u32> by_name;    // name -> thunk guest addr
    std::unordered_map<std::string, u32> data_syms;  // name -> guest data addr
    u32 add(const std::string& name, HleFn fn, bool deferred = false);
    u32 thunk_for(const std::string& name);          // 0 if unknown
    u32 thunk_top = layout::THUNK_BASE;
};
extern Registry reg;

// svc numbers above this are reserved
constexpr u32 SVC_RETURN = 0xFFFFFF;  // return-to-host trampoline
constexpr u32 SVC_KCMPXCHG = 0xFFFFF0;
constexpr u32 SVC_KGETTLS = 0xFFFFF1;
constexpr u32 SVC_KCMPXCHG64 = 0xFFFFF2;
extern u32 g_return_addr;  // guest address of the return trampoline

// ---------------------------------------------------------------- args
// AAPCS (soft-float) argument reader.  Works for normal calls (r0-r3 then
// stack) and for va_list (pointer into memory).
struct Args {
    Cpu* cpu = nullptr;
    int reg = 0;          // next core register
    u32 sp = 0;           // next stack slot
    bool va_mode = false; // reading from a va_list pointer
    u32 ap = 0;
    static Args from_call(Cpu& c);
    static Args from_va(Cpu& c, u32 ap);
    u32 u();
    s32 i() { return s32(u()); }
    u64 u64_();
    s64 i64() { return s64(u64_()); }
    float f() { u32 v = u(); float r; memcpy(&r, &v, 4); return r; }
    double d() { u64 v = u64_(); double r; memcpy(&r, &v, 8); return r; }
    const char* s() { return mem.str(u()); }
    template <class T = void> T* p() { u32 a = u(); return a ? mem.h<T>(a) : nullptr; }
    // results
    void ret(u32 v);
    void ret64(u64 v);
    void retf(float v) { u32 x; memcpy(&x, &v, 4); ret(x); }
    void retd(double v) { u64 x; memcpy(&x, &v, 8); ret64(x); }
};

// ---------------------------------------------------------------- loader
struct Module {
    u32 base = 0, size = 0;
    u32 exidx = 0, exidx_count = 0;
    std::vector<u32> init_array;
    std::unordered_map<std::string, u32> exports;  // name -> guest address (thumb bit kept)
    u32 sym(const std::string& n) const { auto it = exports.find(n); return it == exports.end() ? 0 : it->second; }
    std::vector<std::string> missing_imports;
};
bool load_elf(const std::vector<u8>& file, Module& out);
// Redirect a guest function's entry point to an HLE implementation.
void override_guest(u32 entry, const std::string& name, HleFn fn, bool deferred = false);
void apply_game_patches(Module& m);   // patches.cpp
std::string symbolize(u32 guest_addr);  // "lib+0x1234 Class::method()+0x10"

// ---------------------------------------------------------------- setup
void init_runtime();           // memory, kuser page, return trampoline
void register_libc();          // hle_libc.cpp
void register_pthread();       // hle_pthread.cpp
void register_gl();            // hle_gl.cpp
void register_misc();          // hle_misc.cpp (android log, dl*, sockets offline)
extern Module g_game;

std::string guest_format(Cpu& c, const char* fmt, Args& a);  // printf engine

int* host_errno_slot();
void set_guest_errno(int e);
}  // namespace rt
