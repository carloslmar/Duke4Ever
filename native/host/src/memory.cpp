#include "memory.h"
#include "common.h"
#include "cpu.h"
#include <mutex>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace mem {
uint8_t* g_base = nullptr;

namespace {
constexpr uint64_t RESERVE = (1ull << 32) + 0x10000;
enum : uint8_t { FREE = 0, MAPPED = 1, RESERVED = 2 };
std::vector<uint8_t> pages(1u << 20, FREE);
std::recursive_mutex lock;
uint32_t brk_base = 0, brk_cur = 0;
uint32_t mmap_cursor = MMAP_LO;
std::unordered_map<uint32_t, uint32_t> host_allocs;
uint32_t host_cursor = HOST_LO;

void os_commit(uint32_t a, uint32_t len) {
#ifdef _WIN32
    if (!VirtualAlloc(g_base + a, len, MEM_COMMIT, PAGE_READWRITE))
        fatal("VirtualAlloc commit %08x+%x failed (%lu)", a, len, GetLastError());
#else
    if (mprotect(g_base + a, len, PROT_READ | PROT_WRITE) != 0)
        fatal("mprotect %08x+%x failed", a, len);
#endif
}
void os_decommit(uint32_t a, uint32_t len) {
#ifdef _WIN32
    VirtualFree(g_base + a, len, MEM_DECOMMIT);
#else
    madvise(g_base + a, len, MADV_DONTNEED);
    mprotect(g_base + a, len, PROT_NONE);
#endif
}

// Commit [a, a+len) and make it zero, page by page state aware.
void commit_zero(uint32_t a, uint32_t len) {
    uint32_t p0 = a / PAGE, n = len / PAGE;
    uint32_t i = 0;
    while (i < n) {
        uint32_t j = i;
        bool was = pages[p0 + i] == MAPPED;
        while (j < n && (pages[p0 + j] == MAPPED) == was) j++;
        uint32_t ra = (p0 + i) * PAGE, rl = (j - i) * PAGE;
        if (was) std::memset(g_base + ra, 0, rl);
        else os_commit(ra, rl);
        i = j;
    }
    std::memset(&pages[p0], MAPPED, n);
}
}  // namespace

