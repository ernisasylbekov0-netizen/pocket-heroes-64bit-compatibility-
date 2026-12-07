// pthread HLE. bionic-32 objects are 4-byte words in guest memory; we key host
// primitives by the guest address. Each guest thread gets its own Cpu (JIT).
#include "rt.h"
#include <thread>
#include <condition_variable>
#include <map>
#include <cerrno>
#include <ctime>

namespace rt {

struct GMutex {
    std::recursive_timed_mutex m;
    bool recursive = false, errorcheck = false;
    std::thread::id owner{}; int count = 0;
};
static std::mutex g_mu;  // protects the maps below
static std::map<u32, GMutex*> g_mutexes;
static std::map<u32, std::condition_variable_any*> g_conds;

static GMutex* get_mutex(u32 addr) {
    std::lock_guard<std::mutex> l(g_mu);
    auto& m = g_mutexes[addr];
    if (!m) {
        m = new GMutex;
        u32 v = mem.r32(addr);  // bionic: type in bits 14-15 (static initializers)
        m->recursive = (v & 0xC000) == 0x4000;
        m->errorcheck = (v & 0xC000) == 0x8000;
    }
    return m;
}
static std::condition_variable_any* get_cond(u32 addr) {
    std::lock_guard<std::mutex> l(g_mu);
    auto& c = g_conds[addr]; if (!c) c = new std::condition_variable_any; return c;
}
static int lock(GMutex* m, bool try_only) {
    auto self = std::this_thread::get_id();
    if (m->owner == self && m->count > 0) {
        if (m->recursive) { m->count++; return 0; }
        if (m->errorcheck || try_only) return try_only ? EBUSY : EDEADLK;
        // normal mutex relocked by owner would deadlock; real bionic would hang. Treat as recursive and warn once.
        static bool warned = false; if (!warned) { warned = true; log("warning: guest relocked a normal mutex"); }
        m->count++; return 0;
    }
    if (try_only) { if (!m->m.try_lock()) return EBUSY; }
    else m->m.lock();
    m->owner = self; m->count = 1;
    return 0;
}
static int unlock(GMutex* m) {
    if (m->owner != std::this_thread::get_id() || m->count == 0) return EPERM;
    if (--m->count == 0) { m->owner = {}; m->m.unlock(); }
    return 0;
}

// thread-specific data
static std::mutex g_key_mu;
static std::vector<bool> g_keys_used(128, false);
static std::vector<u32> g_key_dtor(128, 0);
static thread_local u32 t_specific[128];

struct ThreadRec { u32 id; std::thread th; u64 ret = 0; bool detached = false; };
static std::map<u32, ThreadRec*> g_threads;
static u32 g_next_tid = 2;

static int join_wrapper_dummy = 0;

void register_pthread() {
    (void)join_wrapper_dummy;
    reg.add("pthread_mutex_init", [](Cpu&, Args& a) {
        u32 m = a.u(); u32 attr = a.u();
        u32 type = attr ? mem.r32(attr) : 0;  // bionic pthread_mutexattr_t is a long holding the type
        mem.w32(m, type == 1 ? 0x4000 : type == 2 ? 0x8000 : 0);
        { std::lock_guard<std::mutex> l(g_mu); auto it = g_mutexes.find(m); if (it != g_mutexes.end()) { delete it->second; g_mutexes.erase(it); } }
        GMutex* g = get_mutex(m); (void)g;
        a.ret(0);
    });
    reg.add("pthread_mutex_destroy", [](Cpu&, Args& a) {
        u32 m = a.u(); std::lock_guard<std::mutex> l(g_mu);
        auto it = g_mutexes.find(m); if (it != g_mutexes.end()) { delete it->second; g_mutexes.erase(it); }
        a.ret(0);
    });
    reg.add("pthread_mutex_lock", [](Cpu&, Args& a) { a.ret(u32(lock(get_mutex(a.u()), false))); });
    reg.add("pthread_mutex_unlock", [](Cpu&, Args& a) { a.ret(u32(unlock(get_mutex(a.u())))); });

    reg.add("pthread_cond_init", [](Cpu&, Args& a) { u32 c = a.u(); mem.w32(c, 0); get_cond(c); a.ret(0); });
    reg.add("pthread_cond_destroy", [](Cpu&, Args& a) {
        u32 c = a.u(); std::lock_guard<std::mutex> l(g_mu);
        auto it = g_conds.find(c); if (it != g_conds.end()) { delete it->second; g_conds.erase(it); } a.ret(0);
    });
    reg.add("pthread_cond_signal", [](Cpu&, Args& a) { get_cond(a.u())->notify_one(); a.ret(0); });
    reg.add("pthread_cond_broadcast", [](Cpu&, Args& a) { get_cond(a.u())->notify_all(); a.ret(0); });
    reg.add("pthread_cond_wait", [](Cpu&, Args& a) {
        u32 c = a.u(); u32 mx = a.u();
        GMutex* m = get_mutex(mx); auto* cv = get_cond(c);
        int saved = m->count; m->count = 0; m->owner = {};
        std::unique_lock<std::recursive_timed_mutex> ul(m->m, std::adopt_lock);
        cv->wait(ul);
        ul.release();
        m->owner = std::this_thread::get_id(); m->count = saved;
        a.ret(0);
    });

    reg.add("pthread_key_create", [](Cpu&, Args& a) {
        u32 key = a.u(); u32 dtor = a.u();
        std::lock_guard<std::mutex> l(g_key_mu);
        for (u32 i = 0; i < 128; i++) if (!g_keys_used[i]) { g_keys_used[i] = true; g_key_dtor[i] = dtor; mem.w32(key, i); a.ret(0); return; }
        a.ret(EAGAIN);
    });
    reg.add("pthread_key_delete", [](Cpu&, Args& a) { u32 k = a.u(); std::lock_guard<std::mutex> l(g_key_mu); if (k < 128) g_keys_used[k] = false; a.ret(0); });
    reg.add("pthread_getspecific", [](Cpu&, Args& a) { u32 k = a.u(); a.ret(k < 128 ? t_specific[k] : 0); });
    reg.add("pthread_setspecific", [](Cpu&, Args& a) { u32 k = a.u(); u32 v = a.u(); if (k < 128) t_specific[k] = v; a.ret(k < 128 ? 0 : EINVAL); });

    // pthread_once: bionic once_control is an int; run the init routine in guest.
    reg.add("pthread_once", [](Cpu& c, Args& a) {
        u32 ctl = a.u(); u32 fn = a.u();
        static std::recursive_mutex once_mu;
        std::lock_guard<std::recursive_mutex> l(once_mu);
        if (mem.r32(ctl) == 0) { mem.w32(ctl, 1); c.call(fn, {}); mem.w32(ctl, 2); }
        a.ret(0);
    }, true);

    reg.add("pthread_attr_init", [](Cpu&, Args& a) { u32 at = a.u(); memset(mem.h(at), 0, 24); a.ret(0); });
    reg.add("pthread_create", [](Cpu&, Args& a) {
        u32 out = a.u(); u32 attr = a.u(); u32 fn = a.u(); u32 arg = a.u();
        bool detached = attr && (mem.r32(attr) & 1);  // bionic attr.flags bit0 = PTHREAD_ATTR_FLAG_DETACHED
        auto* rec = new ThreadRec;
        { std::lock_guard<std::mutex> l(g_mu); rec->id = g_next_tid++; g_threads[rec->id] = rec; }
        rec->detached = detached;
        mem.w32(out, rec->id);
        rec->th = std::thread([rec, fn, arg] {
            Cpu cpu; cpu.make_current();
            mem.w32(cpu.tls + 4, rec->id);
            rec->ret = cpu.call(fn, {arg});
        });
        if (detached) rec->th.detach();
        a.ret(0);
    });
    reg.add("pthread_detach", [](Cpu&, Args& a) {
        u32 id = a.u(); std::lock_guard<std::mutex> l(g_mu);
        auto it = g_threads.find(id); if (it != g_threads.end() && it->second->th.joinable()) { it->second->th.detach(); it->second->detached = true; }
        a.ret(0);
    });
    reg.add("pthread_join", [](Cpu&, Args& a) {
        u32 id = a.u(); u32 retp = a.u(); ThreadRec* rec = nullptr;
        { std::lock_guard<std::mutex> l(g_mu); auto it = g_threads.find(id); if (it != g_threads.end()) rec = it->second; }
        if (!rec) { a.ret(ESRCH); return; }
        if (rec->th.joinable()) rec->th.join();
        if (retp) mem.w32(retp, u32(rec->ret));
        a.ret(0);
    });
    reg.add("pthread_exit", [](Cpu&, Args&) { fatal("pthread_exit from guest not supported yet"); });
}
}  // namespace rt
