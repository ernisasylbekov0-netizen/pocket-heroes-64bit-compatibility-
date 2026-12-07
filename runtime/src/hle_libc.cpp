// bionic (Android 32-bit) libc HLE.
#include "rt.h"
#include <cmath>
#include <cctype>
#include <cwchar>
#include <cwctype>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <ctime>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <algorithm>
#include <map>

namespace rt {

#define DEF(name) reg.add(#name, [](Cpu& c, Args& a)
#define DEFD(name) reg.add(#name, [](Cpu& c, Args& a)
#define END )
#define DEFERRED , true)
#define UNUSED (void)c

static inline u32 gp(const void* p) { return p ? mem.g(p) : 0; }
static void errno_out(int r) { if (r < 0) set_guest_errno(errno); }

// ------------------------------------------------------------ printf engine
std::string guest_format(Cpu& c, const char* fmt, Args& a) {
    (void)c;
    std::string out;
    if (!fmt) return out;
    char buf[512];
    for (const char* p = fmt; *p;) {
        if (*p != '%') { out += *p++; continue; }
        if (p[1] == '%') { out += '%'; p += 2; continue; }
        const char* start = p++;
        while (*p && strchr("-+ #0'", *p)) p++;
        std::string spec(start, p);
        if (*p == '*') { spec += std::to_string(a.i()); p++; } else while (isdigit((unsigned char)*p)) spec += *p++;
        if (*p == '.') {
            spec += *p++;
            if (*p == '*') { spec += std::to_string(a.i()); p++; } else while (isdigit((unsigned char)*p)) spec += *p++;
        }
        int len = 0;  // 1 hh 2 h 3 l 4 ll 5 L 6 z/t 7 j
        if (p[0] == 'h' && p[1] == 'h') { len = 1; p += 2; }
        else if (*p == 'h') { len = 2; p++; }
        else if (p[0] == 'l' && p[1] == 'l') { len = 4; p += 2; }
        else if (*p == 'l') { len = 3; p++; }
        else if (*p == 'L' || *p == 'q') { len = (*p == 'q') ? 4 : 5; p++; }
        else if (*p == 'z' || *p == 't') { len = 6; p++; }
        else if (*p == 'j') { len = 7; p++; }
        char conv = *p ? *p++ : 0;
        int n = 0;
        switch (conv) {
        case 'd': case 'i':
            if (len == 4 || len == 7) n = snprintf(buf, sizeof buf, (spec + "lld").c_str(), (long long)a.i64());
            else {
                s32 v = a.i();
                if (len == 1) v = (signed char)v; else if (len == 2) v = (short)v;
                n = snprintf(buf, sizeof buf, (spec + "d").c_str(), v);
            }
            break;
        case 'u': case 'o': case 'x': case 'X': {
            std::string cv(1, conv);
            if (len == 4 || len == 7) n = snprintf(buf, sizeof buf, (spec + "ll" + cv).c_str(), (unsigned long long)a.u64_());
            else {
                u32 v = a.u();
                if (len == 1) v = (u8)v; else if (len == 2) v = (u16)v;
                n = snprintf(buf, sizeof buf, (spec + cv).c_str(), v);
            }
            break;
        }
        case 'c':
            if (len == 3) n = snprintf(buf, sizeof buf, (spec + "lc").c_str(), (wint_t)a.u());
            else n = snprintf(buf, sizeof buf, (spec + "c").c_str(), (int)a.u());
            break;
        case 's': {
            if (len == 3) {
                const wchar_t* w = a.p<const wchar_t>();
                n = snprintf(buf, sizeof buf, (spec + "ls").c_str(), w ? w : L"(null)");
            } else {
                const char* s = a.s();
                if (!s) s = "(null)";
                // strings can be long: format directly
                int need = snprintf(nullptr, 0, (spec + "s").c_str(), s);
                std::string tmp(size_t(need) + 1, '\0');
                snprintf(&tmp[0], tmp.size(), (spec + "s").c_str(), s);
                tmp.resize(size_t(need));
                out += tmp; continue;
            }
            break;
        }
        case 'p': n = snprintf(buf, sizeof buf, "0x%x", a.u()); break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
            n = snprintf(buf, sizeof buf, (spec + conv).c_str(), a.d());
            break;
        case 'n': a.u(); break;
        case 'm': out += strerror(errno); break;
        default: if (conv) out += conv; break;
        }
        if (n > 0) out.append(buf, std::min<size_t>(size_t(n), sizeof buf - 1));
    }
    return out;
}

// sscanf: rewrite the format for host type sizes and pass translated pointers.
static int guest_sscanf(const char* str, const char* fmt, Args& a) {
    std::string nf; std::vector<void*> ptrs;
    for (const char* p = fmt; *p;) {
        if (*p != '%') { nf += *p++; continue; }
        nf += *p++;
        if (*p == '%') { nf += *p++; continue; }
        bool suppress = false;
        if (*p == '*') { suppress = true; nf += *p++; }
        while (isdigit((unsigned char)*p)) nf += *p++;
        std::string L;
        if (p[0] == 'h' && p[1] == 'h') { L = "hh"; p += 2; }
        else if (*p == 'h') { L = "h"; p++; }
        else if (p[0] == 'l' && p[1] == 'l') { L = "ll"; p += 2; }
        else if (*p == 'l') { L = "l"; p++; }
        else if (*p == 'L' || *p == 'q') { L = "ll"; p++; }
        else if (*p == 'z' || *p == 't') { L = ""; p++; }
        else if (*p == 'j') { L = "ll"; p++; }
        char conv = *p;
        if (!conv) break;
        bool intconv = strchr("diouxXn", conv) != nullptr;
        if (intconv && L == "l") L = "";          // guest long is 32-bit
        if (strchr("eEfgGaA", conv) && L == "ll") L = "L";
        nf += L;
        if (conv == '[') {
            nf += *p++;
            if (*p == '^') nf += *p++;
            if (*p == ']') nf += *p++;
            while (*p && *p != ']') nf += *p++;
            if (*p) nf += *p++;
        } else nf += *p++;
        if (!suppress) { u32 g = a.u(); ptrs.push_back(g ? mem.h(g) : nullptr); }
    }
    ptrs.resize(24, nullptr);
    auto& q = ptrs;
    return sscanf(str, nf.c_str(), q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8], q[9], q[10], q[11],
                  q[12], q[13], q[14], q[15], q[16], q[17], q[18], q[19], q[20], q[21], q[22], q[23]);
}

