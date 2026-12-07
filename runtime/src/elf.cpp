// Minimal ELF32/ARM shared-object loader into guest memory.
#include "rt.h"
#include <elf.h>
#include <cxxabi.h>
#include <map>
#include <cstdlib>

namespace rt {
Module g_game;

static u32 missing_stub(const std::string& name) {
    // Unknown import: create a thunk that aborts with the symbol name when called.
    return reg.add(name, [name](Cpu&, Args&) { fatal("unimplemented import called: %s", name.c_str()); });
}

bool load_elf(const std::vector<u8>& f, Module& m) {
    if (f.size() < sizeof(Elf32_Ehdr)) return false;
    auto eh = reinterpret_cast<const Elf32_Ehdr*>(f.data());
    if (memcmp(eh->e_ident, ELFMAG, 4) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS32 || eh->e_machine != EM_ARM) {
        log("not an ARM ELF32 file"); return false;
    }
    auto ph = reinterpret_cast<const Elf32_Phdr*>(f.data() + eh->e_phoff);
    u32 lo = 0xFFFFFFFF, hi = 0;
    for (int i = 0; i < eh->e_phnum; i++) if (ph[i].p_type == PT_LOAD) {
        lo = std::min(lo, ph[i].p_vaddr & ~0xFFFu);
        hi = std::max(hi, ph[i].p_vaddr + ph[i].p_memsz);
    }
    m.base = layout::LIB_BASE - lo;
    m.size = hi - lo;
    mem.map(layout::LIB_BASE, m.size);
    u32 dyn_va = 0, dyn_sz = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        const auto& p = ph[i];
        if (p.p_type == PT_LOAD) {
            memcpy(mem.h(m.base + p.p_vaddr), f.data() + p.p_offset, p.p_filesz);
            if (p.p_memsz > p.p_filesz) memset(mem.h(m.base + p.p_vaddr + p.p_filesz), 0, p.p_memsz - p.p_filesz);
        } else if (p.p_type == PT_DYNAMIC) { dyn_va = p.p_vaddr; dyn_sz = p.p_memsz; }
        else if (p.p_type == PT_ARM_EXIDX) { m.exidx = m.base + p.p_vaddr; m.exidx_count = p.p_memsz / 8; }
    }
    if (!dyn_va) { log("no PT_DYNAMIC"); return false; }

    u32 symtab = 0, strtab = 0, rel = 0, relsz = 0, jmprel = 0, pltrelsz = 0, hash = 0;
    u32 init_array = 0, init_arraysz = 0, init_fn = 0;
    for (auto d = mem.h<Elf32_Dyn>(m.base + dyn_va); d->d_tag != DT_NULL; d++) {
        u32 v = d->d_un.d_val;
        switch (d->d_tag) {
        case DT_SYMTAB: symtab = m.base + v; break;
        case DT_STRTAB: strtab = m.base + v; break;
        case DT_REL: rel = m.base + v; break;
        case DT_RELSZ: relsz = v; break;
        case DT_JMPREL: jmprel = m.base + v; break;
        case DT_PLTRELSZ: pltrelsz = v; break;
        case DT_HASH: hash = m.base + v; break;
        case DT_INIT_ARRAY: init_array = m.base + v; break;
        case DT_INIT_ARRAYSZ: init_arraysz = v; break;
        case DT_INIT: init_fn = m.base + v; break;
        }
    }
    (void)dyn_sz;
    if (!symtab || !strtab || !hash) { log("missing dynamic tables"); return false; }
    u32 nsyms = mem.r32(hash + 4);  // nchain == number of symbols
    auto syms = mem.h<Elf32_Sym>(symtab);
    auto name_of = [&](u32 i) { return std::string(mem.str(strtab + syms[i].st_name)); };

    for (u32 i = 1; i < nsyms; i++) {
        if (syms[i].st_shndx != SHN_UNDEF && syms[i].st_value)
            m.exports[name_of(i)] = m.base + syms[i].st_value;
    }

