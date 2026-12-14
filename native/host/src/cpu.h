// Guest threads: one dynarmic A32 JIT per host thread.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>

namespace cpu {
class CP15;

struct Thread final : Dynarmic::A32::UserCallbacks {
    std::unique_ptr<Dynarmic::A32::Jit> jit;
    std::shared_ptr<CP15> cp15;
    uint32_t tls = 0;          // TPIDRURO
    uint32_t tls_rw = 0;       // TPIDRURW
    uint32_t clear_child_tid = 0;
    int tid = 0;
    size_t proc_id = 0;
    uint32_t svc = 0;
    bool svc_pending = false;
    bool exiting = false;

    explicit Thread(size_t code_cache_mb = 32);
    ~Thread() override;

    uint32_t& r(int i) { return jit->Regs()[i]; }
    float s(int i) { float f; uint32_t v = jit->ExtRegs()[i]; std::memcpy(&f, &v, 4); return f; }
    void set_s(int i, float f) { uint32_t v; std::memcpy(&v, &f, 4); jit->ExtRegs()[i] = v; }
    void set_d(int i, double d) { uint64_t v; std::memcpy(&v, &d, 8); jit->ExtRegs()[2 * i] = uint32_t(v); jit->ExtRegs()[2 * i + 1] = uint32_t(v >> 32); }
    // N-th 32-bit argument word (AAPCS core registers, then stack).
    uint32_t arg(int n) { return n < 4 ? r(n) : rd32(r(13) + 4 * (n - 4)); }
    uint32_t rd32(uint32_t a);

    void run();  // runs until the guest thread exits

    // UserCallbacks
    std::uint8_t MemoryRead8(uint32_t a) override;
    std::uint16_t MemoryRead16(uint32_t a) override;
    std::uint32_t MemoryRead32(uint32_t a) override;
    std::uint64_t MemoryRead64(uint32_t a) override;
    void MemoryWrite8(uint32_t a, std::uint8_t v) override;
    void MemoryWrite16(uint32_t a, std::uint16_t v) override;
    void MemoryWrite32(uint32_t a, std::uint32_t v) override;
    void MemoryWrite64(uint32_t a, std::uint64_t v) override;
    bool MemoryWriteExclusive8(uint32_t a, std::uint8_t v, std::uint8_t e) override;
    bool MemoryWriteExclusive16(uint32_t a, std::uint16_t v, std::uint16_t e) override;
    bool MemoryWriteExclusive32(uint32_t a, std::uint32_t v, std::uint32_t e) override;
    bool MemoryWriteExclusive64(uint32_t a, std::uint64_t v, std::uint64_t e) override;
    void InterpreterFallback(uint32_t pc, size_t n) override;
    void CallSVC(std::uint32_t swi) override;
    void ExceptionRaised(uint32_t pc, Dynarmic::A32::Exception e) override;
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1ull << 40; }
};

void init();
Thread* current();
// Create a thread object (not yet running) bound to the calling host thread or to a new one.
std::unique_ptr<Thread> make_thread(size_t code_cache_mb = 32);
void invalidate_code(uint32_t addr, uint32_t len);
int next_tid();
void dump_state(Thread& t);
}  // namespace cpu

// Dispatch an SVC (Linux syscall or runtime call). Defined in dispatch.cpp.
void dispatch_svc(cpu::Thread& t, uint32_t swi);