// ------------------------------------------------------------ FILE objects
// Guest FILE is an 84-byte bionic struct; we keep _flags (offset 12) updated
// for code that uses the feof()/ferror() macros, and map the address to a host FILE*.
constexpr u32 FILE_SZ = 84;
static std::mutex g_file_mu;
static std::map<u32, FILE*> g_files;
static u32 g_sF = 0;
static FILE* hf(u32 g) {
    std::lock_guard<std::mutex> l(g_file_mu);
    auto it = g_files.find(g); return it == g_files.end() ? nullptr : it->second;
}
static void sync_flags(u32 g, FILE* f) {
    if (!g || !f) return;
    u16 fl = *mem.h<u16>(g + 12);
    fl = (fl & ~0x60) | (feof(f) ? 0x20 : 0) | (ferror(f) ? 0x40 : 0);
    *mem.h<u16>(g + 12) = fl;
}
static u32 wrap_file(FILE* f) {
    if (!f) return 0;
    u32 g = mem.calloc(1, FILE_SZ);
    *mem.h<s16>(g + 14) = s16(fileno(f));  // _file
    std::lock_guard<std::mutex> l(g_file_mu);
    g_files[g] = f;
    return g;
}
static bool is_std(u32 g) { return g >= g_sF && g < g_sF + 3 * FILE_SZ; }
static void guest_write_std(u32 g, const char* s, size_t n) {
    if (g == g_sF + 2 * FILE_SZ || g == g_sF + FILE_SZ) {
        static thread_local std::string line;
        line.append(s, n);
        size_t pos;
        while ((pos = line.find('\n')) != std::string::npos) { log("[guest] %s", line.substr(0, pos).c_str()); line.erase(0, pos + 1); }
    }
}

// ------------------------------------------------------------ struct layouts
static void put_stat(u32 g, const struct stat& s) {
    u8* p = mem.h(g); memset(p, 0, 104);
    u64 dev = s.st_dev, rdev = s.st_rdev, ino = s.st_ino, blocks = s.st_blocks; s64 size = s.st_size;
    memcpy(p + 0, &dev, 8);
    u32 ino32 = u32(ino); memcpy(p + 12, &ino32, 4);
    u32 mode = s.st_mode, nlink = u32(s.st_nlink), uid = s.st_uid, gid = s.st_gid;
    memcpy(p + 16, &mode, 4); memcpy(p + 20, &nlink, 4); memcpy(p + 24, &uid, 4); memcpy(p + 28, &gid, 4);
    memcpy(p + 32, &rdev, 8); memcpy(p + 48, &size, 8);
    u32 blksize = u32(s.st_blksize); memcpy(p + 56, &blksize, 4);
    memcpy(p + 64, &blocks, 8);
    s32 t[6] = {s32(s.st_atim.tv_sec), s32(s.st_atim.tv_nsec), s32(s.st_mtim.tv_sec), s32(s.st_mtim.tv_nsec),
                s32(s.st_ctim.tv_sec), s32(s.st_ctim.tv_nsec)};
    memcpy(p + 72, t, 24); memcpy(p + 96, &ino, 8);
}
static void put_tm(u32 g, const struct tm& t) {
    s32* p = mem.h<s32>(g);
    p[0] = t.tm_sec; p[1] = t.tm_min; p[2] = t.tm_hour; p[3] = t.tm_mday; p[4] = t.tm_mon;
    p[5] = t.tm_year; p[6] = t.tm_wday; p[7] = t.tm_yday; p[8] = t.tm_isdst; p[9] = s32(t.tm_gmtoff); p[10] = 0;
}
static struct tm get_tm(u32 g) {
    struct tm t{}; const s32* p = mem.h<s32>(g);
    t.tm_sec = p[0]; t.tm_min = p[1]; t.tm_hour = p[2]; t.tm_mday = p[3]; t.tm_mon = p[4];
    t.tm_year = p[5]; t.tm_wday = p[6]; t.tm_yday = p[7]; t.tm_isdst = p[8]; t.tm_gmtoff = p[9];
    return t;
}

static std::mutex g_dir_mu;
static std::map<u32, std::pair<DIR*, u32>> g_dirs;  // guest DIR handle -> host DIR + dirent buffer
static std::map<u32, u32> g_mmaps;                   // guest addr -> length

// ------------------------------------------------------------ soft-float helpers
#define MATH_F1(fn) DEF(fn) { UNUSED; float x = a.f(); a.retf(::fn(x)); } END;
#define MATH_F2(fn) DEF(fn) { UNUSED; float x = a.f(); float y = a.f(); a.retf(::fn(x, y)); } END;
#define MATH_D1(fn) DEF(fn) { UNUSED; double x = a.d(); a.retd(::fn(x)); } END;
#define MATH_D2(fn) DEF(fn) { UNUSED; double x = a.d(); double y = a.d(); a.retd(::fn(x, y)); } END;

