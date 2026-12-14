#pragma once
#include <cstdint>
#include "cpu.h"

namespace bridge {
void init();
void shutdown();
// Runtime call by id (0x100000 + n); returns false if out of range.
bool call_sdl(cpu::Thread& t, uint32_t n);
bool call_gl(cpu::Thread& t, uint32_t n);
uint32_t intern(const char* s);  // runtime-owned guest copy of a host string
}