    std::unordered_map<u32, u32> resolved;  // sym index -> address
    auto resolve = [&](u32 si) -> u32 {
        auto it = resolved.find(si);
        if (it != resolved.end()) return it->second;
        const auto& s = syms[si];
        u32 a = 0;
        std::string n = name_of(si);
        if (s.st_shndx != SHN_UNDEF) a = m.base + s.st_value;
        else if (auto d = reg.data_syms.find(n); d != reg.data_syms.end()) a = d->second;
        else if (u32 t = reg.thunk_for(n)) a = t;
        else if (ELF32_ST_BIND(s.st_info) == STB_WEAK) a = 0;
        else { m.missing_imports.push_back(n); a = missing_stub(n); }
        resolved[si] = a;
        return a;
    };
    auto apply = [&](u32 table, u32 size) {
        for (u32 off = 0; off < size; off += 8) {
            u32 r_off = mem.r32(table + off), info = mem.r32(table + off + 4);
            u32 type = ELF32_R_TYPE(info), si = ELF32_R_SYM(info);
            u32 where = m.base + r_off;
            switch (type) {
            case R_ARM_NONE: break;
            case R_ARM_RELATIVE: mem.w32(where, mem.r32(where) + m.base); break;
            case R_ARM_ABS32: mem.w32(where, mem.r32(where) + resolve(si)); break;
            case R_ARM_GLOB_DAT:
            case R_ARM_JUMP_SLOT: mem.w32(where, resolve(si)); break;
            default: fatal("unsupported relocation type %u at %08x", type, r_off);
            }
        }
    };
    if (rel) apply(rel, relsz);
    if (jmprel) apply(jmprel, pltrelsz);

    if (init_fn) m.init_array.push_back(init_fn);
    for (u32 i = 0; i < init_arraysz / 4; i++) {
        u32 fn = mem.r32(init_array + 4 * i);
        if (fn && fn != 0xFFFFFFFF) m.init_array.push_back(fn);
    }
    log("loaded ELF: base=%08x size=%x syms=%u exports=%zu init=%zu missing_imports=%zu",
        m.base, m.size, nsyms, m.exports.size(), m.init_array.size(), m.missing_imports.size());
    return true;
}

std::string symbolize(u32 a) {
    static std::map<u32, const std::string*> by_addr;
    static std::mutex mu;
    std::lock_guard<std::mutex> l(mu);
    if (by_addr.empty()) for (auto& [n, v] : g_game.exports) by_addr[v & ~1u] = &n;
    char head[48];
    if (!g_game.size || a < g_game.base || a >= g_game.base + g_game.size) { snprintf(head, sizeof head, "%08x", a); return head; }
    snprintf(head, sizeof head, "lib+0x%06x", a - g_game.base);
    auto it = by_addr.upper_bound(a);
    if (it == by_addr.begin()) return head;
    --it;
    int st = 0; char* dm = abi::__cxa_demangle(it->second->c_str(), nullptr, nullptr, &st);
    std::string name = (st == 0 && dm) ? dm : *it->second; free(dm);
    char off[24]; snprintf(off, sizeof off, "+0x%x", a - it->first);
    return std::string(head) + " " + name + off;
}

void override_guest(u32 entry, const std::string& name, HleFn fn, bool deferred) {
    u32 thunk = reg.add(name, std::move(fn), deferred);
    if (entry & 1) {                       // Thumb entry: "bx pc" into an ARM "ldr pc,[pc,#-4]; .word thunk"
        u32 e = entry & ~1u;
        u32 arm = (e + 4) & ~3u;
        *mem.h<u16>(e) = 0x4778;           // bx pc
        if (arm == e + 4) *mem.h<u16>(e + 2) = 0x46C0;  // nop (mov r8, r8)
        mem.w32(arm, 0xE51FF004);          // ldr pc, [pc, #-4]
        mem.w32(arm + 4, thunk);
    } else {
        mem.w32(entry, 0xE51FF004);
        mem.w32(entry + 4, thunk);
    }
}
}  // namespace rt
