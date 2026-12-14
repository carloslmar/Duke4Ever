// Shared helpers for the duke12 host runtime.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace mem {
extern uint8_t* g_base;  // host address of guest address 0
}

// Guest address -> host pointer (no translation of NULL).
inline uint8_t* gp(uint32_t a) { return mem::g_base + a; }
// Guest address -> host pointer, NULL stays NULL.
inline void* gptr(uint32_t a) { return a ? mem::g_base + a : nullptr; }
inline const char* gstr(uint32_t a) { return a ? reinterpret_cast<const char*>(mem::g_base + a) : nullptr; }
inline uint32_t to_guest(const void* p) {
    return p ? static_cast<uint32_t>(static_cast<const uint8_t*>(p) - mem::g_base) : 0;
}
template<class T> inline T rd(uint32_t a) { T v; std::memcpy(&v, gp(a), sizeof v); return v; }
template<class T> inline void wr(uint32_t a, T v) { std::memcpy(gp(a), &v, sizeof v); }

void logf(const char* fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 1, 2)))
#endif
    ;
[[noreturn]] void fatal(const char* fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 1, 2)))
#endif
    ;
extern int g_verbose;
#define VLOG(...) do { if (g_verbose) logf(__VA_ARGS__); } while (0)
