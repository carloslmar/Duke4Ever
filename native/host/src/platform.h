#pragma once
#include <cstdint>
#include <filesystem>

namespace plat {
void init();
// Wait while *addr == val, up to timeout_ns (<0: forever). Returns false on timeout.
bool futex_wait(uint32_t* addr, uint32_t val, int64_t timeout_ns);
void futex_wake(uint32_t* addr, int n);
void sleep_ns(int64_t ns);
int64_t monotonic_ns();
int64_t realtime_ns();
std::filesystem::path exe_dir();
std::filesystem::path user_data_dir();   // per-user writable dir for saves/logs
std::filesystem::path temp_dir();
void message_box(const char* title, const char* text);
}
