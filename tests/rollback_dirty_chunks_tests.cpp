// Standalone unit tests for 2-level Poyo dirty-chunk tracking + CowTracker integration:
//   1. DirtyNarrowMode::Off (safe default) diffs all hot pages even when unmarked HLE writes occur.
//   2. DirtyNarrowMode::Auto skips untouched JIT-owned hot pages using 64 KiB chunks + 64B lines
//      while still capturing JIT stores and HLE-marked ranges via MarkDirtyRange.
//   3. DirtyNarrowMode::Verify detects any unmarked hot-page write and self-heals to HLE-always-diff.
//   4. CowTracker::Restore disables liveClean when attached dirty maps show hot-page writes after snapshot.

#include "Cemu/Logging/CemuLogging.h"
#include "Cafe/Rollback/RollbackCow.h"

#include "mem/guest_memory.h"
#include "mem/layout.h"
#include "poyo/engine.h"
#include "poyo/state.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                         \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
            ++g_failures;                                                                         \
        }                                                                                         \
    } while (0)

#define EXPECT_EQ_U64(a, b)                                                                       \
    do {                                                                                          \
        const uint64_t _va = static_cast<uint64_t>(a);                                            \
        const uint64_t _vb = static_cast<uint64_t>(b);                                            \
        if (_va != _vb) {                                                                         \
            std::fprintf(stderr, "FAIL %s:%d: %s (0x%llx) != %s (0x%llx)\n",                      \
                         __FILE__, __LINE__, #a, (unsigned long long)_va,                         \
                         #b, (unsigned long long)_vb);                                            \
            ++g_failures;                                                                         \
        }                                                                                         \
    } while (0)

void SetEnvVar(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value : "");
#else
    if (value && value[0]) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

inline uint32_t Bswap32(uint32_t v) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
    return _byteswap_ulong(v);
#else
    return __builtin_bswap32(v);
#endif
}

poyo::Engine* g_activeEngine = nullptr;
bool TestIsHostPcInJit(uintptr_t hostPc) noexcept {
    if (!g_activeEngine || hostPc == 0)
        return false;
    poyo::CodeLocation loc{};
    return g_activeEngine->DescribeHostCode(hostPc, loc);
}

// PPC helper:
//   r3 = target guest addr, r4 = value to store
//   stw r4, 0(r3)  (0x90830000)
//   blr            (0x4E800020)
void InstallJitStoreHelper(poyo::GuestMemory& mem, uint32_t codeAddr) {
    auto* p = reinterpret_cast<uint32_t*>(mem.base() + codeAddr);
    p[0] = Bswap32(0x90830000u);
    p[1] = Bswap32(0x4E800020u);
}

void RunJitStore(poyo::Engine& engine, uint32_t codeAddr, uint32_t guestAddr, uint32_t value) {
    poyo::State st{};
    st.gpr[3] = guestAddr;
    st.gpr[4] = value;
    const auto res = engine.Call(st, codeAddr);
    EXPECT_EQ_U64(static_cast<uint64_t>(res.kind), static_cast<uint64_t>(poyo::ExitKind::Returned));
}

