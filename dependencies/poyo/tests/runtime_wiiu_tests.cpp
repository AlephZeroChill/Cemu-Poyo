// Wii U (POYO_WIIU=1) 4 GiB flat virtual address space backend & runtime regression tests.
// Exercises AArch64 and x86-64 parity on:
//   1. 4 GiB window mask (0xFFFFFFFF) + kFetchBase == 0 dispatch via kDispatchOffset (-322 MiB)
//   2. High-address (> 1 GiB / > 2 GiB) StoreGuard, GStoreRun, dcbz, and 0xFFFFFFFF wrap fallback
//   3. Guarded fused PsqPackF64 slow-path guest-address recovery under both directStores=false and true
//   4. enableQuantum preemption (host exit and SetQuantumHandler in-place yield preserving call stack)
#include "harness.h"
#include "ppc_enc.h"
#include "runtime_test_util.h"

#include "base/base.h"
#include "mem/guest_memory.h"
#include "mem/layout.h"
#include "poyo/engine.h"
#include "poyo/state.h"

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#if POYO_WIIU

using poyo::ExitKind;
using poyo::GuestMemory;
using poyo::State;
using poyo::isa::Opcode;
using rt_test::Asm;
using rt_test::r0;
using rt_test::r1;
using rt_test::r3;
using rt_test::r4;
using rt_test::r5;
using rt_test::r6;

