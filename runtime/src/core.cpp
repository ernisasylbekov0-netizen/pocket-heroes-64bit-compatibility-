// phrt core: guest memory, dynarmic CPU wrapper, svc dispatch, kuser helpers.
#include "rt.h"
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>
#include <dynarmic/interface/A32/coprocessor.h>
#include <sys/mman.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include "logsink.h"
#ifdef __ANDROID__
#include <android/log.h>
#endif

extern "C" {
typedef void* mspace;
mspace create_mspace_with_base(void* base, size_t capacity, int locked);
void* mspace_malloc(mspace msp, size_t bytes);
void mspace_free(mspace msp, void* mem);
void* mspace_calloc(mspace msp, size_t n_elements, size_t elem_size);
void* mspace_realloc(mspace msp, void* mem, size_t newsize);
void* mspace_memalign(mspace msp, size_t alignment, size_t bytes);
}

namespace rt {
using namespace Dynarmic;

Mem mem;
Registry reg;
u32 g_return_addr = 0;
static mspace g_heap = nullptr;

void log(const char* fmt, ...) {
    char buf[2048];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_INFO, "phrt", buf);
#else
    fprintf(stderr, "%s\n", buf);
#endif
    logsink_from_rtlog(buf);
}
void fatal(const char* fmt, ...) {
    char buf[1024]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    log("FATAL: %s", buf);
    logsink_fatal(buf);
    if (auto c = Cpu::current()) {
        char rb[256];
        snprintf(rb, sizeof rb, "pc=%08x lr=%08x sp=%08x r0=%08x r1=%08x r2=%08x r3=%08x cpsr=%08x",
                 c->r(15), c->r(14), c->r(13), c->r(0), c->r(1), c->r(2), c->r(3), c->cpsr());
        log("  %s", rb); logsink_fatal(rb);
        std::string pc = "  pc " + symbolize(c->r(15)), lr = "  lr " + symbolize(c->r(14));
        logsink_fatal(pc.c_str()); logsink_fatal(lr.c_str());
        logsink_fatal("guest backtrace (stack scan):");
        u32 sp = c->r(13); int n = 0;
        for (u32 i = 0; i < 512 && n < 24; i++) {
            u32 a = sp + 4 * i;
            if (!(*mem.page_table)[a >> 12]) break;
            u32 v = mem.r32(a);
            if (g_game.size && v > g_game.base && v < g_game.base + g_game.size && (v & 1)) {
                std::string l = "  #" + std::to_string(n++) + " " + symbolize(v - 1);
                logsink_fatal(l.c_str());
            }
        }
    }
    abort();
}

// ---------------------------------------------------------------- memory
void Mem::init() {
    const size_t span = 0x100000000ull + 0x10000;
    void* p = mmap(nullptr, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) fatal("cannot reserve 4GiB guest space (errno %d)", errno);
    base = static_cast<u8*>(p);
    page_table = new std::array<u8*, (1u << 20)>();
    page_table->fill(nullptr);
}
void Mem::map(u32 addr, u32 size) {
    u64 start = addr & ~0xFFFull;
    u64 end = (u64(addr) + size + 0xFFF) & ~0xFFFull;
    if (mprotect(base + start, end - start, PROT_READ | PROT_WRITE) != 0)
        fatal("mprotect %08llx+%llx failed errno %d", (unsigned long long)start, (unsigned long long)(end - start), errno);
    for (u64 a = start; a < end; a += 0x1000) (*page_table)[a >> 12] = base + a;
}
u32 Mem::malloc(u32 n) { void* p = mspace_malloc(g_heap, n ? n : 1); return p ? g(p) : 0; }
u32 Mem::calloc(u32 n, u32 sz) { void* p = mspace_calloc(g_heap, n, sz); return p ? g(p) : 0; }
u32 Mem::realloc(u32 p, u32 n) {
    void* r = mspace_realloc(g_heap, p ? h(p) : nullptr, n); return r ? g(r) : 0;
}
u32 Mem::memalign(u32 al, u32 n) { void* p = mspace_memalign(g_heap, al, n); return p ? g(p) : 0; }
void Mem::free(u32 p) { if (p) mspace_free(g_heap, h(p)); }
u32 Mem::strdup(const char* s) { u32 n = strlen(s) + 1; u32 p = malloc(n); memcpy(h(p), s, n); return p; }
u32 Mem::data_alloc(u32 n, u32 align) {
    data_top = (data_top + align - 1) & ~(align - 1);
    u32 p = data_top; data_top += n;
    if (data_top > layout::DATA_BASE + layout::DATA_SIZE) fatal("HLE data area exhausted");
    memset(h(p), 0, n);
    return p;
}