void TestSafeDefaultAndAutoAndVerifyModes() {
    std::printf("[Test 1] CowTracker + Poyo 2-level dirty chunks (Off default, Auto narrowing, Verify self-heal, liveClean guard)...\n");

    auto mem = poyo::GuestMemory::Create();
    EXPECT_TRUE(mem != nullptr);
    if (!mem) return;

    constexpr uint32_t kCodeAddr = 0x02000000u;
    constexpr uint32_t kDataAddr = 0x10000000u;
    constexpr uint32_t kNumPages = 128u; // 512 KiB (8 x 64 KiB chunks)
    constexpr uint32_t kDataSize = kNumPages * 4096u;

    EXPECT_TRUE(mem->MapRegion(kCodeAddr, 0x10000u));
    EXPECT_TRUE(mem->MapRegion(kDataAddr, kDataSize));
    InstallJitStoreHelper(*mem, kCodeAddr);

    poyo::EngineOptions opts{};
    opts.directStores = true;
    opts.trackDirty = true;
    opts.externalMemory = mem.get();
    auto engine = poyo::Engine::Create(opts);
    EXPECT_TRUE(engine != nullptr);
    if (!engine) return;
    g_activeEngine = engine.get();

    uint8_t* guest = mem->base() + kDataAddr;
    std::memset(guest, 0x11, kDataSize);

    // 1A. Default mode (CEMU_POYO_DIRTY_NARROW unset -> Off):
    // Unmarked HLE writes to a JIT-warmed hot page are still captured safely.
    {
        SetEnvVar("CEMU_POYO_DIRTY_NARROW", "");
        Rollback::CowTracker cow;
        const uint64_t snap0 = cow.Init(mem->base(), {{kDataAddr, kDataSize}});
        EXPECT_TRUE(snap0 != 0u);
        cow.AttachDirtyMaps(mem->DirtyMap(), mem->DirtyChunkMap(), &TestIsHostPcInJit);

        // Warm 64 pages via JIT stores.
        for (uint32_t p = 0; p < 64u; ++p)
            RunJitStore(*engine, kCodeAddr, kDataAddr + p * 4096u, 0x1000u + p);
        const uint64_t snap1 = cow.Snapshot();
        const uint64_t hash1 = cow.GetRamXorHash();

        // Simulate an unmarked HLE write directly into JIT-warmed hot page 5.
        guest[5u * 4096u + 16u] = 0x77u;
        const uint64_t snap2 = cow.Snapshot();
        EXPECT_TRUE(snap2 > snap1);
        EXPECT_TRUE(cow.GetRamXorHash() != hash1);

        // Restore back to snap1 and verify exact restoration.
        EXPECT_TRUE(cow.Restore(snap1, true));
        EXPECT_EQ_U64(guest[5u * 4096u + 16u], 0x11u);
        EXPECT_EQ_U64(cow.GetRamXorHash(), hash1);
        cow.Shutdown();
    }

    // 1B. Auto narrowing mode (CEMU_POYO_DIRTY_NARROW=auto):
    // Skips untouched JIT-owned hot pages while capturing JIT stores + HLE MarkDirtyRange + liveClean guard.
    {
        SetEnvVar("CEMU_POYO_DIRTY_NARROW", "auto");
        std::memset(guest, 0x22, kDataSize);
        Rollback::CowTracker cow;
        const uint64_t snap0 = cow.Init(mem->base(), {{kDataAddr, kDataSize}});
        EXPECT_TRUE(snap0 != 0u);
        cow.AttachDirtyMaps(mem->DirtyMap(), mem->DirtyChunkMap(), &TestIsHostPcInJit);

        // Warm 64 pages via JIT stores (page faults originate from Poyo JIT arena -> hleTouched[pg]=0).
        for (uint32_t p = 0; p < 64u; ++p)
            RunJitStore(*engine, kCodeAddr, kDataAddr + p * 4096u, 0x2000u + p);
        const uint64_t snap1 = cow.Snapshot();
        const uint64_t hash1 = cow.GetRamXorHash();

        // Frame 2: touch only 2 pages (one via JIT, one via MarkDirtyRange).
        RunJitStore(*engine, kCodeAddr, kDataAddr + 3u * 4096u, 0xDEADBEEFu);
        guest[40u * 4096u + 8u] = 0x99u;
        cow.MarkDirtyRange(kDataAddr + 40u * 4096u + 8u, 1u);

        Rollback::CowSnapshotProfile prof{};
        const uint64_t snap2 = cow.Snapshot(&prof);
        EXPECT_TRUE(snap2 > snap1);
        EXPECT_EQ_U64(prof.dirtyPages, 2u);
        EXPECT_TRUE(prof.pagesSkippedByDirty >= 60u);

        // Now perform a JIT write to hot page 3 AFTER snap2 and call Restore(snap1, liveCleanHint=true).
        // The dirty-chunk/line check inside Restore() must disable liveClean and restore page 3 cleanly!
        RunJitStore(*engine, kCodeAddr, kDataAddr + 3u * 4096u, 0xCAFEBABEu);
        Rollback::CowRestoreProfile rprof{};
        EXPECT_TRUE(cow.Restore(snap1, /*liveCleanHint=*/true, &rprof));
        EXPECT_TRUE(!rprof.liveClean);
        uint32_t restoredWord = 0;
        std::memcpy(&restoredWord, guest + 3u * 4096u, 4);
        EXPECT_EQ_U64(Bswap32(restoredWord), 0x2003u);
        EXPECT_EQ_U64(guest[40u * 4096u + 8u], 0x22u);
        EXPECT_EQ_U64(cow.GetRamXorHash(), hash1);
        std::printf("  Auto mode: hot=64, dirty=%zu, skippedByDirty=%zu, liveClean-guard=ok\n",
                    prof.dirtyPages, prof.pagesSkippedByDirty);
        cow.Shutdown();
    }

    // 1C. Verify mode (CEMU_POYO_DIRTY_NARROW=verify):
    // Detects unmarked write to a JIT-warmed hot page and increments dirtyVerifyMisses while self-healing.
    {
        SetEnvVar("CEMU_POYO_DIRTY_NARROW", "verify");
        std::memset(guest, 0x33, kDataSize);
        Rollback::CowTracker cow;
        EXPECT_TRUE(cow.Init(mem->base(), {{kDataAddr, kDataSize}}) != 0u);
        cow.AttachDirtyMaps(mem->DirtyMap(), mem->DirtyChunkMap(), &TestIsHostPcInJit);

        RunJitStore(*engine, kCodeAddr, kDataAddr + 0u, 0x3000u);
        cow.Snapshot();

        // Deliberate unmarked host write to page 0: Verify must detect it (miss count == 1) and self-heal.
        guest[64] = 0x88u;
        cow.Snapshot();
        EXPECT_EQ_U64(cow.GetCounters().dirtyVerifyMisses, 1u);

        // Next unmarked write on the same page should now have 0 new misses because it self-healed to hleTouched.
        guest[128] = 0x99u;
        cow.Snapshot();
        EXPECT_EQ_U64(cow.GetCounters().dirtyVerifyMisses, 1u);
        std::printf("  Verify mode: detected unmarked write and self-healed (verifyMisses=1)\n");
        cow.Shutdown();
    }

    SetEnvVar("CEMU_POYO_DIRTY_NARROW", "");
    g_activeEngine = nullptr;
}

}  // namespace

int main() {
    TestSafeDefaultAndAutoAndVerifyModes();
    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED with %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ALL TWO-LEVEL DIRTY CHUNK COW TESTS PASSED!\n");
    return 0;
}
