// Android log, dynamic linker, and offline networking.
#include "rt.h"
#include <cerrno>
#include <set>

namespace rt {

static const char* prio_name(int p) {
    static const char* n[] = {"?", "?", "V", "D", "I", "W", "E", "F", "S"};
    return (p >= 0 && p <= 8) ? n[p] : "?";
}

void register_misc() {
    reg.add("__android_log_print", [](Cpu& c, Args& a) {
        int prio = a.i(); const char* tag = a.s(); const char* fmt = a.s();
        std::string s = guest_format(c, fmt, a);
        log("[%s/%s] %s", prio_name(prio), tag ? tag : "", s.c_str());
        a.ret(1);
    });
    reg.add("__android_log_vprint", [](Cpu& c, Args& a) {
        int prio = a.i(); const char* tag = a.s(); const char* fmt = a.s(); Args va = Args::from_va(c, a.u());
        std::string s = guest_format(c, fmt, va);
        log("[%s/%s] %s", prio_name(prio), tag ? tag : "", s.c_str());
        a.ret(1);
    });

    // dynamic linker: every library resolves to our HLE registry
    reg.add("dlopen", [](Cpu&, Args& a) { const char* n = a.s(); log("dlopen(%s)", n ? n : "null"); a.ret(0x1); });
    reg.add("dlclose", [](Cpu&, Args& a) { a.ret(0); });
    reg.add("dlerror", [](Cpu&, Args& a) { a.ret(0); });
    reg.add("dlsym", [](Cpu&, Args& a) {
        a.u(); const char* n = a.s();
        u32 r = 0;
        if (n) {
            if (u32 e = g_game.sym(n)) r = e;
            else if (auto d = reg.data_syms.find(n); d != reg.data_syms.end()) r = d->second;
            else r = reg.thunk_for(n);
        }
        if (!r) log("dlsym(%s) -> not found", n ? n : "null");
        a.ret(r);
    });

    // ---------------- networking: this build is offline by design.
    // Every socket/DNS call fails fast so the game falls back to its offline paths
    // instead of waiting on DroidHang's retired servers.
    auto fail = [](int err) {
        return [err](Cpu&, Args& a) { set_guest_errno(err); a.ret(u32(-1)); };
    };
    for (const char* n : {"socket", "socketpair", "connect", "bind", "listen", "accept", "send", "sendto",
                          "recv", "recvfrom", "shutdown", "getsockopt", "setsockopt", "getpeername", "getsockname"})
        reg.add(n, fail(ENETUNREACH));
    reg.add("getaddrinfo", [](Cpu&, Args& a) { a.u(); a.u(); a.u(); u32 res = a.u(); if (res) mem.w32(res, 0); a.ret(8 /*EAI_NONAME*/); });
    reg.add("freeaddrinfo", [](Cpu&, Args&) {});
    reg.add("gethostbyname", [](Cpu&, Args& a) { a.ret(0); });
    reg.add("gethostbyaddr", [](Cpu&, Args& a) { a.ret(0); });
    reg.add("getservbyname", [](Cpu&, Args& a) { a.ret(0); });
    reg.add("inet_addr", [](Cpu&, Args& a) {
        const char* s = a.s(); unsigned b[4];
        if (s && sscanf(s, "%u.%u.%u.%u", &b[0], &b[1], &b[2], &b[3]) == 4) a.ret(b[0] | (b[1] << 8) | (b[2] << 16) | (b[3] << 24));
        else a.ret(0xFFFFFFFF);
    });
    reg.add("inet_pton", [](Cpu&, Args& a) { a.ret(0); });
    reg.add("inet_ntop", [](Cpu&, Args& a) { a.ret(0); });
}
}  // namespace rt
