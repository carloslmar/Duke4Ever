// Guest 32-bit address space, backed by one 4 GiB host reservation.
#pragma once
#include <cstdint>

namespace mem {
constexpr uint32_t PAGE = 0x1000;
constexpr uint32_t MMAP_LO = 0x40000000, MMAP_HI = 0xC0000000;
constexpr uint32_t HOST_LO = 0xC0000000, HOST_HI = 0xE0000000;  // runtime-owned allocations
constexpr uint32_t STACK_TOP = 0xF0000000, STACK_SIZE = 0x01000000;
constexpr uint32_t BRK_SIZE = 0x20000000;

inline uint32_t page_down(uint32_t a) { return a & ~(PAGE - 1); }
inline uint64_t page_up(uint64_t a) { return (a + PAGE - 1) & ~uint64_t(PAGE - 1); }

bool init();
// Linux-style mmap of anonymous zeroed memory. Returns the address or 0 on failure.
uint32_t map(uint32_t addr, uint32_t len, bool fixed, bool noreplace);
void unmap(uint32_t addr, uint32_t len);
bool is_mapped(uint32_t addr, uint32_t len = 1);
// Find a free range of len bytes in [lo, hi) without mapping it.
uint32_t find_free(uint32_t len, uint32_t lo, uint32_t hi);

void brk_init(uint32_t end);
uint32_t brk(uint32_t newbrk);

// Runtime-owned guest memory (strings, surfaces, buffers handed to the guest).
uint32_t host_alloc(uint32_t len);
void host_free(uint32_t addr);
uint32_t host_strdup(const char* s);   // never freed
}
