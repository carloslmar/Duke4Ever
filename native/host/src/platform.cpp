#include "platform.h"
#include "common.h"
#include "fs.h"
#include <chrono>
#include <cstdlib>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#include <timeapi.h>
#else
#include <climits>
#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace plat {
#ifdef _WIN32
static HANDLE g_timer_flag_probe = nullptr;
static thread_local HANDLE t_timer = nullptr;
#endif

void init() {
#ifdef _WIN32
    timeBeginPeriod(1);
    SetConsoleOutputCP(CP_UTF8);
#endif
}

bool futex_wait(uint32_t* addr, uint32_t val, int64_t timeout_ns) {
#ifdef _WIN32
    DWORD ms = INFINITE;
    if (timeout_ns >= 0) ms = DWORD((timeout_ns + 999999) / 1000000);
    if (__atomic_load_n(addr, __ATOMIC_SEQ_CST) != val) return true;
    if (!WaitOnAddress(addr, &val, 4, ms)) return GetLastError() != ERROR_TIMEOUT;
    return true;
#else
    timespec ts, *tp = nullptr;
    if (timeout_ns >= 0) { ts.tv_sec = timeout_ns / 1000000000; ts.tv_nsec = timeout_ns % 1000000000; tp = &ts; }
    long r = syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, val, tp, nullptr, 0);
    return !(r < 0 && errno == ETIMEDOUT);
#endif
}

void futex_wake(uint32_t* addr, int n) {
#ifdef _WIN32
    if (n == 1) WakeByAddressSingle(addr);
    else WakeByAddressAll(addr);
#else
    syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, n, nullptr, nullptr, 0);
#endif
}

void sleep_ns(int64_t ns) {
    if (ns <= 0) { std::this_thread::yield(); return; }
#ifdef _WIN32
    if (!t_timer) {
        t_timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /*HIGH_RESOLUTION*/, TIMER_ALL_ACCESS);
        if (!t_timer) t_timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    }
    LARGE_INTEGER due;
    due.QuadPart = -(ns / 100);
    if (due.QuadPart == 0) due.QuadPart = -1;
    if (t_timer && SetWaitableTimer(t_timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(t_timer, INFINITE);
    else Sleep(DWORD(ns / 1000000));
#else
    timespec ts{ns / 1000000000, ns % 1000000000};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
#endif
}

int64_t monotonic_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
int64_t realtime_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::filesystem::path exe_dir() {
#ifdef _WIN32
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, DWORD(std::size(buf)));
    return std::filesystem::path(std::wstring(buf, n)).parent_path();
#else
    return std::filesystem::canonical("/proc/self/exe").parent_path();
#endif
}

std::filesystem::path user_data_dir() {
    if (const char* d = std::getenv("DUKE12_DATA")) return u8p(d);
#ifdef _WIN32
    PWSTR p = nullptr;
    std::filesystem::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p))) out = std::filesystem::path(p) / L"Duke12";
    CoTaskMemFree(p);
    if (out.empty()) out = exe_dir() / "userdata";
    return out;
#else
    return exe_dir() / "userdata";
#endif
}

std::filesystem::path temp_dir() {
    std::error_code ec;
    auto t = std::filesystem::temp_directory_path(ec);
    return (ec ? exe_dir() : t) / "duke12-tmp";
}

void message_box(const char* title, const char* text) {
#ifdef _WIN32
    int n1 = MultiByteToWideChar(CP_UTF8, 0, title, -1, nullptr, 0), n2 = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    std::wstring t(n1, 0), x(n2, 0);
    MultiByteToWideChar(CP_UTF8, 0, title, -1, t.data(), n1);
    MultiByteToWideChar(CP_UTF8, 0, text, -1, x.data(), n2);
    MessageBoxW(nullptr, x.c_str(), t.c_str(), MB_OK | MB_ICONERROR);
#else
    fprintf(stderr, "%s: %s\n", title, text);
#endif
}
}  // namespace plat