// ---------------------------------------------------------------- registry
static void emit_thunk(u32 at, u32 svc) {
    mem.w32(at, 0xEF000000u | (svc & 0xFFFFFF));  // svc #id
    mem.w32(at + 4, 0xE12FFF1Eu);                  // bx lr
}
u32 Registry::add(const std::string& name, HleFn fn, bool deferred) {
    u32 id = fns.size();
    fns.push_back({name, std::move(fn), deferred});
    u32 at = thunk_top; thunk_top += 8;
    if (thunk_top > layout::THUNK_BASE + layout::THUNK_SIZE) fatal("thunk area exhausted");
    emit_thunk(at, id);
    by_name[name] = at;
    return at;
}
u32 Registry::thunk_for(const std::string& name) {
    auto it = by_name.find(name);
    return it == by_name.end() ? 0 : it->second;
}

// ---------------------------------------------------------------- CPU
static thread_local Cpu* t_cpu = nullptr;
Cpu* Cpu::current() { return t_cpu; }
void Cpu::make_current() { t_cpu = this; }

// CP15: thread ID registers (TPIDRURO c13,c0,3 / TPIDRURW c13,c0,2) and barriers.
struct Cp15 : A32::Coprocessor {
    using CoprocReg = A32::CoprocReg;
    Cpu* cpu;
    explicit Cp15(Cpu* c) : cpu(c) {}
    static void noop(void*, u32, u32) {}
    std::optional<Callback> CompileInternalOperation(bool, unsigned, CoprocReg, CoprocReg, CoprocReg, unsigned) override { return std::nullopt; }
    CallbackOrAccessOneWord CompileSendOneWord(bool, unsigned, CoprocReg, CoprocReg, unsigned) override {
        return Callback{[](void*, u32, u32) -> u64 { return 0; }, std::nullopt};  // barriers / cache ops: no-op
    }
    CallbackOrAccessTwoWords CompileSendTwoWords(bool, unsigned, CoprocReg) override { return {}; }
    CallbackOrAccessOneWord CompileGetOneWord(bool two, unsigned opc1, CoprocReg CRn, CoprocReg CRm, unsigned opc2) override {
        if (!two && opc1 == 0 && CRn == CoprocReg::C13 && CRm == CoprocReg::C0 && (opc2 == 3 || opc2 == 2))
            return &cpu->tls;
        return {};
    }
    CallbackOrAccessTwoWords CompileGetTwoWords(bool, unsigned, CoprocReg) override { return {}; }
    std::optional<Callback> CompileLoadWords(bool, bool, CoprocReg, std::optional<u8>) override { return std::nullopt; }
    std::optional<Callback> CompileStoreWords(bool, bool, CoprocReg, std::optional<u8>) override { return std::nullopt; }
};

