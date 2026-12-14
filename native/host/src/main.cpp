// duke12: runs the Evercade ARM build of Duke Nukem 1+2 Remastered natively on the PC.
#define SDL_MAIN_HANDLED
#include "common.h"
#include "cpu.h"
#include "fs.h"
#include "loader.h"
#include "memory.h"
#include "platform.h"
#include "sdl_bridge.h"
#include <SDL.h>
#include <cstdarg>
#include <cstdlib>
#include <fstream>
#include <mutex>

int g_verbose = 0;
namespace {
std::mutex g_log_lock;
FILE* g_logfile = nullptr;
bool g_console = true;
}

void logf(const char* fmt, ...) {
    char buf[8192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::lock_guard g(g_log_lock);
    if (g_console) { fputs(buf, stderr); fputc('\n', stderr); }
    if (g_logfile) { fputs(buf, g_logfile); fputc('\n', g_logfile); fflush(g_logfile); }
}

void fatal(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    logf("fatal: %s", buf);
    plat::message_box("Duke Nukem 1+2", buf);
    std::_Exit(1);
}

void runtime_shutdown(int code) {
    logf("game exited with code %d", code);
    bridge::shutdown();
    if (g_logfile) fclose(g_logfile);
    std::_Exit(code);
}

int main(int argc, char** argv) {
    plat::init();
    namespace fsys = std::filesystem;
    fsys::path base = plat::exe_dir();
    fsys::path root = base / "rootfs";
    std::vector<std::string> extra;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--verbose") g_verbose = 1;
        else if (a == "--rootfs" && i + 1 < argc) root = u8p(argv[++i]);
        else extra.push_back(a);
    }
    if (const char* v = std::getenv("DUKE_VERBOSE")) g_verbose = std::atoi(v);

    fsys::path data = plat::user_data_dir();
    std::error_code ec;
    fsys::create_directories(data, ec);
#ifdef _WIN32
    g_logfile = _wfopen((data / "last-run.log").wstring().c_str(), L"w");
#else
    g_logfile = fopen((data / "last-run.log").c_str(), "w");
#endif
#ifdef _WIN32
    g_console = std::getenv("DUKE_CONSOLE") != nullptr;
#endif

    if (!fsys::exists(root / "uranium" / "RigelEngine")) {
        fatal("Game files not found.\n\nExpected %s.\nBuild the port with build_port.py from your cartridge dump.",
              pstr(root / "uranium" / "RigelEngine").c_str());
    }
    if (!mem::init()) fatal("could not reserve the 4 GiB guest address space");
    gfs::init(root, data / "home", plat::temp_dir());
    cpu::init();
    bridge::init();
    logf("rootfs: %s", pstr(root).c_str());
    logf("saves:  %s", pstr(data / "home").c_str());

    LoadedElf exe, interp;
    std::string err;
    if (!load_elf("/uranium/RigelEngine", exe, err)) fatal("%s", err.c_str());
    if (exe.interp.empty()) fatal("RigelEngine has no ELF interpreter");
    if (!load_elf(exe.interp, interp, err)) fatal("%s", err.c_str());
    mem::brk_init(exe.end);

    std::vector<std::string> gargv = {"/uranium/RigelEngine", "/uranium"};
    for (auto& a : extra) gargv.push_back(a);
    std::vector<std::string> genv = {
        "HOME=/home", "USER=duke", "PATH=/usr/bin:/bin", "LANG=C.UTF-8", "LD_LIBRARY_PATH=/lib/arm-linux-gnueabihf:/lib",
        "XDG_RUNTIME_DIR=/tmp", "SDL_GAMECONTROLLERCONFIG_FILE=/gamecontrollerdb.txt"};
    uint32_t sp = build_stack(exe, interp, gargv, genv);
    if (gfs::chdir("/uranium") != 0) fatal("cannot enter /uranium");

    auto t = cpu::make_thread(128);
    t->tid = 1000;
    t->r(13) = sp;
    uint32_t entry = interp.entry;
    t->jit->SetCpsr(0x10 | ((entry & 1) ? 0x20 : 0));
    t->r(15) = entry & ~1u;
    t->jit->SetFpscr(0);
    logf("starting game (interp at %08x, entry %08x)", interp.base, entry);
    t->run();
    // The main guest thread called exit() without exit_group.
    runtime_shutdown(0);
}