namespace {

void WriteProgram(poyo::Engine& engine, const Asm& a) {
    std::vector<uint32_t> raw(a.words().size());
    for (size_t i = 0; i < a.words().size(); ++i) raw[i] = poyo::Bswap32(a.words()[i]);
    engine.Write(a.org(), raw.data(), raw.size() * 4);
}

uint32_t ReadBe32(const GuestMemory& mem, uint32_t addr) {
    uint32_t v = 0;
    std::memcpy(&v, mem.base() + addr, sizeof(v));
    return poyo::Bswap32(v);
}

void WriteBe32(GuestMemory& mem, uint32_t addr, uint32_t val) {
    const uint32_t be = poyo::Bswap32(val);
    std::memcpy(mem.base() + addr, &be, sizeof(be));
}

State NewWiiuState(uint32_t sp = 0x10008000u) {
    State s{};
    s.gpr[1] = sp;
    return s;
}

std::unique_ptr<GuestMemory> MakeWiiuMemory() {
    std::string err;
    auto mem = GuestMemory::Create(&err);
    if (!mem) return nullptr;
    if (!mem->MapRegion(0x02000000u, 0x00010000u, &err)) return nullptr;  // code
    if (!mem->MapRegion(0x10000000u, 0x00010000u, &err)) return nullptr;  // MEM2 + stack
    if (!mem->MapRegion(0x40000000u, 0x00010000u, &err)) return nullptr;  // bit-30 set
    if (!mem->MapRegion(0xF4000000u, 0x00010000u, &err)) return nullptr;  // MEM1 (bits 30+31 set)
    return mem;
}

TEST(Wiiu_FlatDispatchAndFetchBounds) {
    for (bool directStores : {false, true}) {
        auto mem = MakeWiiuMemory();
        REQUIRE(mem != nullptr);
        poyo::EngineOptions opt;
        opt.externalMemory = mem.get();
        opt.jit = true;
        opt.directStores = directStores;
        std::string err;
        auto engine = poyo::Engine::Create(opt, &err);
        REQUIRE(engine != nullptr);

        constexpr uint32_t kMain = 0x02001000u;
        constexpr uint32_t kHelper = 0x02001100u;
        constexpr uint32_t kIndirect = 0x02001200u;
        {
            Asm a(kHelper);
            a.addi(r3, r3, 7);
            a.blr();
            a.Finish();
            WriteProgram(*engine, a);
        }
        {
            Asm a(kIndirect);
            a.addi(r3, r3, 35);
            a.blr();
            a.Finish();
            WriteProgram(*engine, a);
        }
        {
            Asm a(kMain);
            a.Prologue();
            a.blTo(kHelper);
            a.LoadImm(r4, kIndirect);
            a.mtctr(r4);
            a.bctrl();
            a.Epilogue();
            a.Finish();
            WriteProgram(*engine, a);
        }

        State s = NewWiiuState();
        s.gpr[3] = 0;
        const poyo::RunResult res = engine->Call(s, kMain);
        CHECK(res.kind == ExitKind::Returned);
        CHECK_EQ(s.gpr[3], 42u);

        // Indirect branch to an unfetchable Wii U address (>= 0x10000000) must exit Invalid cleanly.
        constexpr uint32_t kBadJump = 0x02001300u;
        {
            Asm a(kBadJump);
            a.LoadImm(r4, 0x10000000u);
            a.mtctr(r4);
            a.bctr();
            a.Finish();
            WriteProgram(*engine, a);
        }
        State s2 = NewWiiuState();
        const poyo::RunResult bad = engine->Call(s2, kBadJump);
        CHECK(bad.kind == ExitKind::Invalid);
        CHECK_EQ(s2.pc, 0x10000000u);
    }
}

TEST(Wiiu_HighAddressStoreGuardDcbzAndWrap) {
    for (bool directStores : {false, true}) {
        auto mem = MakeWiiuMemory();
        REQUIRE(mem != nullptr);
        std::string err;
        // Map 64 KiB (Windows allocation granularity) around the 4 GiB boundary so a wrapping grouped store
        // crosses 0xFFFFFFFF -> 0x00000000 on Windows, macOS, and Linux.
        REQUIRE(mem->MapRegion(0x00000000u, 0x00010000u, &err));
        REQUIRE(mem->MapRegion(0xFFFF0000u, 0x00010000u, &err));

        poyo::EngineOptions opt;
        opt.externalMemory = mem.get();
        opt.jit = true;
        opt.directStores = directStores;
        auto engine = poyo::Engine::Create(opt, &err);
        REQUIRE(engine != nullptr);

        // Function: writes 4 consecutive words at 0(r3)..12(r3) (forms a StoreGuard + GStoreRun),
        // then dcbz at 0(r4).
        constexpr uint32_t kFn = 0x02002000u;
        {
            Asm a(kFn);
            a.LoadImm(r5, 0x11223344u);
            a.stw(r5, 0, r3);
            a.addi(r5, r5, 1);
            a.stw(r5, 4, r3);
            a.addi(r5, r5, 1);
            a.stw(r5, 8, r3);
            a.addi(r5, r5, 1);
            a.stw(r5, 12, r3);
            a.Word(poyo_test::ppc::XForm(Opcode::Dcbz, 0, 0, r4));
            a.blr();
            a.Finish();
            WriteProgram(*engine, a);
        }

        for (uint32_t base : {0x10002000u, 0x40002000u, 0xF4002000u}) {
            const uint32_t dcbzAddr = base + 0x100u;
            std::memset(mem->base() + dcbzAddr, 0xAA, 32);
            State s = NewWiiuState();
            s.gpr[3] = base;
            s.gpr[4] = dcbzAddr;
            const poyo::RunResult res = engine->Call(s, kFn);
            CHECK(res.kind == ExitKind::Returned);
            CHECK_EQ(ReadBe32(*mem, base + 0), 0x11223344u);
            CHECK_EQ(ReadBe32(*mem, base + 4), 0x11223345u);
            CHECK_EQ(ReadBe32(*mem, base + 8), 0x11223346u);
            CHECK_EQ(ReadBe32(*mem, base + 12), 0x11223347u);
            for (uint32_t off = 0; off < 32; off += 4) CHECK_EQ(ReadBe32(*mem, dcbzAddr + off), 0u);
            if (!directStores) {
                CHECK_EQ(mem->DirtyMap()[base >> poyo::layout::kDirtyShift], 1u);
                CHECK_EQ(mem->DirtyMap()[dcbzAddr >> poyo::layout::kDirtyShift], 1u);
            }
        }

        // Under directStores=false, a grouped store wrapping across 0xFFFFFFFF -> 0x00000000 must take the
        // StoreGuard fail path (bit 32 overflow check) and write both sides of the 4 GiB boundary cleanly.
        if (!directStores) {
            WriteBe32(*mem, 0xFFFFFFF8u, 0u);
            WriteBe32(*mem, 0xFFFFFFFCu, 0u);
            WriteBe32(*mem, 0x00000000u, 0u);
            WriteBe32(*mem, 0x00000004u, 0u);
            State s = NewWiiuState();
            s.gpr[3] = 0xFFFFFFF8u;
            s.gpr[4] = 0x10002200u;
            const poyo::RunResult res = engine->Call(s, kFn);
            CHECK(res.kind == ExitKind::Returned);
            CHECK_EQ(ReadBe32(*mem, 0xFFFFFFF8u), 0x11223344u);
            CHECK_EQ(ReadBe32(*mem, 0xFFFFFFFCu), 0x11223345u);
            CHECK_EQ(ReadBe32(*mem, 0x00000000u), 0x11223346u);
            CHECK_EQ(ReadBe32(*mem, 0x00000004u), 0x11223347u);
        }
    }
}

TEST(Wiiu_GuardedFusedPsqPackSlowPathWritesExactGuestAddress) {
    for (bool directStores : {false, true}) {
        auto mem = MakeWiiuMemory();
        REQUIRE(mem != nullptr);
        poyo::EngineOptions opt;
        opt.externalMemory = mem.get();
        opt.jit = true;
        opt.directStores = directStores;
        std::string err;
        auto engine = poyo::Engine::Create(opt, &err);
        REQUIRE(engine != nullptr);

        // Two consecutive psq_st (GQR0 = float pair) sharing base r3 form a StoreGuard + fused PsqPackF64 GStoreRun.
        // With FPSCR.NI=1 and a tiny single value (~1e-40), AArch64's CheckSinglePair takes the slow path and must
        // recover the exact guest address from the host-pointer StoreGuard token (not offset by uint32_t(kMem)).
        constexpr uint32_t kFn = 0x02003000u;
        {
            Asm a(kFn);
            a.Word(poyo_test::ppc::PsqD(Opcode::PsqSt, 1, r3, 0, 0, 0));
            a.Word(poyo_test::ppc::PsqD(Opcode::PsqSt, 1, r3, 8, 0, 0));
            a.blr();
            a.Finish();
            WriteProgram(*engine, a);
        }

        constexpr uint32_t kDst = 0xF4003000u;
        WriteBe32(*mem, kDst + 0, 0xDEADBEEFu);
        WriteBe32(*mem, kDst + 4, 0xDEADBEEFu);
        WriteBe32(*mem, kDst + 8, 0xDEADBEEFu);
        WriteBe32(*mem, kDst + 12, 0xDEADBEEFu);

        State s = NewWiiuState();
        s.gpr[3] = kDst;
        s.fpscr = 0x00000004u;  // NI = 1 (non-IEEE / virtual FTZ)
        s.gqr[0] = 0u;          // float store, scale 0
        const double tiny = 1.0e-40;
        const double two = 2.0;
        std::memcpy(&s.fpr[1].ps0, &tiny, sizeof(double));
        std::memcpy(&s.fpr[1].ps1, &two, sizeof(double));

        const poyo::RunResult res = engine->Call(s, kFn);
        CHECK(res.kind == ExitKind::Returned);
        CHECK_EQ(ReadBe32(*mem, kDst + 0), 0x00000000u);  // tiny flushed to +0.0f under NI
        CHECK_EQ(ReadBe32(*mem, kDst + 4), 0x40000000u);  // 2.0f
        CHECK_EQ(ReadBe32(*mem, kDst + 8), 0x00000000u);
        CHECK_EQ(ReadBe32(*mem, kDst + 12), 0x40000000u);
    }
}

TEST(Wiiu_EnableQuantumExitAndInPlaceHandler) {
    auto mem = MakeWiiuMemory();
    REQUIRE(mem != nullptr);
    poyo::EngineOptions opt;
    opt.externalMemory = mem.get();
    opt.jit = true;
    opt.enableQuantum = true;
    opt.directStores = true;
    std::string err;
    auto engine = poyo::Engine::Create(opt, &err);
    REQUIRE(engine != nullptr);

    constexpr uint32_t kCaller = 0x02005000u;
    constexpr uint32_t kCallee = 0x02005100u;
    {
        Asm a(kCaller);
        a.Prologue();
        a.blTo(kCallee);
        a.addi(r3, r3, 100);
        a.Epilogue();
        a.Finish();
        WriteProgram(*engine, a);
    }
    {
        Asm a(kCallee);
        a.li(r3, 0);
        a.li(r4, 40);
        a.li(r5, 0);
        for (int i = 0; i < 20; ++i) a.addi(r5, r5, 1);
        const int loop = a.Label();
        a.Bind(loop);
        a.addi(r3, r3, 1);
        a.addi(r4, r4, -1);
        a.cmpwi(0, r4, 0);
        a.bne(loop);
        a.blr();
        a.Finish();
        WriteProgram(*engine, a);
    }

    // 1. Without a quantum handler, exhausting remainingCycles must exit with ExitKind::Quantum.
    {
        State s = NewWiiuState();
        s.remainingCycles = 15;
        const poyo::RunResult q = engine->Call(s, kCaller);
        CHECK(q.kind == ExitKind::Quantum);
        CHECK(s.remainingCycles <= 0);
    }

    // 2. With SetQuantumHandler installed, in-place yield must preserve the host call stack.
    uint32_t quantumHits = 0;
    auto qHandler = [](State& st, void* user) noexcept -> bool {
        auto* hits = static_cast<uint32_t*>(user);
        ++(*hits);
        st.remainingCycles = 15;
        return true;
    };
    engine->SetQuantumHandler(qHandler, &quantumHits);

    State s = NewWiiuState();
    s.remainingCycles = 15;
    const poyo::RunResult res = engine->Call(s, kCaller);
    CHECK(res.kind == ExitKind::Returned);
    CHECK_EQ(s.gpr[3], 140u);
    CHECK(quantumHits >= 3u);
    const poyo::CompileStats st = engine->GetCompileStats();
    CHECK(st.compiled <= 3u);
}

}  // namespace

#endif  // POYO_WIIU