struct Callbacks final : A32::UserCallbacks {
    Cpu* cpu;
    explicit Callbacks(Cpu* c) : cpu(c) {}
    [[noreturn]] void bad(const char* what, u32 a) { fatal("unmapped %s at %08x", what, a); }
    u8* ptr(u32 a) { u8* p = (*mem.page_table)[a >> 12]; return p ? p + (a & 0xFFF) : nullptr; }
    template <class T> T rd(u32 a) {
        // slow path: either unmapped or straddling a page boundary
        T v{}; u8* b = reinterpret_cast<u8*>(&v);
        for (size_t i = 0; i < sizeof(T); i++) { u8* p = ptr(a + i); if (!p) bad("read", a + i); b[i] = *p; }
        return v;
    }
    template <class T> void wr(u32 a, T v) {
        u8* b = reinterpret_cast<u8*>(&v);
        for (size_t i = 0; i < sizeof(T); i++) { u8* p = ptr(a + i); if (!p) bad("write", a + i); *p = b[i]; }
    }
    std::optional<u32> MemoryReadCode(u32 a) override { u8* p = ptr(a); if (!p) return std::nullopt; u32 v; memcpy(&v, p, 4); return v; }
    u8 MemoryRead8(u32 a) override { return rd<u8>(a); }
    u16 MemoryRead16(u32 a) override { return rd<u16>(a); }
    u32 MemoryRead32(u32 a) override { return rd<u32>(a); }
    u64 MemoryRead64(u32 a) override { return rd<u64>(a); }
    void MemoryWrite8(u32 a, u8 v) override { wr(a, v); }
    void MemoryWrite16(u32 a, u16 v) override { wr(a, v); }
    void MemoryWrite32(u32 a, u32 v) override { wr(a, v); }
    void MemoryWrite64(u32 a, u64 v) override { wr(a, v); }
    template <class T> bool xw(u32 a, T v, T e) { T* p = reinterpret_cast<T*>(ptr(a)); if (!p) bad("excl write", a); return __atomic_compare_exchange_n(p, &e, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
    bool MemoryWriteExclusive8(u32 a, u8 v, u8 e) override { return xw(a, v, e); }
    bool MemoryWriteExclusive16(u32 a, u16 v, u16 e) override { return xw(a, v, e); }
    bool MemoryWriteExclusive32(u32 a, u32 v, u32 e) override { return xw(a, v, e); }
    bool MemoryWriteExclusive64(u32 a, u64 v, u64 e) override { return xw(a, v, e); }
    void InterpreterFallback(u32 pc, size_t n) override { fatal("interpreter fallback at %08x (%zu insns)", pc, n); }
    void ExceptionRaised(u32 pc, A32::Exception e) override {
        if (e == A32::Exception::Yield || e == A32::Exception::SendEvent || e == A32::Exception::SendEventLocal ||
            e == A32::Exception::WaitForEvent || e == A32::Exception::WaitForInterrupt || e == A32::Exception::PreloadData ||
            e == A32::Exception::PreloadDataWithIntentToWrite || e == A32::Exception::PreloadInstruction)
            return;
        fatal("guest exception %d at pc=%08x (lib+%08x)", int(e), pc, pc - layout::LIB_BASE);
    }
    void CallSVC(u32 swi) override;
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return 0x7FFFFFFF; }
};

void Callbacks::CallSVC(u32 swi) {
    Cpu& c = *cpu;
    switch (swi) {
    case SVC_RETURN: c.jit->HaltExecution(HaltReason::UserDefined2); return;
    case SVC_KCMPXCHG: {  // r0=old r1=new r2=ptr ; r0=0 on success
        u32 expected = c.r(0);
        u32* p = mem.h<u32>(c.r(2));
        bool ok = __atomic_compare_exchange_n(p, &expected, c.r(1), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        c.r(0) = ok ? 0 : 1;
        return;
    }
    case SVC_KCMPXCHG64: {  // r0=&old r1=&new r2=ptr
        u64 expected; memcpy(&expected, mem.h(c.r(0)), 8);
        u64 nv; memcpy(&nv, mem.h(c.r(1)), 8);
        bool ok = __atomic_compare_exchange_n(mem.h<u64>(c.r(2)), &expected, nv, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        c.r(0) = ok ? 0 : 1;
        return;
    }
    case SVC_KGETTLS: c.r(0) = c.tls; return;
    }
    if (swi >= reg.fns.size()) fatal("bad svc %x", swi);
    Hle& h = reg.fns[swi];
    if (h.deferred) {
        c.pending_hle = int(swi);
        c.jit->HaltExecution(HaltReason::UserDefined1);
        return;
    }
    Args a = Args::from_call(c);
    h.fn(c, a);
}

Cpu::Cpu() {
    cb = new Callbacks(this);
    A32::UserConfig cfg;
    cfg.callbacks = cb;
    cfg.page_table = mem.page_table;
    cfg.enable_cycle_counting = false;
    cfg.coprocessors[15] = std::make_shared<Cp15>(this);
    cfg.arch_version = A32::ArchVersion::v8;
    cfg.define_unpredictable_behaviour = true;
    jit = std::make_unique<A32::Jit>(cfg);
    stack_size = 2 << 20;
    stack_base = mem.memalign(16, stack_size);
    if (!stack_base) fatal("no memory for guest stack");
    tls = mem.calloc(64, 4);
    mem.w32(tls, tls);              // TLS_SLOT_SELF
    errno_addr = tls + 4 * 63;      // private errno cell
    r(13) = stack_base + stack_size;
    set_cpsr(0x10);
}
Cpu::~Cpu() {
    if (t_cpu == this) t_cpu = nullptr;
    mem.free(stack_base); mem.free(tls);
    jit.reset(); delete cb;
}
u32& Cpu::r(int i) { return jit->Regs()[i]; }
u32 Cpu::cpsr() const { return jit->Cpsr(); }
void Cpu::set_cpsr(u32 v) { jit->SetCpsr(v); }

void Cpu::run_until_return() {
    for (;;) {
        HaltReason hr = jit->Run();
        u32 h = u32(hr);
        if (h & u32(HaltReason::UserDefined2)) { jit->ClearHalt(HaltReason::UserDefined2); return; }
        if (h & u32(HaltReason::UserDefined1)) {
            jit->ClearHalt(HaltReason::UserDefined1);
            int id = pending_hle; pending_hle = -1;
            if (id < 0) fatal("deferred halt without pending HLE");
            Args a = Args::from_call(*this);
            reg.fns[id].fn(*this, a);
            continue;
        }
        if (h & u32(HaltReason::CacheInvalidation)) { jit->ClearHalt(HaltReason::CacheInvalidation); continue; }
        fatal("unexpected halt reason %08x", h);
    }
}

u64 Cpu::call(u32 fn, std::initializer_list<u32> args) { return call(fn, std::vector<u32>(args)); }
u64 Cpu::call(u32 fn, const std::vector<u32>& args) {
    if (!fn) fatal("call to null guest function");
    make_current();
    struct Ctx { std::array<u32, 16> r; std::array<u32, 64> e; u32 cpsr, fpscr; } saved;
    saved.r = jit->Regs(); saved.e = jit->ExtRegs(); saved.cpsr = jit->Cpsr(); saved.fpscr = jit->Fpscr();
    u32 sp = r(13);
    sp -= 64;                                          // red zone below caller frame
    size_t nstack = args.size() > 4 ? args.size() - 4 : 0;
    sp -= nstack * 4;
    sp &= ~7u;
    for (size_t i = 0; i < nstack; i++) mem.w32(sp + 4 * i, args[4 + i]);
    for (size_t i = 0; i < 4; i++) r(int(i)) = i < args.size() ? args[i] : 0;
    r(13) = sp;
    r(14) = g_return_addr;
    r(15) = fn & ~1u;
    set_cpsr((fn & 1) ? 0x30 : 0x10);  // user mode, T bit for thumb
    depth++;
    run_until_return();
    depth--;
    u64 ret = u64(r(0)) | (u64(r(1)) << 32);
    jit->Regs() = saved.r; jit->ExtRegs() = saved.e; jit->SetCpsr(saved.cpsr); jit->SetFpscr(saved.fpscr);
    return ret;
}

// ---------------------------------------------------------------- args
Args Args::from_call(Cpu& c) { Args a; a.cpu = &c; a.sp = c.r(13); return a; }
Args Args::from_va(Cpu& c, u32 ap) { Args a; a.cpu = &c; a.va_mode = true; a.ap = ap; return a; }
u32 Args::u() {
    if (va_mode) { u32 v = mem.r32(ap); ap += 4; return v; }
    if (reg < 4) return cpu->r(reg++);
    u32 v = mem.r32(sp); sp += 4; return v;
}
u64 Args::u64_() {
    u32 lo, hi;
    if (va_mode) { ap = (ap + 7) & ~7u; lo = mem.r32(ap); hi = mem.r32(ap + 4); ap += 8; }
    else {
        if (reg & 1) reg++;
        if (reg <= 2) { lo = cpu->r(reg); hi = cpu->r(reg + 1); reg += 2; }
        else { reg = 4; sp = (sp + 7) & ~7u; lo = mem.r32(sp); hi = mem.r32(sp + 4); sp += 8; }
    }
    return u64(lo) | (u64(hi) << 32);
}
void Args::ret(u32 v) { cpu->r(0) = v; }
void Args::ret64(u64 v) { cpu->r(0) = u32(v); cpu->r(1) = u32(v >> 32); }

void set_guest_errno(int e) { if (auto c = Cpu::current()) mem.w32(c->errno_addr, u32(e)); }

// ---------------------------------------------------------------- init
void init_runtime() {
    mem.init();
    mem.map(layout::DATA_BASE, layout::DATA_SIZE);
    mem.map(layout::THUNK_BASE, layout::THUNK_SIZE);
    // heap: 1 GiB is plenty for a 2015 mobile game and keeps commit charge sane
    const u32 heap_size = 0x40000000;
    mem.map(layout::HEAP_BASE, heap_size);
    g_heap = create_mspace_with_base(mem.h(layout::HEAP_BASE), heap_size, 1);
    if (!g_heap) fatal("create_mspace_with_base failed");

    // return trampoline is the first thunk slot
    g_return_addr = reg.thunk_top;
    emit_thunk(reg.thunk_top, SVC_RETURN); reg.thunk_top += 8;

    // kuser helper page (arm-linux ABI)
    const u32 K = layout::KUSER_PAGE;
    mem.map(K, 0x1000);
    mem.w32(K + 0xFA0, 0xE12FFF1E);                    // __kernel_dmb: bx lr
    mem.w32(K + 0xFC0, 0xEF000000 | SVC_KCMPXCHG);     // __kernel_cmpxchg
    mem.w32(K + 0xFC4, 0xE270C000);                    //   rsbs ip, r0, #0  (C=1 iff r0==0)
    mem.w32(K + 0xFC8, 0xE12FFF1E);                    //   bx lr
    mem.w32(K + 0xFE0, 0xEF000000 | SVC_KGETTLS);      // __kernel_get_tls
    mem.w32(K + 0xFE4, 0xE12FFF1E);
    mem.w32(K + 0xF60, 0xEF000000 | SVC_KCMPXCHG64);   // __kernel_cmpxchg64
    mem.w32(K + 0xF64, 0xE270C000);
    mem.w32(K + 0xF68, 0xE12FFF1E);
    mem.w32(K + 0xFFC, 5);                             // __kernel_helper_version
}
}  // namespace rt