bool init() {
#ifdef _WIN32
    g_base = static_cast<uint8_t*>(VirtualAlloc(nullptr, RESERVE, MEM_RESERVE, PAGE_NOACCESS));
#else
    void* p = mmap(nullptr, RESERVE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    g_base = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
#endif
    if (!g_base) return false;
    pages[0] = RESERVED;  // keep NULL page unmapped
    for (uint32_t a = HOST_LO; a < HOST_HI; a += PAGE) pages[a / PAGE] = RESERVED;
    for (uint32_t a = STACK_TOP - STACK_SIZE; a < STACK_TOP; a += PAGE) pages[a / PAGE] = RESERVED;
    for (uint64_t a = STACK_TOP; a < (1ull << 32); a += PAGE) pages[a / PAGE] = RESERVED;
    return true;
}

bool is_mapped(uint32_t addr, uint32_t len) {
    uint64_t end = uint64_t(addr) + (len ? len : 1);
    for (uint64_t a = page_down(addr); a < end; a += PAGE)
        if (pages[a / PAGE] != MAPPED) return false;
    return true;
}

uint32_t find_free(uint32_t len, uint32_t lo, uint32_t hi) {
    std::lock_guard g(lock);
    uint32_t n = static_cast<uint32_t>(page_up(len) / PAGE);
    auto scan = [&](uint32_t from, uint32_t to) -> uint32_t {
        uint32_t run = 0;
        for (uint32_t p = from / PAGE; p < to / PAGE; p++) {
            run = pages[p] == FREE ? run + 1 : 0;
            if (run == n) return (p - n + 1) * PAGE;
        }
        return 0;
    };
    return scan(lo, hi);
}

uint32_t map(uint32_t addr, uint32_t len, bool fixed, bool noreplace) {
    std::lock_guard g(lock);
    if (!len) return 0;
    uint64_t plen = page_up(len);
    if (fixed || noreplace) {
        if (addr & (PAGE - 1) || uint64_t(addr) + plen > (1ull << 32)) return 0;
        if (noreplace) {
            for (uint64_t a = addr; a < addr + plen; a += PAGE)
                if (pages[a / PAGE] == MAPPED) return 0;
        }
        commit_zero(addr, static_cast<uint32_t>(plen));
        cpu::invalidate_code(addr, static_cast<uint32_t>(plen));
        return addr;
    }
    uint32_t a = 0;
    if (addr && addr >= MMAP_LO && addr + plen <= MMAP_HI) {
        a = addr;
        for (uint64_t x = addr; x < addr + plen; x += PAGE)
            if (pages[x / PAGE] != FREE) { a = 0; break; }
    }
    if (!a) a = find_free(static_cast<uint32_t>(plen), mmap_cursor, MMAP_HI);
    if (!a) a = find_free(static_cast<uint32_t>(plen), MMAP_LO, MMAP_HI);
    if (!a) return 0;
    commit_zero(a, static_cast<uint32_t>(plen));
    mmap_cursor = a + static_cast<uint32_t>(plen);
    return a;
}

void unmap(uint32_t addr, uint32_t len) {
    std::lock_guard g(lock);
    uint64_t end = page_up(uint64_t(addr) + len);
    uint64_t run = 0;  // start of the current run of mapped pages
    auto flush = [&](uint64_t upto) {
        if (run < upto) os_decommit(static_cast<uint32_t>(run), static_cast<uint32_t>(upto - run));
    };
    run = end;
    for (uint64_t a = page_down(addr); a < end; a += PAGE) {
        uint8_t& st = pages[a / PAGE];
        if (st != MAPPED) { flush(a); run = end; continue; }
        if (run == end) run = a;
        bool reserved_zone = (a >= HOST_LO && a < HOST_HI) || (a >= brk_base && a < brk_base + BRK_SIZE);
        st = reserved_zone ? RESERVED : FREE;
    }
    flush(end);
    cpu::invalidate_code(page_down(addr), static_cast<uint32_t>(end - page_down(addr)));
    if (addr < mmap_cursor && addr >= MMAP_LO) mmap_cursor = page_down(addr);
}

void brk_init(uint32_t end) {
    std::lock_guard g(lock);
    brk_base = brk_cur = static_cast<uint32_t>(page_up(end));
    for (uint64_t a = brk_base; a < uint64_t(brk_base) + BRK_SIZE; a += PAGE)
        if (pages[a / PAGE] == FREE) pages[a / PAGE] = RESERVED;
}

uint32_t brk(uint32_t nb) {
    std::lock_guard g(lock);
    if (nb < brk_base || nb > brk_base + BRK_SIZE) return brk_cur;
    uint32_t have = static_cast<uint32_t>(page_up(brk_cur)), want = static_cast<uint32_t>(page_up(nb));
    if (want > have) {
        // commit only pages that are not mapped yet
        for (uint32_t a = have; a < want; a += PAGE) {
            if (pages[a / PAGE] != MAPPED) { os_commit(a, PAGE); pages[a / PAGE] = MAPPED; }
        }
    }
    brk_cur = nb;
    return brk_cur;
}

uint32_t host_alloc(uint32_t len) {
    std::lock_guard g(lock);
    uint32_t plen = static_cast<uint32_t>(page_up(len ? len : 1));
    uint32_t n = plen / PAGE;
    auto scan = [&](uint32_t from) -> uint32_t {
        uint32_t run = 0;
        for (uint32_t p = from / PAGE; p < HOST_HI / PAGE; p++) {
            run = pages[p] == RESERVED ? run + 1 : 0;
            if (run == n) return (p - n + 1) * PAGE;
        }
        return 0;
    };
    uint32_t a = scan(host_cursor);
    if (!a) a = scan(HOST_LO);
    if (!a) fatal("runtime guest heap exhausted (%u bytes)", len);
    os_commit(a, plen);
    std::memset(&pages[a / PAGE], MAPPED, n);
    host_allocs[a] = plen;
    host_cursor = a + plen;
    return a;
}

void host_free(uint32_t addr) {
    std::lock_guard g(lock);
    auto it = host_allocs.find(addr);
    if (it == host_allocs.end()) return;
    os_decommit(addr, it->second);
    std::memset(&pages[addr / PAGE], RESERVED, it->second / PAGE);
    if (addr < host_cursor) host_cursor = addr;
    host_allocs.erase(it);
}

uint32_t host_strdup(const char* s) {
    // Small strings come from a bump arena that is never freed.
    static std::mutex m;
    static uint32_t arena = 0, used = 0;
    constexpr uint32_t ARENA = 0x10000;
    std::lock_guard g(m);
    uint32_t n = static_cast<uint32_t>(std::strlen(s)) + 1;
    if (n > ARENA / 4) {
        uint32_t a = host_alloc(n);
        std::memcpy(gp(a), s, n);
        return a;
    }
    if (!arena || used + n > ARENA) { arena = host_alloc(ARENA); used = 0; }
    uint32_t a = arena + used;
    std::memcpy(gp(a), s, n);
    used += (n + 7) & ~7u;
    return a;
}
}  // namespace mem
