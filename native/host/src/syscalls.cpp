// Linux ARM EABI system calls, implemented on the host.
#include "common.h"
#include "cpu.h"
#include "fs.h"
#include "memory.h"
#include "platform.h"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <random>
#include <set>
#include <thread>

void runtime_shutdown(int code);  // main.cpp

namespace {
using cpu::Thread;
constexpr int MAIN_PID = 1000;

int64_t ts32_ns(uint32_t a) { return int64_t(rd<int32_t>(a)) * 1000000000 + rd<int32_t>(a + 4); }
int64_t ts64_ns(uint32_t a) { return rd<int64_t>(a) * 1000000000 + int64_t(rd<int64_t>(a + 8)); }

int64_t clock_ns(uint32_t clk) {
    return (clk == 0 || clk == 5 || clk == 8) ? plat::realtime_ns() : plat::monotonic_ns();
}

void write_stat64(uint32_t a, const gfs::Stat& st) {
    std::memset(gp(a), 0, 104);
    uint32_t mode = st.is_dir ? 0040755 : st.is_chr ? 0020666 : 0100755;
    wr<uint64_t>(a + 0, 0x803);
    wr<uint32_t>(a + 12, uint32_t(st.ino));
    wr<uint32_t>(a + 16, mode);
    wr<uint32_t>(a + 20, 1);
    wr<uint32_t>(a + 24, 1000);
    wr<uint32_t>(a + 28, 1000);
    wr<int64_t>(a + 48, int64_t(st.size));
    wr<uint32_t>(a + 56, 4096);
    wr<uint64_t>(a + 64, (st.size + 511) / 512);
    for (int off : {72, 80, 88}) wr<uint32_t>(a + off, uint32_t(st.mtime));
    wr<uint64_t>(a + 96, st.ino);
}

void write_statx(uint32_t a, const gfs::Stat& st) {
    std::memset(gp(a), 0, 256);
    uint16_t mode = st.is_dir ? 0040755 : st.is_chr ? 0020666 : 0100755;
    wr<uint32_t>(a + 0, 0x7ff);
    wr<uint32_t>(a + 4, 4096);
    wr<uint32_t>(a + 16, 1);
    wr<uint32_t>(a + 20, 1000);
    wr<uint32_t>(a + 24, 1000);
    wr<uint16_t>(a + 28, mode);
    wr<uint64_t>(a + 32, st.ino);
    wr<uint64_t>(a + 40, st.size);
    wr<uint64_t>(a + 48, (st.size + 511) / 512);
    for (int off : {64, 80, 96, 112}) wr<int64_t>(a + off, st.mtime);
    wr<uint32_t>(a + 136, 8);
    wr<uint32_t>(a + 140, 3);
}

// ---- futex ----
int futex(Thread& t, uint32_t uaddr, uint32_t op, uint32_t val, uint32_t tsp, uint32_t uaddr2, uint32_t val3, bool ts64) {
    if (!mem::is_mapped(uaddr, 4)) return -lx::L_EFAULT;
    uint32_t* p = reinterpret_cast<uint32_t*>(gp(uaddr));
    int cmd = op & 127;
    bool realtime = op & 256;
    switch (cmd) {
    case 0: case 9: {  // WAIT / WAIT_BITSET
        int64_t timeout = -1;
        if (tsp) {
            int64_t v = ts64 ? ts64_ns(tsp) : ts32_ns(tsp);
            if (cmd == 9) v -= realtime ? plat::realtime_ns() : plat::monotonic_ns();  // absolute
            timeout = std::max<int64_t>(v, 0);
        }
        if (__atomic_load_n(p, __ATOMIC_SEQ_CST) != val) return -lx::L_EAGAIN;
        if (timeout == 0) return -lx::L_ETIMEDOUT;
        return plat::futex_wait(p, val, timeout) ? 0 : -lx::L_ETIMEDOUT;
    }
    case 1: case 10:  // WAKE / WAKE_BITSET
        plat::futex_wake(p, int(val));
        return int(std::min<uint32_t>(val, 1));
    case 3: case 4: {  // REQUEUE / CMP_REQUEUE: wake everybody; waiters re-check their condition
        if (cmd == 4 && __atomic_load_n(p, __ATOMIC_SEQ_CST) != val3) return -lx::L_EAGAIN;
        plat::futex_wake(p, 0x7fffffff);
        if (uaddr2 && mem::is_mapped(uaddr2, 4)) plat::futex_wake(reinterpret_cast<uint32_t*>(gp(uaddr2)), 0x7fffffff);
        return 1;
    }
    case 5: {  // WAKE_OP
        if (!mem::is_mapped(uaddr2, 4)) return -lx::L_EFAULT;
        uint32_t* p2 = reinterpret_cast<uint32_t*>(gp(uaddr2));
        uint32_t opn = (val3 >> 28) & 7, cmp = (val3 >> 24) & 15, oparg = (val3 >> 12) & 0xfff, cmparg = val3 & 0xfff;
        if ((val3 >> 31) & 1) oparg = 1u << oparg;
        uint32_t old = __atomic_load_n(p2, __ATOMIC_SEQ_CST), nv;
        do {
            switch (opn) { case 0: nv = oparg; break; case 1: nv = old + oparg; break; case 2: nv = old | oparg; break;
                           case 3: nv = old & ~oparg; break; default: nv = old ^ oparg; }
        } while (!__atomic_compare_exchange_n(p2, &old, nv, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
        int32_t o = int32_t(old), c = int32_t(cmparg);
        bool hit = cmp == 0 ? o == c : cmp == 1 ? o != c : cmp == 2 ? o < c : cmp == 3 ? o <= c : cmp == 4 ? o > c : o >= c;
        plat::futex_wake(p, int(val));
        if (hit) plat::futex_wake(p2, int(tsp));
        return 1;
    }
    default:
        logf("futex op %u not supported", op);
        return -lx::L_ENOSYS;
    }
}

// ---- threads ----
int do_clone(Thread& t) {
    uint32_t flags = t.r(0), stack = t.r(1), ptid = t.r(2), tls = t.r(3), ctid = t.r(4);
    constexpr uint32_t L_CLONE_VM = 0x100, L_CLONE_THREAD = 0x10000, L_CLONE_SETTLS = 0x80000, L_CLONE_PARENT_SETTID = 0x100000,
                       L_CLONE_CHILD_CLEARTID = 0x200000, L_CLONE_CHILD_SETTID = 0x1000000;
    if (!(flags & L_CLONE_VM) || !(flags & L_CLONE_THREAD)) {
        logf("clone without L_CLONE_VM|L_CLONE_THREAD (flags %08x) is not supported", flags);
        return -lx::L_ENOSYS;
    }
    int tid = cpu::next_tid();
    if (flags & L_CLONE_PARENT_SETTID) wr<uint32_t>(ptid, tid);
    if (flags & L_CLONE_CHILD_SETTID) wr<uint32_t>(ctid, tid);
    auto regs = t.jit->Regs();
    auto ext = t.jit->ExtRegs();
    uint32_t cpsr = t.jit->Cpsr(), fpscr = t.jit->Fpscr();
    uint32_t child_tls = (flags & L_CLONE_SETTLS) ? tls : t.tls;
    uint32_t clear_tid = (flags & L_CLONE_CHILD_CLEARTID) ? ctid : 0;
    std::atomic<bool> ready{false};
    std::thread([=, &ready] {
        auto th = cpu::make_thread();
        th->tid = tid;
        th->jit->Regs() = regs;
        th->jit->ExtRegs() = ext;
        th->jit->SetCpsr(cpsr);
        th->jit->SetFpscr(fpscr);
        th->r(0) = 0;
        if (stack) th->r(13) = stack;
        th->tls = child_tls;
        th->clear_child_tid = clear_tid;
        ready = true;
        th->run();
    }).detach();
    while (!ready) std::this_thread::yield();
    return tid;
}

void thread_exit(Thread& t) {
    if (t.clear_child_tid && mem::is_mapped(t.clear_child_tid, 4)) {
        __atomic_store_n(reinterpret_cast<uint32_t*>(gp(t.clear_child_tid)), 0u, __ATOMIC_SEQ_CST);
        plat::futex_wake(reinterpret_cast<uint32_t*>(gp(t.clear_child_tid)), 0x7fffffff);
    }
    t.exiting = true;
}

// ---- memory ----
int32_t do_mmap(uint32_t addr, uint32_t len, uint32_t prot, uint32_t flags, int fd, uint64_t off) {
    (void)prot;
    constexpr uint32_t MAP_FIXED = 0x10, MAP_ANON = 0x20, MAP_FIXED_NOREPLACE = 0x100000;
    if (!len) return -lx::L_EINVAL;
    bool fixed = flags & MAP_FIXED, noreplace = flags & MAP_FIXED_NOREPLACE;
    if (!(flags & MAP_ANON) && !gfs::valid(fd)) return -lx::L_EBADF;
    uint32_t a = mem::map(addr, len, fixed, noreplace);
    if (!a) return noreplace ? -lx::L_EEXIST : -lx::L_ENOMEM;
    if (!(flags & MAP_ANON)) {
        int64_t n = gfs::pread(fd, gp(a), len, int64_t(off));
        if (n < 0) { mem::unmap(a, len); return int32_t(n); }
        cpu::invalidate_code(a, len);
    }
    return int32_t(a);
}

int32_t do_mremap(uint32_t old, uint32_t olen, uint32_t nlen, uint32_t flags) {
    olen = uint32_t(mem::page_up(olen));
    nlen = uint32_t(mem::page_up(nlen));
    if (nlen <= olen) { if (nlen < olen) mem::unmap(old + nlen, olen - nlen); return int32_t(old); }
    if (mem::map(old + olen, nlen - olen, false, true)) return int32_t(old);
    if (!(flags & 1)) return -lx::L_ENOMEM;
    uint32_t a = mem::map(0, nlen, false, false);
    if (!a) return -lx::L_ENOMEM;
    std::memcpy(gp(a), gp(old), olen);
    mem::unmap(old, olen);
    return int32_t(a);
}

std::set<uint32_t> g_warned;
std::mutex g_warn_lock;
int32_t unknown(uint32_t nr) {
    std::lock_guard g(g_warn_lock);
    if (g_warned.insert(nr).second) logf("unimplemented syscall %u (%#x)", nr, nr);
    return -lx::L_ENOSYS;
}
}  // namespace

void do_syscall(Thread& t) {
    uint32_t nr = t.r(7);
    uint32_t a0 = t.r(0), a1 = t.r(1), a2 = t.r(2), a3 = t.r(3), a4 = t.r(4), a5 = t.r(5);
    int64_t res = 0;
    auto S = [](uint32_t a) { return gstr(a); };
    switch (nr) {
    case 1: thread_exit(t); return;                                       // exit
    case 248: runtime_shutdown(int(a0)); return;                          // exit_group
    case 3: res = gfs::read(int(a0), gptr(a1), a2); break;                // read
    case 4: res = gfs::write(int(a0), gptr(a1), a2); break;               // write
    case 5: res = gfs::open(lx::L_AT_FDCWD, S(a0), int(a1), int(a2)); break;  // open
    case 322: res = gfs::open(int(a0), S(a1), int(a2), int(a3)); break;   // openat
    case 6: res = gfs::close(int(a0)); break;                             // close
    case 19: res = gfs::lseek(int(a0), int32_t(a1), int(a2)); break;      // lseek
    case 140: {                                                           // _llseek
        int64_t r = gfs::lseek(int(a0), int64_t((uint64_t(a1) << 32) | a2), int(a4));
        if (r >= 0) { wr<int64_t>(a3, r); res = 0; } else res = r;
        break;
    }
    case 180: res = gfs::pread(int(a0), gptr(a1), a2, int64_t((uint64_t(a5) << 32) | a4)); break;  // pread64
    case 145: case 146: {                                                 // readv / writev
        int64_t total = 0;
        for (uint32_t i = 0; i < a2; i++) {
            uint32_t b = rd<uint32_t>(a1 + i * 8), l = rd<uint32_t>(a1 + i * 8 + 4);
            if (!l) continue;
            int64_t r = nr == 145 ? gfs::read(int(a0), gptr(b), l) : gfs::write(int(a0), gptr(b), l);
            if (r < 0) { if (!total) total = r; break; }
            total += r;
            if (uint32_t(r) < l) break;
        }
        res = total;
        break;
    }
    case 195: case 196: case 197: case 327: case 397: {                   // stat64 lstat64 fstat64 fstatat64 statx
        gfs::Stat st;
        int r;
        uint32_t buf;
        if (nr == 197) { r = gfs::fstat(int(a0), st); buf = a1; }
        else if (nr == 195 || nr == 196) { r = gfs::stat(lx::L_AT_FDCWD, S(a0), st, false); buf = a1; }
        else if (nr == 327) { r = gfs::stat(int(a0), S(a1), st, a3 & 0x1000); buf = a2; }
        else { r = gfs::stat(int(a0), S(a1), st, a2 & 0x1000); buf = a4; }
        if (r == 0) { if (nr == 397) write_statx(buf, st); else write_stat64(buf, st); }
        res = r;
        break;
    }
    case 217: res = gfs::getdents64(int(a0), gp(a1), a2); break;          // getdents64
    case 33: res = gfs::access(lx::L_AT_FDCWD, S(a0)); break;               // access
    case 334: case 439: res = gfs::access(int(a0), S(a1)); break;         // faccessat(2)
    case 183: {                                                           // getcwd
        std::string c = gfs::getcwd();
        if (c.size() + 1 > a1) { res = -lx::L_ERANGE; break; }
        std::memcpy(gp(a0), c.c_str(), c.size() + 1);
        res = int64_t(c.size() + 1);
        break;
    }
    case 12: res = gfs::chdir(S(a0)); break;                              // chdir
    case 39: res = gfs::mkdir(lx::L_AT_FDCWD, S(a0)); break;                // mkdir
    case 323: res = gfs::mkdir(int(a0), S(a1)); break;                    // mkdirat
    case 10: res = gfs::unlink(lx::L_AT_FDCWD, S(a0), false); break;        // unlink
    case 40: res = gfs::unlink(lx::L_AT_FDCWD, S(a0), true); break;         // rmdir
    case 328: res = gfs::unlink(int(a0), S(a1), a2 & 0x200); break;       // unlinkat
    case 38: res = gfs::rename(lx::L_AT_FDCWD, S(a0), lx::L_AT_FDCWD, S(a1)); break;  // rename
    case 329: case 382: res = gfs::rename(int(a0), S(a1), int(a2), S(a3)); break; // renameat(2)
    case 85: res = gfs::readlink(lx::L_AT_FDCWD, S(a0), reinterpret_cast<char*>(gp(a1)), a2); break;
    case 332: res = gfs::readlink(int(a0), S(a1), reinterpret_cast<char*>(gp(a2)), a3); break;
    case 41: res = gfs::dup(int(a0)); break;
    case 63: res = gfs::dup2(int(a0), int(a1)); break;
    case 358: res = gfs::dup2(int(a0), int(a1)); break;
    case 55: case 221: {                                                  // fcntl(64)
        switch (a1) {
        case 0: case 1030: res = gfs::dup(int(a0), int(a2)); break;
        case 1: case 2: res = gfs::valid(int(a0)) ? 0 : -lx::L_EBADF; break;
        case 3: res = gfs::fcntl_getfl(int(a0)); break;
        default: res = 0;
        }
        break;
    }
    case 54: res = (a1 == 0x5421) ? 0 : -lx::L_ENOTTY; break;               // ioctl
    case 93: res = gfs::ftruncate(int(a0), int32_t(a1)); break;
    case 194: res = gfs::ftruncate(int(a0), int64_t((uint64_t(a3) << 32) | a2)); break;
    case 118: case 148: res = gfs::fsync(int(a0)); break;                 // fsync / fdatasync
    case 348: case 412: case 60: res = nr == 60 ? 022 : 0; break;         // utimensat, umask
    case 45: res = mem::brk(a0); break;                                   // brk
    case 192: res = do_mmap(a0, a1, a2, a3, int(a4), uint64_t(a5) * 4096); break;  // mmap2
    case 91: mem::unmap(a0, a1); res = 0; break;                          // munmap
    case 125: case 220: case 150: case 151: case 152: case 153: res = 0; break;  // mprotect madvise mlock...
    case 163: res = do_mremap(a0, a1, a2, a3); break;                     // mremap
    case 120: res = do_clone(t); break;                                   // clone
    case 435: res = -lx::L_ENOSYS; break;                                   // clone3
    case 240: case 422: res = futex(t, a0, a1, a2, a3, a4, a5, nr == 422); break;
    case 256: t.clear_child_tid = a0; res = t.tid; break;                 // set_tid_address
    case 338: res = 0; break;                                             // set_robust_list
    case 398: case 389: res = -lx::L_ENOSYS; break;                         // rseq, membarrier
    case 20: res = MAIN_PID; break;                                       // getpid
    case 64: res = 1; break;                                              // getppid
    case 224: res = t.tid; break;                                         // gettid
    case 199: case 200: case 201: case 202: res = 1000; break;            // get[e]uid32/get[e]gid32
    case 37: case 238: case 268: {                                        // kill / tkill / tgkill
        uint32_t sig = nr == 268 ? a2 : a1;
        if (sig == 6 || sig == 11 || sig == 4 || sig == 9 || sig == 15) {
            cpu::dump_state(t);
            fatal("the game aborted (signal %u)", sig);
        }
        res = 0;
        break;
    }
    case 174: if (a2) std::memset(gp(a2), 0, 20); res = 0; break;         // rt_sigaction
    case 175: if (a2) std::memset(gp(a2), 0, std::min<uint32_t>(a3, 128)); res = 0; break;  // rt_sigprocmask
    case 186: res = 0; break;                                             // sigaltstack
    case 158: std::this_thread::yield(); res = 0; break;                  // sched_yield
    case 241: res = 0; break;                                             // sched_setaffinity
    case 242: {                                                           // sched_getaffinity
        unsigned n = std::clamp(std::thread::hardware_concurrency(), 1u, 32u);
        uint32_t bytes = std::min<uint32_t>(a1, 4);
        std::memset(gp(a2), 0, a1);
        uint32_t mask = n >= 32 ? 0xffffffffu : (1u << n) - 1;
        std::memcpy(gp(a2), &mask, bytes);
        res = 4;
        break;
    }
    case 154: case 155: case 156: case 157: case 159: case 160: res = 0; break;  // sched params
    case 384: {                                                           // getrandom
        static std::mt19937 rng{std::random_device{}()};
        static std::mutex m;
        std::lock_guard g(m);
        for (uint32_t i = 0; i < a1; i++) gp(a0)[i] = uint8_t(rng());
        res = a1;
        break;
    }
    case 191: wr<uint32_t>(a1, a0 == 3 ? 8u << 20 : a0 == 7 ? 1024 : 0xffffffff);  // ugetrlimit
              wr<uint32_t>(a1 + 4, a0 == 7 ? 4096 : 0xffffffff); res = 0; break;
    case 369:                                                             // prlimit64
        if (a3) {
            wr<uint64_t>(a3, a1 == 3 ? 8ull << 20 : a1 == 7 ? 1024 : ~0ull);
            wr<uint64_t>(a3 + 8, a1 == 7 ? 4096 : ~0ull);
        }
        res = 0;
        break;
    case 263: case 403: case 264: case 406: {                             // clock_gettime(64) / getres
        bool getres = nr == 264 || nr == 406;
        bool b64 = nr == 403 || nr == 406;
        if (!a1) { res = 0; break; }
        int64_t ns = getres ? 1 : clock_ns(a0);
        if (b64) { wr<int64_t>(a1, ns / 1000000000); wr<int64_t>(a1 + 8, ns % 1000000000); }
        else { wr<int32_t>(a1, int32_t(ns / 1000000000)); wr<int32_t>(a1 + 4, int32_t(ns % 1000000000)); }
        res = 0;
        break;
    }
    case 78: {                                                            // gettimeofday
        int64_t ns = plat::realtime_ns();
        if (a0) { wr<int32_t>(a0, int32_t(ns / 1000000000)); wr<int32_t>(a0 + 4, int32_t(ns / 1000 % 1000000)); }
        if (a1) { wr<uint32_t>(a1, 0); wr<uint32_t>(a1 + 4, 0); }
        res = 0;
        break;
    }
    case 162: plat::sleep_ns(ts32_ns(a0)); if (a1) { wr<uint32_t>(a1, 0); wr<uint32_t>(a1 + 4, 0); } res = 0; break;
    case 265: case 407: {                                                 // clock_nanosleep(64)
        int64_t ns = nr == 407 ? ts64_ns(a2) : ts32_ns(a2);
        if (a1 & 1) ns -= clock_ns(a0);
        plat::sleep_ns(ns);
        res = 0;
        break;
    }
    case 122: {                                                           // uname
        const char* f[] = {"Linux", "evercade", "5.10.0", "#1 SMP PREEMPT", "armv7l", "(none)"};
        std::memset(gp(a0), 0, 65 * 6);
        for (int i = 0; i < 6; i++) std::strcpy(reinterpret_cast<char*>(gp(a0 + 65 * i)), f[i]);
        res = 0;
        break;
    }
    case 116: {                                                           // sysinfo
        std::memset(gp(a0), 0, 64);
        wr<uint32_t>(a0 + 0, uint32_t(plat::monotonic_ns() / 1000000000));
        wr<uint32_t>(a0 + 16, 0x80000000u);
        wr<uint32_t>(a0 + 20, 0x40000000u);
        wr<uint16_t>(a0 + 40, 10);
        wr<uint32_t>(a0 + 52, 1);
        res = 0;
        break;
    }
    case 172: res = 0; break;                                             // prctl
    case 168: case 336: case 414: res = 0; break;                         // poll / ppoll
    case 281: res = -lx::L_EAFNOSUPPORT; break;                             // socket
    case 0xf0002: cpu::invalidate_code(a0, a1 - a0); res = 0; break;      // cacheflush
    case 0xf0005: t.tls = a0; res = 0; break;                             // set_tls
    case 0xf0006: res = t.tls; break;                                     // get_tls
    default: res = unknown(nr);
    }
    VLOG("[%d] syscall %u(%x, %x, %x, %x) = %lld", t.tid, nr, a0, a1, a2, a3, (long long)res);
    t.r(0) = uint32_t(res);
}