void register_libc() {
    // ---------------- data symbols
    g_sF = mem.data_alloc(3 * FILE_SZ);
    reg.data_syms["__sF"] = g_sF;
    { std::lock_guard<std::mutex> l(g_file_mu); g_files[g_sF] = stdin; g_files[g_sF + FILE_SZ] = stdout; g_files[g_sF + 2 * FILE_SZ] = stderr; }
    for (int i = 0; i < 3; i++) *mem.h<s16>(g_sF + i * FILE_SZ + 14) = s16(i);
    u32 guard = mem.data_alloc(4); mem.w32(guard, 0x5ec0de42u ^ u32(time(nullptr)));
    reg.data_syms["__stack_chk_guard"] = guard;
    {   // BSD ctype: _U 1 _L 2 _N 4 _S 8 _P 0x10 _C 0x20 _X 0x40 _B 0x80 ; table is 1+256 (index 0 = EOF)
        u32 t = mem.data_alloc(257, 4);
        u8* p = mem.h(t);
        for (int ch = 0; ch < 256; ch++) {
            u8 v = 0;
            if (ch < 128) {
                if (isupper(ch)) v |= 0x01; if (islower(ch)) v |= 0x02; if (isdigit(ch)) v |= 0x04;
                if (isspace(ch)) v |= 0x08; if (ispunct(ch)) v |= 0x10; if (iscntrl(ch)) v |= 0x20;
                if (isxdigit(ch) && !isdigit(ch)) v |= 0x40; if (ch == ' ') v |= 0x80;
            }
            p[1 + ch] = v;
        }
        { u32 cell = mem.data_alloc(4); mem.w32(cell, t); reg.data_syms["_ctype_"] = cell; }  // bionic: const char* _ctype_
        u32 lo = mem.data_alloc(257 * 2, 4), up = mem.data_alloc(257 * 2, 4);
        s16* l = mem.h<s16>(lo); s16* u = mem.h<s16>(up);
        l[0] = u[0] = -1;
        for (int ch = 0; ch < 256; ch++) { l[1 + ch] = s16(ch < 128 ? tolower(ch) : ch); u[1 + ch] = s16(ch < 128 ? toupper(ch) : ch); }
        { u32 c1 = mem.data_alloc(4), c2 = mem.data_alloc(4); mem.w32(c1, lo); mem.w32(c2, up);
          reg.data_syms["_tolower_tab_"] = c1; reg.data_syms["_toupper_tab_"] = c2; }  // bionic: const short* tables
    }
    u32 optarg = mem.data_alloc(4), optind = mem.data_alloc(4); mem.w32(optind, 1);
    reg.data_syms["optarg"] = optarg; reg.data_syms["optind"] = optind;

    // ---------------- memory
    DEF(malloc) { UNUSED; u32 n = a.u(); a.ret(mem.malloc(n)); } END;
    DEF(calloc) { UNUSED; u32 n = a.u(); u32 s = a.u(); a.ret(mem.calloc(n, s)); } END;
    DEF(realloc) { UNUSED; u32 p = a.u(); u32 n = a.u(); a.ret(mem.realloc(p, n)); } END;
    DEF(free) { UNUSED; mem.free(a.u()); } END;
    DEF(mmap) {
        UNUSED; a.u(); u32 len = a.u(); a.u(); s32 flags = a.i(); s32 fd = a.i(); s32 off = a.i();
        u32 p = mem.memalign(0x1000, len);
        if (!p) { set_guest_errno(ENOMEM); a.ret(0xFFFFFFFF); return; }
        memset(mem.h(p), 0, len);
        if (!(flags & 0x20 /*MAP_ANONYMOUS*/) && fd >= 0) { ssize_t r = pread(fd, mem.h(p), len, off); (void)r; }
        g_mmaps[p] = len; a.ret(p);
    } END;
    DEF(munmap) { UNUSED; u32 p = a.u(); if (g_mmaps.erase(p)) mem.free(p); a.ret(0); } END;

    // ---------------- string / memory functions
    DEF(memcpy) { UNUSED; u32 d = a.u(); u32 s = a.u(); u32 n = a.u(); memmove(mem.h(d), mem.h(s), n); a.ret(d); } END;
    DEF(memmove) { UNUSED; u32 d = a.u(); u32 s = a.u(); u32 n = a.u(); memmove(mem.h(d), mem.h(s), n); a.ret(d); } END;
    DEF(memset) { UNUSED; u32 d = a.u(); u32 v = a.u(); u32 n = a.u(); memset(mem.h(d), int(v), n); a.ret(d); } END;
    DEF(memcmp) { UNUSED; u32 x = a.u(); u32 y = a.u(); u32 n = a.u(); a.ret(u32(memcmp(mem.h(x), mem.h(y), n))); } END;
    DEF(memchr) { UNUSED; u32 s = a.u(); int ch = a.i(); u32 n = a.u(); a.ret(gp(memchr(mem.h(s), ch, n))); } END;
    DEF(memrchr) { UNUSED; u32 s = a.u(); int ch = a.i(); u32 n = a.u(); a.ret(gp(memrchr(mem.h(s), ch, n))); } END;
    DEF(memmem) { UNUSED; u32 h = a.u(); u32 hl = a.u(); u32 n = a.u(); u32 nl = a.u(); a.ret(gp(memmem(mem.h(h), hl, mem.h(n), nl))); } END;
    DEF(strlen) { UNUSED; a.ret(u32(strlen(a.s()))); } END;
    DEF(strnlen) { UNUSED; const char* s = a.s(); u32 n = a.u(); a.ret(u32(strnlen(s, n))); } END;
    DEF(strcmp) { UNUSED; const char* x = a.s(); const char* y = a.s(); a.ret(u32(strcmp(x, y))); } END;
    DEF(strncmp) { UNUSED; const char* x = a.s(); const char* y = a.s(); u32 n = a.u(); a.ret(u32(strncmp(x, y, n))); } END;
    DEF(strcasecmp) { UNUSED; const char* x = a.s(); const char* y = a.s(); a.ret(u32(strcasecmp(x, y))); } END;
    DEF(strncasecmp) { UNUSED; const char* x = a.s(); const char* y = a.s(); u32 n = a.u(); a.ret(u32(strncasecmp(x, y, n))); } END;
    DEF(strcoll) { UNUSED; const char* x = a.s(); const char* y = a.s(); a.ret(u32(strcmp(x, y))); } END;
    DEF(strxfrm) { UNUSED; char* d = a.p<char>(); const char* s = a.s(); u32 n = a.u(); size_t l = strlen(s); if (n && d) { strncpy(d, s, n); } a.ret(u32(l)); } END;
    DEF(strcpy) { UNUSED; u32 d = a.u(); const char* s = a.s(); strcpy(mem.h<char>(d), s); a.ret(d); } END;
    DEF(strncpy) { UNUSED; u32 d = a.u(); const char* s = a.s(); u32 n = a.u(); strncpy(mem.h<char>(d), s, n); a.ret(d); } END;
    DEF(strcat) { UNUSED; u32 d = a.u(); const char* s = a.s(); strcat(mem.h<char>(d), s); a.ret(d); } END;
    DEF(strncat) { UNUSED; u32 d = a.u(); const char* s = a.s(); u32 n = a.u(); strncat(mem.h<char>(d), s, n); a.ret(d); } END;
    DEF(strlcat) {
        UNUSED; char* d = a.p<char>(); const char* s = a.s(); u32 n = a.u();
        size_t dl = strnlen(d, n), sl = strlen(s);
        if (dl < n) { size_t c2 = std::min(sl, n - dl - 1); memcpy(d + dl, s, c2); d[dl + c2] = 0; }
        a.ret(u32(dl + sl));
    } END;
    DEF(strdup) { UNUSED; a.ret(mem.strdup(a.s())); } END;
    DEF(strchr) { UNUSED; const char* s = a.s(); int ch = a.i(); a.ret(gp(strchr(s, ch))); } END;
    DEF(strrchr) { UNUSED; const char* s = a.s(); int ch = a.i(); a.ret(gp(strrchr(s, ch))); } END;
    DEF(strstr) { UNUSED; const char* h = a.s(); const char* n = a.s(); a.ret(gp(strstr(h, n))); } END;
    DEF(strpbrk) { UNUSED; const char* s = a.s(); const char* acc = a.s(); a.ret(gp(strpbrk(s, acc))); } END;
    DEF(strtok_r) {
        UNUSED; u32 s = a.u(); const char* delim = a.s(); u32 save = a.u();
        char* cur = s ? mem.h<char>(s) : (mem.r32(save) ? mem.h<char>(mem.r32(save)) : nullptr);
        if (!cur) { a.ret(0); return; }
        cur += strspn(cur, delim);
        if (!*cur) { mem.w32(save, 0); a.ret(0); return; }
        char* end = cur + strcspn(cur, delim);
        if (*end) { *end = 0; mem.w32(save, mem.g(end + 1)); } else mem.w32(save, 0);
        a.ret(mem.g(cur));
    } END;
    DEF(strerror) {
        UNUSED; int e = a.i();
        static std::mutex mu; static std::map<int, u32> cache;
        std::lock_guard<std::mutex> l(mu);
        auto& slot = cache[e]; if (!slot) slot = mem.strdup(strerror(e));
        a.ret(slot);
    } END;
    DEF(strerror_r) { UNUSED; int e = a.i(); char* b = a.p<char>(); u32 n = a.u(); snprintf(b, n, "%s", strerror(e)); a.ret(0); } END;
    DEF(basename) {
        UNUSED; const char* s = a.s();
        static thread_local u32 buf = 0; if (!buf) buf = mem.malloc(4096);
        const char* b = s ? strrchr(s, '/') : nullptr;
        snprintf(mem.h<char>(buf), 4096, "%s", b ? b + 1 : (s ? s : "."));
        a.ret(buf);
    } END;

    // ---------------- conversions
    DEF(atoi) { UNUSED; a.ret(u32(atoi(a.s()))); } END;
    DEF(atoll) { UNUSED; a.ret64(u64(atoll(a.s()))); } END;
    DEF(strtol) {
        UNUSED; const char* s = a.s(); u32 endp = a.u(); int base = a.i(); char* e;
        long long v = strtoll(s, &e, base);
        if (v > INT32_MAX) { v = INT32_MAX; set_guest_errno(ERANGE); } else if (v < INT32_MIN) { v = INT32_MIN; set_guest_errno(ERANGE); }
        if (endp) mem.w32(endp, mem.g(e)); a.ret(u32(s32(v)));
    } END;
    DEF(strtoul) {
        UNUSED; const char* s = a.s(); u32 endp = a.u(); int base = a.i(); char* e;
        unsigned long long v = strtoull(s, &e, base); if (v > UINT32_MAX && s[0] != '-') v = UINT32_MAX;
        if (endp) mem.w32(endp, mem.g(e)); a.ret(u32(v));
    } END;
    DEF(strtoll) {
        UNUSED; const char* s = a.s(); u32 endp = a.u(); int base = a.i(); char* e;
        long long v = strtoll(s, &e, base); if (endp) mem.w32(endp, mem.g(e)); a.ret64(u64(v));
    } END;
    DEF(strtod) {
        UNUSED; const char* s = a.s(); u32 endp = a.u(); char* e;
        double v = strtod(s, &e); if (endp) mem.w32(endp, mem.g(e)); a.retd(v);
    } END;
    DEF(lrand48) { UNUSED; a.ret(u32(lrand48())); } END;
    DEF(srand48) { UNUSED; srand48(long(a.i())); } END;

    // ---------------- sort/search (call back into guest -> deferred)
    reg.add("qsort", [](Cpu& c, Args& a) {
        u32 base = a.u(); u32 n = a.u(); u32 sz = a.u(); u32 cmp = a.u();
        if (n < 2) return;
        std::vector<u32> idx(n); for (u32 i = 0; i < n; i++) idx[i] = i;
        std::stable_sort(idx.begin(), idx.end(), [&](u32 x, u32 y) {
            return s32(u32(c.call(cmp, {base + x * sz, base + y * sz}))) < 0;
        });
        std::vector<u8> tmp(size_t(n) * sz);
        for (u32 i = 0; i < n; i++) memcpy(&tmp[size_t(i) * sz], mem.h(base + idx[i] * sz), sz);
        memcpy(mem.h(base), tmp.data(), tmp.size());
    }, true);
    reg.add("bsearch", [](Cpu& c, Args& a) {
        u32 key = a.u(); u32 base = a.u(); u32 n = a.u(); u32 sz = a.u(); u32 cmp = a.u();
        u32 lo = 0, hi = n;
        while (lo < hi) {
            u32 mid = (lo + hi) / 2; u32 el = base + mid * sz;
            s32 r = s32(u32(c.call(cmp, {key, el})));
            if (r == 0) { a.ret(el); return; }
            if (r < 0) hi = mid; else lo = mid + 1;
        }
        a.ret(0);
    }, true);

    // ---------------- ctype / wide
    DEF(btowc) { UNUSED; int ch = a.i(); a.ret(ch >= 0 && ch < 128 ? u32(ch) : u32(WEOF)); } END;
    DEF(wctob) { UNUSED; u32 w = a.u(); a.ret(w < 128 ? w : u32(EOF)); } END;
    DEF(towlower) { UNUSED; a.ret(u32(towlower(wint_t(a.u())))); } END;
    DEF(towupper) { UNUSED; a.ret(u32(towupper(wint_t(a.u())))); } END;
    DEF(wctype) { UNUSED; a.ret(u32(wctype(a.s()))); } END;
    DEF(iswctype) { UNUSED; wint_t w = wint_t(a.u()); wctype_t t = wctype_t(a.u()); a.ret(u32(iswctype(w, t) ? 1 : 0)); } END;
    DEF(wcslen) { UNUSED; a.ret(u32(wcslen(a.p<const wchar_t>()))); } END;
    DEF(wcscoll) { UNUSED; auto x = a.p<const wchar_t>(); auto y = a.p<const wchar_t>(); a.ret(u32(wcscmp(x, y))); } END;
    DEF(wcsxfrm) { UNUSED; auto d = a.p<wchar_t>(); auto s = a.p<const wchar_t>(); u32 n = a.u(); size_t l = wcslen(s); if (d && n) wcsncpy(d, s, n); a.ret(u32(l)); } END;
    DEF(wmemchr) { UNUSED; auto s = a.p<const wchar_t>(); wchar_t ch = wchar_t(a.u()); u32 n = a.u(); a.ret(gp(wmemchr(s, ch, n))); } END;
    DEF(wmemcmp) { UNUSED; auto x = a.p<const wchar_t>(); auto y = a.p<const wchar_t>(); u32 n = a.u(); a.ret(u32(wmemcmp(x, y, n))); } END;
    DEF(wmemcpy) { UNUSED; u32 d = a.u(); u32 s = a.u(); u32 n = a.u(); memmove(mem.h(d), mem.h(s), size_t(n) * 4); a.ret(d); } END;
    DEF(wmemmove) { UNUSED; u32 d = a.u(); u32 s = a.u(); u32 n = a.u(); memmove(mem.h(d), mem.h(s), size_t(n) * 4); a.ret(d); } END;
    DEF(wmemset) { UNUSED; u32 d = a.u(); wchar_t ch = wchar_t(a.u()); u32 n = a.u(); wmemset(mem.h<wchar_t>(d), ch, n); a.ret(d); } END;
    // C locale multibyte: bytes map 1:1 below 0x80
    DEF(mbrtowc) {
        UNUSED; wchar_t* pwc = a.p<wchar_t>(); const char* s = a.s(); u32 n = a.u();
        if (!s) { a.ret(0); return; }
        if (n == 0) { a.ret(u32(-2)); return; }
        unsigned char ch = (unsigned char)*s;
        if (pwc) *pwc = ch;
        a.ret(ch ? 1 : 0);
    } END;
    DEF(wcrtomb) { UNUSED; char* s = a.p<char>(); u32 w = a.u(); if (!s) { a.ret(1); return; } if (w > 0xFF) { set_guest_errno(EILSEQ); a.ret(u32(-1)); return; } *s = char(w); a.ret(1); } END;
    DEF(wcsftime) { UNUSED; wchar_t* d = a.p<wchar_t>(); u32 n = a.u(); a.u(); a.u(); if (d && n) d[0] = 0; a.ret(0); } END;
    DEF(getwc) { UNUSED; FILE* f = hf(a.u()); a.ret(f ? u32(getwc(f)) : u32(WEOF)); } END;
    DEF(putwc) { UNUSED; wchar_t w = wchar_t(a.u()); FILE* f = hf(a.u()); a.ret(f ? u32(putwc(w, f)) : u32(WEOF)); } END;
    DEF(ungetwc) { UNUSED; wint_t w = wint_t(a.u()); FILE* f = hf(a.u()); a.ret(f ? u32(ungetwc(w, f)) : u32(WEOF)); } END;
    DEF(setlocale) {
        UNUSED; static u32 C = 0; if (!C) C = mem.strdup("C");
        a.ret(C);
    } END;

    // ---------------- stdio
    DEF(fopen) {
        UNUSED; const char* path = a.s(); const char* mode = a.s();
        FILE* f = fopen(path, mode);
        if (!f) set_guest_errno(errno);
        a.ret(wrap_file(f));
    } END;
    DEF(fdopen) { UNUSED; int fd = a.i(); const char* mode = a.s(); a.ret(wrap_file(fdopen(fd, mode))); } END;
    DEF(freopen) { UNUSED; a.u(); a.u(); u32 g = a.u(); a.ret(g); } END;  // stdio redirection: ignore
    DEF(fclose) {
        UNUSED; u32 g = a.u();
        if (is_std(g)) { a.ret(0); return; }
        FILE* f = hf(g); if (!f) { a.ret(u32(EOF)); return; }
        { std::lock_guard<std::mutex> l(g_file_mu); g_files.erase(g); }
        int r = fclose(f); mem.free(g); a.ret(u32(r));
    } END;
    DEF(fread) {
        UNUSED; u32 buf = a.u(); u32 sz = a.u(); u32 n = a.u(); u32 g = a.u();
        FILE* f = hf(g); if (!f) { a.ret(0); return; }
        size_t r = fread(mem.h(buf), sz, n, f); sync_flags(g, f); a.ret(u32(r));
    } END;
    DEF(fwrite) {
        UNUSED; u32 buf = a.u(); u32 sz = a.u(); u32 n = a.u(); u32 g = a.u();
        if (is_std(g)) { guest_write_std(g, mem.h<char>(buf), size_t(sz) * n); a.ret(n); return; }
        FILE* f = hf(g); if (!f) { a.ret(0); return; }
        a.ret(u32(fwrite(mem.h(buf), sz, n, f)));
    } END;
    DEF(fseek) { UNUSED; u32 g = a.u(); s32 off = a.i(); int wh = a.i(); FILE* f = hf(g); a.ret(f ? u32(fseek(f, off, wh)) : u32(-1)); if (f) sync_flags(g, f); } END;
    DEF(ftell) { UNUSED; FILE* f = hf(a.u()); a.ret(f ? u32(s32(ftell(f))) : u32(-1)); } END;
    DEF(fflush) { UNUSED; u32 g = a.u(); FILE* f = g ? hf(g) : nullptr; if (f) fflush(f); a.ret(0); } END;
    DEF(setvbuf) { UNUSED; a.ret(0); } END;
    DEF(fgets) {
        UNUSED; u32 buf = a.u(); s32 n = a.i(); u32 g = a.u();
        FILE* f = hf(g); if (!f) { a.ret(0); return; }
        char* r = fgets(mem.h<char>(buf), n, f); sync_flags(g, f); a.ret(r ? buf : 0);
    } END;
    DEF(getc) { UNUSED; u32 g = a.u(); FILE* f = hf(g); int r = f ? getc(f) : EOF; if (f) sync_flags(g, f); a.ret(u32(r)); } END;
    DEF(ungetc) { UNUSED; int ch = a.i(); u32 g = a.u(); FILE* f = hf(g); a.ret(f ? u32(ungetc(ch, f)) : u32(EOF)); } END;
    DEF(fputc) {
        UNUSED; int ch = a.i(); u32 g = a.u(); char cc = char(ch);
        if (is_std(g)) { guest_write_std(g, &cc, 1); a.ret(u32(ch & 0xFF)); return; }
        FILE* f = hf(g); a.ret(f ? u32(fputc(ch, f)) : u32(EOF));
    } END;
    DEF(putc) {
        UNUSED; int ch = a.i(); u32 g = a.u(); char cc = char(ch);
        if (is_std(g)) { guest_write_std(g, &cc, 1); a.ret(u32(ch & 0xFF)); return; }
        FILE* f = hf(g); a.ret(f ? u32(fputc(ch, f)) : u32(EOF));
    } END;
    DEF(fputs) {
        UNUSED; const char* s = a.s(); u32 g = a.u();
        if (is_std(g)) { guest_write_std(g, s, strlen(s)); a.ret(1); return; }
        FILE* f = hf(g); a.ret(f ? u32(fputs(s, f)) : u32(EOF));
    } END;
    DEF(puts) { UNUSED; log("[guest] %s", a.s()); a.ret(1); } END;
    DEF(printf) { std::string s = guest_format(c, a.s(), a); guest_write_std(g_sF + FILE_SZ, s.data(), s.size()); a.ret(u32(s.size())); } END;
    DEF(vprintf) { const char* f = a.s(); Args va = Args::from_va(c, a.u()); std::string s = guest_format(c, f, va); guest_write_std(g_sF + FILE_SZ, s.data(), s.size()); a.ret(u32(s.size())); } END;
    DEF(fprintf) {
        u32 g = a.u(); const char* f = a.s(); std::string s = guest_format(c, f, a);
        if (is_std(g)) guest_write_std(g, s.data(), s.size());
        else if (FILE* h = hf(g)) fwrite(s.data(), 1, s.size(), h);
        a.ret(u32(s.size()));
    } END;
    DEF(vfprintf) {
        u32 g = a.u(); const char* f = a.s(); Args va = Args::from_va(c, a.u()); std::string s = guest_format(c, f, va);
        if (is_std(g)) guest_write_std(g, s.data(), s.size());
        else if (FILE* h = hf(g)) fwrite(s.data(), 1, s.size(), h);
        a.ret(u32(s.size()));
    } END;
    DEF(sprintf) { char* d = a.p<char>(); const char* f = a.s(); std::string s = guest_format(c, f, a); memcpy(d, s.c_str(), s.size() + 1); a.ret(u32(s.size())); } END;
    DEF(vsprintf) { char* d = a.p<char>(); const char* f = a.s(); Args va = Args::from_va(c, a.u()); std::string s = guest_format(c, f, va); memcpy(d, s.c_str(), s.size() + 1); a.ret(u32(s.size())); } END;
    DEF(snprintf) {
        char* d = a.p<char>(); u32 n = a.u(); const char* f = a.s(); std::string s = guest_format(c, f, a);
        if (d && n) { size_t k = std::min<size_t>(s.size(), n - 1); memcpy(d, s.data(), k); d[k] = 0; }
        a.ret(u32(s.size()));
    } END;
    DEF(vsnprintf) {
        char* d = a.p<char>(); u32 n = a.u(); const char* f = a.s(); Args va = Args::from_va(c, a.u());
        std::string s = guest_format(c, f, va);
        if (d && n) { size_t k = std::min<size_t>(s.size(), n - 1); memcpy(d, s.data(), k); d[k] = 0; }
        a.ret(u32(s.size()));
    } END;
    DEF(sscanf) { UNUSED; const char* s = a.s(); const char* f = a.s(); a.ret(u32(guest_sscanf(s, f, a))); } END;
    DEF(perror) { UNUSED; const char* s = a.s(); log("[guest perror] %s: %s", s ? s : "", strerror(errno)); } END;
    DEF(remove) { UNUSED; int r = remove(a.s()); errno_out(r); a.ret(u32(r)); } END;

    // ---------------- POSIX I/O
    DEF(open) {
        UNUSED; const char* p = a.s(); int fl = a.i(); int mode = a.i();
        // bionic/arm and linux/x86_64+arm64 share O_* values except O_DIRECTORY/O_NOFOLLOW/O_DIRECT/O_LARGEFILE
        int hfl = fl & ~(0x4000 | 0x8000 | 0x10000 | 0x20000);
        if (fl & 0x4000) hfl |= O_DIRECTORY;
        if (fl & 0x8000) hfl |= O_NOFOLLOW;
        int r = open(p, hfl, mode); errno_out(r); a.ret(u32(r));
    } END;
    DEF(close) { UNUSED; int fd = a.i(); int r = (fd <= 2) ? 0 : close(fd); a.ret(u32(r)); } END;
    DEF(read) { UNUSED; int fd = a.i(); u32 b = a.u(); u32 n = a.u(); ssize_t r = read(fd, mem.h(b), n); errno_out(int(r)); a.ret(u32(s32(r))); } END;
    DEF(write) {
        UNUSED; int fd = a.i(); u32 b = a.u(); u32 n = a.u();
        if (fd == 1 || fd == 2) { guest_write_std(g_sF + u32(fd) * FILE_SZ, mem.h<char>(b), n); a.ret(n); return; }
        ssize_t r = write(fd, mem.h(b), n); errno_out(int(r)); a.ret(u32(s32(r)));
    } END;
    DEF(writev) {
        UNUSED; int fd = a.i(); u32 iov = a.u(); int cnt = a.i();
        std::vector<struct iovec> v(size_t(std::max(cnt, 0)));
        for (int i = 0; i < cnt; i++) { v[i].iov_base = mem.h(mem.r32(iov + 8 * i)); v[i].iov_len = mem.r32(iov + 8 * i + 4); }
        ssize_t r = writev(fd, v.data(), cnt); errno_out(int(r)); a.ret(u32(s32(r)));
    } END;
    DEF(lseek) { UNUSED; int fd = a.i(); s32 off = a.i(); int wh = a.i(); off_t r = lseek(fd, off, wh); errno_out(int(r)); a.ret(u32(s32(r))); } END;
    DEF(fstat) { UNUSED; int fd = a.i(); u32 st = a.u(); struct stat s; int r = fstat(fd, &s); if (r == 0) put_stat(st, s); errno_out(r); a.ret(u32(r)); } END;
    DEF(stat) { UNUSED; const char* p = a.s(); u32 st = a.u(); struct stat s; int r = stat(p, &s); if (r == 0) put_stat(st, s); errno_out(r); a.ret(u32(r)); } END;
    DEF(access) { UNUSED; const char* p = a.s(); int m = a.i(); int r = access(p, m); errno_out(r); a.ret(u32(r)); } END;
    DEF(mkdir) { UNUSED; const char* p = a.s(); u32 m = a.u(); int r = mkdir(p, m); errno_out(r); a.ret(u32(r)); } END;
    DEF(unlink) { UNUSED; int r = unlink(a.s()); errno_out(r); a.ret(u32(r)); } END;
    DEF(chdir) { UNUSED; int r = chdir(a.s()); errno_out(r); a.ret(u32(r)); } END;
    DEF(chmod) { UNUSED; const char* p = a.s(); u32 m = a.u(); int r = chmod(p, m); a.ret(u32(r)); } END;
    DEF(umask) { UNUSED; a.ret(u32(umask(mode_t(a.u())))); } END;
    DEF(fcntl) { UNUSED; int fd = a.i(); int cmd = a.i(); s32 arg = a.i(); int r = (cmd <= 4) ? fcntl(fd, cmd, arg) : 0; a.ret(u32(r)); } END;
    DEF(ioctl) { UNUSED; set_guest_errno(ENOTTY); a.ret(u32(-1)); } END;
    DEF(dup2) { UNUSED; int x = a.i(); int y = a.i(); a.ret(u32(y)); (void)x; } END;
    DEF(getdtablesize) { UNUSED; a.ret(1024); } END;
    DEF(poll) { UNUSED; a.u(); a.u(); int to = a.i(); if (to > 0) usleep(u32(to) * 1000); a.ret(0); } END;
    DEF(select) { UNUSED; a.u(); a.u(); a.u(); a.u(); u32 tv = a.u(); if (tv) usleep(mem.r32(tv) * 1000000u + mem.r32(tv + 4)); a.ret(0); } END;
    DEF(opendir) {
        UNUSED; DIR* d = opendir(a.s());
        if (!d) { set_guest_errno(errno); a.ret(0); return; }
        u32 h = mem.calloc(1, 16); u32 ent = mem.calloc(1, 280);
        std::lock_guard<std::mutex> l(g_dir_mu); g_dirs[h] = {d, ent}; a.ret(h);
    } END;
    DEF(readdir) {
        UNUSED; u32 h = a.u();
        std::pair<DIR*, u32> e;
        { std::lock_guard<std::mutex> l(g_dir_mu); auto it = g_dirs.find(h); if (it == g_dirs.end()) { a.ret(0); return; } e = it->second; }
        struct dirent* de = readdir(e.first);
        if (!de) { a.ret(0); return; }
        u8* p = mem.h(e.second); memset(p, 0, 280);
        u64 ino = de->d_ino; s64 off = de->d_off; u16 rl = 280;
        memcpy(p, &ino, 8); memcpy(p + 8, &off, 8); memcpy(p + 16, &rl, 2); p[18] = de->d_type;
        snprintf(reinterpret_cast<char*>(p + 19), 256, "%s", de->d_name);
        a.ret(e.second);
    } END;
    DEF(closedir) {
        UNUSED; u32 h = a.u(); std::lock_guard<std::mutex> l(g_dir_mu);
        auto it = g_dirs.find(h); if (it == g_dirs.end()) { a.ret(u32(-1)); return; }
        closedir(it->second.first); mem.free(it->second.second); mem.free(h); g_dirs.erase(it); a.ret(0);
    } END;

    // ---------------- time
    DEF(time) { UNUSED; u32 p = a.u(); s32 t = s32(time(nullptr)); if (p) mem.w32(p, u32(t)); a.ret(u32(t)); } END;
    DEF(gettimeofday) {
        UNUSED; u32 tv = a.u(); struct timeval t; gettimeofday(&t, nullptr);
        if (tv) { mem.w32(tv, u32(t.tv_sec)); mem.w32(tv + 4, u32(t.tv_usec)); } a.ret(0);
    } END;
    DEF(clock_gettime) {
        UNUSED; int clk = a.i(); u32 ts = a.u(); struct timespec t; int r = clock_gettime(clk, &t);
        if (r == 0 && ts) { mem.w32(ts, u32(t.tv_sec)); mem.w32(ts + 4, u32(t.tv_nsec)); } a.ret(u32(r));
    } END;
    static thread_local u32 tm_buf = 0;
    DEF(gmtime) { UNUSED; time_t t = s32(mem.r32(a.u())); struct tm r; gmtime_r(&t, &r); if (!tm_buf) tm_buf = mem.calloc(1, 44); put_tm(tm_buf, r); a.ret(tm_buf); } END;
    DEF(localtime) { UNUSED; time_t t = s32(mem.r32(a.u())); struct tm r; localtime_r(&t, &r); if (!tm_buf) tm_buf = mem.calloc(1, 44); put_tm(tm_buf, r); a.ret(tm_buf); } END;
    DEF(gmtime_r) { UNUSED; time_t t = s32(mem.r32(a.u())); u32 out = a.u(); struct tm r; gmtime_r(&t, &r); put_tm(out, r); a.ret(out); } END;
    DEF(strftime) {
        UNUSED; char* d = a.p<char>(); u32 n = a.u(); const char* f = a.s(); u32 tp = a.u();
        struct tm t = get_tm(tp); a.ret(u32(strftime(d, n, f, &t)));
    } END;
    DEF(usleep) { UNUSED; usleep(a.u()); a.ret(0); } END;
    DEF(alarm) { UNUSED; a.ret(0); } END;
    DEF(pause) { UNUSED; a.ret(u32(-1)); } END;

    // ---------------- process / misc
    DEF(abort) { UNUSED; fatal("guest called abort()"); } END;
    DEF(exit) { UNUSED; int code = a.i(); log("guest called exit(%d)", code); _exit(code); } END;
    DEF(__assert2) {
        UNUSED; const char* file = a.s(); int line = a.i(); const char* fn = a.s(); const char* msg = a.s();
        fatal("guest assertion %s:%d %s: %s", file, line, fn, msg);
    } END;
    DEF(__stack_chk_fail) { UNUSED; fatal("guest stack smashing detected"); } END;
    DEF(__errno) { a.ret(c.errno_addr); } END;
    DEF(__cxa_atexit) { UNUSED; a.ret(0); } END;
    DEF(__cxa_finalize) { UNUSED; } END;
    DEF(__gnu_Unwind_Find_exidx) {
        UNUSED; u32 pc = a.u(); u32 pcount = a.u();
        if (pc >= g_game.base && pc < g_game.base + g_game.size) { mem.w32(pcount, g_game.exidx_count); a.ret(g_game.exidx); }
        else { mem.w32(pcount, 0); a.ret(0); }
    } END;
    DEF(getpid) { UNUSED; a.ret(u32(getpid())); } END;
    DEF(getppid) { UNUSED; a.ret(u32(getppid())); } END;
    DEF(getuid) { UNUSED; a.ret(10000); } END;
    DEF(geteuid) { UNUSED; a.ret(10000); } END;
    DEF(getgid) { UNUSED; a.ret(10000); } END;
    DEF(getegid) { UNUSED; a.ret(10000); } END;
    DEF(setuid) { UNUSED; a.ret(0); } END;
    DEF(setgid) { UNUSED; a.ret(0); } END;
    DEF(setsid) { UNUSED; a.ret(u32(-1)); } END;
    DEF(fork) { UNUSED; set_guest_errno(ENOSYS); a.ret(u32(-1)); } END;
    DEF(execl) { UNUSED; set_guest_errno(ENOSYS); a.ret(u32(-1)); } END;
    DEF(waitpid) { UNUSED; set_guest_errno(ECHILD); a.ret(u32(-1)); } END;
    DEF(kill) { UNUSED; a.ret(0); } END;
    DEF(raise) { UNUSED; int s = a.i(); if (s == 6 || s == 11) fatal("guest raise(%d)", s); a.ret(0); } END;
    DEF(bsd_signal) { UNUSED; a.ret(0); } END;
    DEF(sigaction) { UNUSED; a.u(); a.u(); u32 old = a.u(); if (old) memset(mem.h(old), 0, 16); a.ret(0); } END;
    DEF(getenv) { UNUSED; a.ret(0); } END;
    DEF(getpwuid) { UNUSED; a.ret(0); } END;
    DEF(gethostname) { UNUSED; char* b = a.p<char>(); u32 n = a.u(); snprintf(b, n, "localhost"); a.ret(0); } END;
    DEF(getopt) { UNUSED; a.ret(u32(-1)); } END;
    DEF(syslog) { UNUSED; a.u(); std::string s = guest_format(c, a.s(), a); log("[syslog] %s", s.c_str()); } END;
    DEF(openlog) { UNUSED; } END;
    DEF(closelog) { UNUSED; } END;

    // ---------------- setjmp family. Layout (our own): r4-r11, sp, lr
    auto do_setjmp = [](Cpu& c, Args& a) {
        u32 env = a.u();
        for (int i = 0; i < 8; i++) mem.w32(env + 4 * i, c.r(4 + i));
        mem.w32(env + 32, c.r(13)); mem.w32(env + 36, c.r(14));
        a.ret(0);
    };
    reg.add("setjmp", do_setjmp);
    reg.add("sigsetjmp", do_setjmp);
    auto do_longjmp = [](Cpu& c, Args& a) {
        u32 env = a.u(); u32 val = a.u();
        for (int i = 0; i < 8; i++) c.r(4 + i) = mem.r32(env + 4 * i);
        c.r(13) = mem.r32(env + 32);
        u32 lr = mem.r32(env + 36);
        c.r(0) = val ? val : 1;
        c.r(15) = lr & ~1u;
        c.set_cpsr((c.cpsr() & ~0x20u) | ((lr & 1) ? 0x20u : 0u));
    };
    reg.add("longjmp", do_longjmp, true);
    reg.add("siglongjmp", do_longjmp, true);

    // ---------------- math (soft-float ABI: floats in core registers)
    MATH_F1(acosf) MATH_F1(asinf) MATH_F1(ceilf) MATH_F1(cosf) MATH_F1(expf) MATH_F1(floorf) MATH_F1(logf)
    MATH_F1(sinf) MATH_F1(sqrtf) MATH_F1(tanf) MATH_F2(atan2f) MATH_F2(fmodf) MATH_F2(powf)
    MATH_D1(acos) MATH_D1(cos) MATH_D1(exp) MATH_D1(floor) MATH_D1(log) MATH_D1(log10) MATH_D1(round)
    MATH_D1(sin) MATH_D1(sqrt) MATH_D2(atan2) MATH_D2(fmod) MATH_D2(pow)
}
}  // namespace rt
