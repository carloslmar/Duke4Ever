#include "common.h"
#include "cpu.h"
#include "sdl_bridge.h"

void do_syscall(cpu::Thread& t);

#include "platform.h"
#include <cstdlib>

static void dispatch_inner(cpu::Thread& t, uint32_t swi);

void dispatch_svc(cpu::Thread& t, uint32_t swi) {
    static const bool slowlog = std::getenv("DUKE_SLOWLOG") != nullptr;
    if (!slowlog) { dispatch_inner(t, swi); return; }
    uint32_t nr = t.r(7), a0 = t.r(0), a1 = t.r(1), a2 = t.r(2);
    int64_t t0 = plat::monotonic_ns();
    dispatch_inner(t, swi);
    int64_t dt = plat::monotonic_ns() - t0;
    if (dt > 2000000) logf("[%d] slow svc %#x nr=%u (%x %x %x) %.1f ms", t.tid, swi, swi ? 0 : nr, a0, a1, a2, dt / 1e6);
}

static void dispatch_inner(cpu::Thread& t, uint32_t swi) {
    if (swi == 0) { do_syscall(t); return; }
    if (swi >= 0x100000 && swi < 0x200000 && bridge::call_sdl(t, swi - 0x100000)) return;
    if (swi >= 0x200000 && swi < 0x300000 && bridge::call_gl(t, swi - 0x200000)) return;
    cpu::dump_state(t);
    fatal("unknown svc %#x", swi);
}
