#include "loader.h"
#include "common.h"
#include "fs.h"
#include "memory.h"
#include <fstream>
#include <random>

namespace {
#pragma pack(push, 1)
struct Ehdr { uint8_t ident[16]; uint16_t type, machine; uint32_t version, entry, phoff, shoff, flags; uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx; };
struct Phdr { uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align; };
#pragma pack(pop)
constexpr uint32_t PT_LOAD = 1, PT_INTERP = 3, PT_PHDR = 6;
}

bool load_elf(const std::string& gpath, LoadedElf& out, std::string& err) {
    auto hp = gfs::host_path(gpath);
    std::ifstream f(hp, std::ios::binary);
    if (!f) { err = "cannot open " + pstr(hp); return false; }
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), {});
    if (d.size() < sizeof(Ehdr) || std::memcmp(d.data(), "\x7f" "ELF\x01\x01", 6) != 0) { err = gpath + ": not a 32-bit ELF"; return false; }
    Ehdr eh; std::memcpy(&eh, d.data(), sizeof eh);
    if (eh.machine != 40) { err = gpath + ": not an ARM ELF"; return false; }
    std::vector<Phdr> ph(eh.phnum);
    for (int i = 0; i < eh.phnum; i++) std::memcpy(&ph[i], d.data() + eh.phoff + i * eh.phentsize, sizeof(Phdr));

    uint32_t lo = 0xffffffff, hi = 0;
    for (auto& p : ph) if (p.type == PT_LOAD) { lo = std::min(lo, mem::page_down(p.vaddr)); hi = std::max(hi, uint32_t(mem::page_up(p.vaddr + p.memsz))); }
    if (lo >= hi) { err = gpath + ": no loadable segments"; return false; }

    uint32_t base = 0;
    if (eh.type == 3) {  // ET_DYN: pick a free range
        base = mem::find_free(hi - lo, mem::MMAP_LO, mem::MMAP_HI);
        if (!base) { err = "out of address space"; return false; }
        base -= lo;
    }
    for (auto& p : ph) {
        if (p.type == PT_LOAD) {
            uint32_t a = mem::page_down(base + p.vaddr);
            uint32_t e = uint32_t(mem::page_up(base + p.vaddr + p.memsz));
            if (!mem::map(a, e - a, true, false)) { err = "cannot map segment"; return false; }
            if (p.offset + p.filesz > d.size()) { err = gpath + ": truncated"; return false; }
            std::memcpy(gp(base + p.vaddr), d.data() + p.offset, p.filesz);
        } else if (p.type == PT_INTERP) {
            out.interp.assign(reinterpret_cast<const char*>(d.data() + p.offset), strnlen(reinterpret_cast<const char*>(d.data() + p.offset), p.filesz));
        } else if (p.type == PT_PHDR) {
            out.phdr = base + p.vaddr;
        }
    }
    if (!out.phdr) {
        for (auto& p : ph) if (p.type == PT_LOAD && p.offset == 0) out.phdr = base + p.vaddr + eh.phoff;
    }
    out.base = base;
    out.entry = base + eh.entry;
    out.phnum = eh.phnum;
    out.phent = eh.phentsize;
    out.end = base + hi;
    return true;
}

uint32_t build_stack(const LoadedElf& exe, const LoadedElf& interp, const std::vector<std::string>& argv,
                     const std::vector<std::string>& envp) {
    uint32_t lo = mem::STACK_TOP - mem::STACK_SIZE;
    mem::map(lo, mem::STACK_SIZE, true, false);
    uint32_t sp = mem::STACK_TOP - 16;
    auto push_str = [&](const std::string& s) { sp -= uint32_t(s.size() + 1); std::memcpy(gp(sp), s.c_str(), s.size() + 1); return sp; };
    std::vector<uint32_t> av, ev;
    uint32_t execfn = push_str(argv.empty() ? "/uranium/RigelEngine" : argv[0]);
    for (auto& a : argv) av.push_back(push_str(a));
    for (auto& e : envp) ev.push_back(push_str(e));
    uint32_t platform = push_str("v7l");
    sp &= ~15u;
    sp -= 16;
    uint32_t rnd = sp;
    std::random_device rd;
    for (int i = 0; i < 16; i += 4) wr<uint32_t>(rnd + i, rd());

    constexpr uint32_t HWCAP = 1 | 2 | 4 | 16 | 64 | 128 | 4096 | 8192 | 32768 | 65536 | 131072 | 262144 | 524288;
    std::vector<std::pair<uint32_t, uint32_t>> aux = {
        {3, exe.phdr}, {4, exe.phent}, {5, exe.phnum}, {6, 4096}, {7, interp.base}, {8, 0}, {9, exe.entry},
        {11, 1000}, {12, 1000}, {13, 1000}, {14, 1000}, {16, HWCAP}, {26, 0}, {17, 100}, {15, platform},
        {23, 0}, {25, rnd}, {31, execfn}, {0, 0}};
    std::vector<uint32_t> v;
    v.push_back(uint32_t(av.size()));
    for (auto a : av) v.push_back(a);
    v.push_back(0);
    for (auto e : ev) v.push_back(e);
    v.push_back(0);
    for (auto& [k, val] : aux) { v.push_back(k); v.push_back(val); }
    sp -= uint32_t(v.size() * 4);
    sp &= ~7u;
    for (size_t i = 0; i < v.size(); i++) wr<uint32_t>(sp + uint32_t(i * 4), v[i]);
    return sp;
}
