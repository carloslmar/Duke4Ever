#include "cpu.h"
#include "common.h"
#include "memory.h"
#include <dynarmic/interface/A32/coprocessor.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <mutex>
#include <set>
#include <vector>

using namespace Dynarmic;

namespace cpu {
namespace {
constexpr size_t MAX_THREADS = 64;
std::unique_ptr<ExclusiveMonitor> g_monitor;
std::mutex g_threads_lock;
std::set<Thread*> g_threads;
std::vector<bool> g_proc_ids(MAX_THREADS, false);
std::atomic<int> g_tid{1000};
thread_local Thread* t_current = nullptr;

uint64_t noop_cb(void*, uint32_t, uint32_t) { return 0; }
}  // namespace

// CP15: user TLS registers and the legacy barrier operations.
class CP15 final : public A32::Coprocessor {
public:
    explicit CP15(Thread* t) : t_(t) {}
    std::optional<Callback> CompileInternalOperation(bool, unsigned, A32::CoprocReg, A32::CoprocReg, A32::CoprocReg, unsigned) override { return std::nullopt; }
    CallbackOrAccessOneWord CompileSendOneWord(bool two, unsigned opc1, A32::CoprocReg CRn, A32::CoprocReg CRm, unsigned opc2) override {
        if (!two && opc1 == 0 && CRn == A32::CoprocReg::C7) return Callback{&noop_cb, std::nullopt};  // ISB/DSB/DMB
        if (!two && opc1 == 0 && CRn == A32::CoprocReg::C13 && CRm == A32::CoprocReg::C0 && opc2 == 2) return &t_->tls_rw;
        return std::monostate{};
    }
    CallbackOrAccessTwoWords CompileSendTwoWords(bool, unsigned, A32::CoprocReg) override { return std::monostate{}; }
    CallbackOrAccessOneWord CompileGetOneWord(bool two, unsigned opc1, A32::CoprocReg CRn, A32::CoprocReg CRm, unsigned opc2) override {
        if (!two && opc1 == 0 && CRn == A32::CoprocReg::C13 && CRm == A32::CoprocReg::C0) {
            if (opc2 == 3) return &t_->tls;
            if (opc2 == 2) return &t_->tls_rw;
        }
        return std::monostate{};
    }
    CallbackOrAccessTwoWords CompileGetTwoWords(bool, unsigned, A32::CoprocReg) override { return std::monostate{}; }
    std::optional<Callback> CompileLoadWords(bool, bool, A32::CoprocReg, std::optional<std::uint8_t>) override { return std::nullopt; }
    std::optional<Callback> CompileStoreWords(bool, bool, A32::CoprocReg, std::optional<std::uint8_t>) override { return std::nullopt; }
private:
    Thread* t_;
};

void init() { g_monitor = std::make_unique<ExclusiveMonitor>(MAX_THREADS); }
Thread* current() { return t_current; }
int next_tid() { return g_tid++; }

Thread::Thread(size_t code_cache_mb) {
    {
        std::lock_guard g(g_threads_lock);
        size_t i = 0;
        while (i < MAX_THREADS && g_proc_ids[i]) i++;
        if (i == MAX_THREADS) fatal("too many guest threads");
        g_proc_ids[i] = true;
        proc_id = i;
    }
    cp15 = std::make_shared<CP15>(this);
    A32::UserConfig c;
    c.callbacks = this;
    c.processor_id = proc_id;
    c.global_monitor = g_monitor.get();
    c.fastmem_pointer = reinterpret_cast<uintptr_t>(mem::g_base);
    c.recompile_on_fastmem_failure = true;
    c.enable_cycle_counting = false;
    c.coprocessors[15] = cp15;
    c.code_cache_size = code_cache_mb * 1024 * 1024;
    c.define_unpredictable_behaviour = true;
    jit = std::make_unique<A32::Jit>(c);
    std::lock_guard g(g_threads_lock);
    g_threads.insert(this);
}

Thread::~Thread() {
    std::lock_guard g(g_threads_lock);
    g_threads.erase(this);
    g_monitor->ClearProcessor(proc_id);
    g_proc_ids[proc_id] = false;
}

std::unique_ptr<Thread> make_thread(size_t code_cache_mb) { return std::make_unique<Thread>(code_cache_mb); }

void invalidate_code(uint32_t addr, uint32_t len) {
    std::lock_guard g(g_threads_lock);
    for (Thread* t : g_threads) t->jit->InvalidateCacheRange(addr, len);
}

void Thread::run() {
    t_current = this;
    while (!exiting) {
        jit->Run();
        if (svc_pending) {
            svc_pending = false;
            dispatch_svc(*this, svc);
        }
    }
    t_current = nullptr;
}

uint32_t Thread::rd32(uint32_t a) {
    if (!mem::is_mapped(a, 4)) { dump_state(*this); fatal("bad stack read at %08x", a); }
    return rd<uint32_t>(a);
}

void dump_state(Thread& t) {
    auto& R = t.jit->Regs();
    logf("guest state (tid %d): cpsr=%08x", t.tid, t.jit->Cpsr());
    for (int i = 0; i < 16; i += 4)
        logf("  r%-2d=%08x r%-2d=%08x r%-2d=%08x r%-2d=%08x", i, R[i], i + 1, R[i + 1], i + 2, R[i + 2], i + 3, R[i + 3]);
}

#define FAULT(kind, a) do { dump_state(*this); fatal("guest %s fault at address %08x (pc %08x)", kind, a, jit->Regs()[15]); } while (0)
#define CHECK(a, n, kind) if (!mem::is_mapped(a, n)) FAULT(kind, a)
std::uint8_t Thread::MemoryRead8(uint32_t a) { CHECK(a, 1, "read"); return rd<uint8_t>(a); }
std::uint16_t Thread::MemoryRead16(uint32_t a) { CHECK(a, 2, "read"); return rd<uint16_t>(a); }
std::uint32_t Thread::MemoryRead32(uint32_t a) { CHECK(a, 4, "read"); return rd<uint32_t>(a); }
std::uint64_t Thread::MemoryRead64(uint32_t a) { CHECK(a, 8, "read"); return rd<uint64_t>(a); }
void Thread::MemoryWrite8(uint32_t a, std::uint8_t v) { CHECK(a, 1, "write"); wr(a, v); }
void Thread::MemoryWrite16(uint32_t a, std::uint16_t v) { CHECK(a, 2, "write"); wr(a, v); }
void Thread::MemoryWrite32(uint32_t a, std::uint32_t v) { CHECK(a, 4, "write"); wr(a, v); }
void Thread::MemoryWrite64(uint32_t a, std::uint64_t v) { CHECK(a, 8, "write"); wr(a, v); }

template<class T> static bool cas(uint32_t a, T v, T e) {
    return __atomic_compare_exchange_n(reinterpret_cast<T*>(gp(a)), &e, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
bool Thread::MemoryWriteExclusive8(uint32_t a, std::uint8_t v, std::uint8_t e) { CHECK(a, 1, "write"); return cas(a, v, e); }
bool Thread::MemoryWriteExclusive16(uint32_t a, std::uint16_t v, std::uint16_t e) { CHECK(a, 2, "write"); return cas(a, v, e); }
bool Thread::MemoryWriteExclusive32(uint32_t a, std::uint32_t v, std::uint32_t e) { CHECK(a, 4, "write"); return cas(a, v, e); }
bool Thread::MemoryWriteExclusive64(uint32_t a, std::uint64_t v, std::uint64_t e) { CHECK(a, 8, "write"); return cas(a, v, e); }

void Thread::InterpreterFallback(uint32_t pc, size_t n) {
    dump_state(*this);
    fatal("unsupported ARM instruction at %08x (%zu)", pc, n);
}

void Thread::CallSVC(std::uint32_t swi) {
    svc = swi;
    svc_pending = true;
    jit->HaltExecution();
}

void Thread::ExceptionRaised(uint32_t pc, A32::Exception e) {
    using E = A32::Exception;
    switch (e) {
    case E::Yield: case E::WaitForEvent: case E::WaitForInterrupt: case E::SendEvent: case E::SendEventLocal:
    case E::PreloadData: case E::PreloadDataWithIntentToWrite: case E::PreloadInstruction:
        return;
    default:
        dump_state(*this);
        fatal("guest exception %d at %08x (insn %08x)", int(e), pc, mem::is_mapped(pc, 4) ? rd<uint32_t>(pc) : 0);
    }
}
}  // namespace cpu
