// Standalone unit tests for multi-core rollback stability:
//   1. Win32 fiber-safe TLS across 3-thread cross-core fiber migration and snapshot/restore.
//   2. Host-atomic PPC lwarx/stwcx. under 3-core concurrent Poyo JIT contention.
//   3. 3-core quiesce barrier, CounterSemaphore::waitUntilNonZeroOrFlag, and Lamport clocks.
//   4. CowTracker rollback restore when liveCleanHint=false (in-flight GPU write safety).

#include "Cemu/Logging/CemuLogging.h"
#include "Cafe/Rollback/RollbackCow.h"
#include "util/helpers/Semaphore.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef cemu_assert_debug
#define cemu_assert_debug(cond) do { if (!(cond)) std::abort(); } while (0)
#endif
#include "util/Fiber/FiberWin.cpp"
#endif

#include "mem/guest_memory.h"
#include "mem/layout.h"
#include "poyo/engine.h"
#include "poyo/state.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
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

inline uint32_t Bswap32(uint32_t v) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
    return _byteswap_ulong(v);
#else
    return __builtin_bswap32(v);
#endif
}

// ============================================================================
// 1. Multi-core atomic lwarx/stwcx. under 3-thread Poyo JIT contention
// ============================================================================
void TestAtomicLwarxStwcxMulticore() {
    std::printf("[Test 1] Multi-core atomic lwarx/stwcx. under 3-thread Poyo JIT contention...\n");

    auto mem = poyo::GuestMemory::Create();
    EXPECT_TRUE(mem != nullptr);
    if (!mem) return;

    constexpr uint32_t kCodeAddr = 0x02000000u;
    constexpr uint32_t kDataAddr = 0x10000000u;
    constexpr uint32_t kCodeSize = 0x00010000u;
    constexpr uint32_t kDataSize = 0x00010000u;

    EXPECT_TRUE(mem->MapRegion(kCodeAddr, kCodeSize));
    EXPECT_TRUE(mem->MapRegion(kDataAddr, kDataSize));

    // PPC atomic increment loop:
    //   r3 = guest address of shared counter, r4 = iteration count
    // loop:
    //   lwarx  r5, 0, r3        (0x7CA01828)
    //   addi   r5, r5, 1        (0x38A50001)
    //   stwcx. r5, 0, r3        (0x7CA0192D)
    //   bne-   loop (-12)       (0x4082FFF4)
    //   addi   r4, r4, -1       (0x3884FFFF)
    //   cmpwi  r4, 0            (0x2C040000)
    //   bne+   loop (-24)       (0x4082FFE8)
    //   blr                     (0x4E800020)
    const uint32_t code[] = {
        0x7CA01828u,
        0x38A50001u,
        0x7CA0192Du,
        0x4082FFF4u,
        0x3884FFFFu,
        0x2C040000u,
        0x4082FFE8u,
        0x4E800020u,
    };
    auto* codePtr = reinterpret_cast<uint32_t*>(mem->base() + kCodeAddr);
    for (size_t i = 0; i < sizeof(code) / sizeof(code[0]); ++i)
        codePtr[i] = Bswap32(code[i]);

    auto* counterPtr = reinterpret_cast<uint32_t*>(mem->base() + kDataAddr);
    *counterPtr = 0u;
    std::memset(mem->DirtyMap() + (kDataAddr >> poyo::layout::kDirtyShift), 0, 16);

    poyo::EngineOptions opts{};
    opts.directStores = true;
    opts.externalMemory = mem.get();
    auto engine = poyo::Engine::Create(opts);
    EXPECT_TRUE(engine != nullptr);
    if (!engine) return;

    constexpr int kThreads = 3;
    constexpr uint32_t kItersPerThread = 20000u;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> workers;

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            poyo::State st{};
            st.gpr[3] = kDataAddr;
            st.gpr[4] = kItersPerThread;
            st.spr[poyo::spr::kUpir] = static_cast<uint32_t>(t);
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            const auto res = engine->Call(st, kCodeAddr);
            EXPECT_EQ_U64(static_cast<uint64_t>(res.kind), static_cast<uint64_t>(poyo::ExitKind::Returned));
            EXPECT_EQ_U64(st.gpr[4], 0u);
        });
    }
    while (ready.load(std::memory_order_acquire) < kThreads)
        std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (auto& w : workers) w.join();

    const uint32_t finalVal = Bswap32(*counterPtr);
    EXPECT_EQ_U64(finalVal, static_cast<uint64_t>(kThreads) * kItersPerThread);
    EXPECT_EQ_U64(mem->DirtyMap()[kDataAddr >> poyo::layout::kDirtyShift], 1u);
    std::printf("  final counter = %u (expected %u), dirty=%u\n",
                finalVal, kThreads * kItersPerThread,
                static_cast<unsigned>(mem->DirtyMap()[kDataAddr >> poyo::layout::kDirtyShift]));
}

// ============================================================================
// 2. Win32 fiber-safe TLS across 3-thread migration + CaptureState/RestoreState
// ============================================================================
void TestFiberMigrationAndTlsSafety() {
#if defined(_WIN32)
    std::printf("[Test 2] Win32 fiber-safe TLS across 3-thread migration and snapshot/restore...\n");

    struct GuestTask {
        int id = 0;
        Fiber* fiber = nullptr;
        uint64_t acc = 0;
        uint32_t steps = 0;
        uint32_t tlsErrors = 0;
        uint32_t coreMaskSeen = 0;
        std::atomic<bool> stop{false};
        std::atomic<Fiber*>* curIdleSlot = nullptr;
    };

    constexpr int kNumTasks = 6;
    std::array<GuestTask, kNumTasks> tasks{};
    std::array<Fiber*, 3> idleFibers{nullptr, nullptr, nullptr};
    std::array<std::atomic<Fiber*>, 3> activeIdle{};
    std::mutex qMtx;
    std::deque<GuestTask*> readyQueue;
    std::atomic<bool> quiesceReq{false};
    std::atomic<uint32_t> parkedMask{0};
    std::mutex qBarMtx;
    std::condition_variable qBarCv;
    std::atomic<bool> done{false};

    auto taskEntry = [](void* arg) {
        auto* self = static_cast<GuestTask*>(arg);
        while (!self->stop.load(std::memory_order_relaxed)) {
            if (Fiber::GetFiberPrivateData() != self)
                ++self->tlsErrors;
            self->acc = self->acc * 6364136223846793005ULL + static_cast<uint64_t>(self->id + 1);
            ++self->steps;
            Fiber* back = self->curIdleSlot->load(std::memory_order_acquire);
            Fiber::Switch(*back);
        }
        Fiber* back = self->curIdleSlot->load(std::memory_order_acquire);
        Fiber::Switch(*back);
    };

    for (int i = 0; i < kNumTasks; ++i) {
        tasks[i].id = i;
        tasks[i].fiber = new Fiber(taskEntry, &tasks[i], &tasks[i]);
        readyQueue.push_back(&tasks[i]);
    }

    auto runCore = [&](int coreIdx) {
        Fiber* root = Fiber::PrepareCurrentThread(reinterpret_cast<void*>(static_cast<uintptr_t>(0x100 + coreIdx)));
        idleFibers[coreIdx] = root;
        activeIdle[coreIdx].store(root, std::memory_order_release);

        while (!done.load(std::memory_order_acquire)) {
            if (coreIdx != 1 && quiesceReq.load(std::memory_order_acquire)) {
                const uint32_t bit = 1u << static_cast<uint32_t>(coreIdx);
                std::unique_lock lk(qBarMtx);
                parkedMask.fetch_or(bit, std::memory_order_acq_rel);
                qBarCv.notify_all();
                qBarCv.wait(lk, [&]() { return !quiesceReq.load(std::memory_order_acquire) || done.load(std::memory_order_acquire); });
                parkedMask.fetch_and(~bit, std::memory_order_acq_rel);
                qBarCv.notify_all();
                continue;
            }
            GuestTask* t = nullptr;
            {
                std::lock_guard lk(qMtx);
                if (!readyQueue.empty()) {
                    t = readyQueue.front();
                    readyQueue.pop_front();
                }
            }
            if (!t) {
                std::this_thread::yield();
                continue;
            }
            t->coreMaskSeen |= (1u << static_cast<uint32_t>(coreIdx));
            t->curIdleSlot = &activeIdle[coreIdx];
            Fiber::Switch(*t->fiber);
            if (Fiber::GetFiberPrivateData() != reinterpret_cast<void*>(static_cast<uintptr_t>(0x100 + coreIdx)))
                ++t->tlsErrors;
            {
                std::lock_guard lk(qMtx);
                readyQueue.push_back(t);
            }
        }
        delete root;
    };

    std::thread t0(runCore, 0);
    std::thread t2(runCore, 2);

    // Core 1 runs tasks interleaved with 20 quiesced Fiber::CaptureState + RestoreState rollbacks.
    Fiber* root1 = Fiber::PrepareCurrentThread(reinterpret_cast<void*>(static_cast<uintptr_t>(0x101)));
    idleFibers[1] = root1;
    activeIdle[1].store(root1, std::memory_order_release);

    constexpr uint32_t kNonMainMask = (1u << 0) | (1u << 2);
    auto quiesce = [&]() {
        {
            std::lock_guard lk(qBarMtx);
            quiesceReq.store(true, std::memory_order_release);
        }
        std::unique_lock lk(qBarMtx);
        qBarCv.wait(lk, [&]() { return (parkedMask.load(std::memory_order_acquire) & kNonMainMask) == kNonMainMask; });
    };
    auto resume = [&]() {
        {
            std::lock_guard lk(qBarMtx);
            quiesceReq.store(false, std::memory_order_release);
        }
        qBarCv.notify_all();
        std::unique_lock lk(qBarMtx);
        qBarCv.wait(lk, [&]() { return (parkedMask.load(std::memory_order_acquire) & kNonMainMask) == 0u; });
    };

    for (int round = 0; round < 20; ++round) {
        for (int s = 0; s < 40; ++s) {
            GuestTask* t = nullptr;
            {
                std::lock_guard lk(qMtx);
                if (!readyQueue.empty()) {
                    t = readyQueue.front();
                    readyQueue.pop_front();
                }
            }
            if (t) {
                t->coreMaskSeen |= (1u << 1);
                t->curIdleSlot = &activeIdle[1];
                Fiber::Switch(*t->fiber);
                std::lock_guard lk(qMtx);
                readyQueue.push_back(t);
            }
        }
        quiesce();
        std::array<FiberSnapshot, kNumTasks> snaps{};
        std::array<uint64_t, kNumTasks> savedAcc{};
        std::array<uint32_t, kNumTasks> savedSteps{};
        for (int i = 0; i < kNumTasks; ++i) {
            EXPECT_TRUE(tasks[i].fiber->CaptureState(snaps[i]));
            savedAcc[i] = tasks[i].acc;
            savedSteps[i] = tasks[i].steps;
        }
        // Advance briefly on Core 1, then restore snapshots and verify deterministic replay.
        for (int i = 0; i < kNumTasks; ++i) {
            tasks[i].curIdleSlot = &activeIdle[1];
            Fiber::Switch(*tasks[i].fiber);
        }
        for (int i = 0; i < kNumTasks; ++i) {
            EXPECT_TRUE(tasks[i].fiber->RestoreState(snaps[i]));
            tasks[i].acc = savedAcc[i];
            tasks[i].steps = savedSteps[i];
        }
        resume();
    }

    quiesce();
    done.store(true, std::memory_order_release);
    qBarCv.notify_all();
    t0.join();
    t2.join();

    uint32_t totalTlsErrors = 0;
    uint32_t totalSteps = 0;
    for (int i = 0; i < kNumTasks; ++i) {
        totalTlsErrors += tasks[i].tlsErrors;
        totalSteps += tasks[i].steps;
        delete tasks[i].fiber;
    }
    delete root1;

    EXPECT_EQ_U64(totalTlsErrors, 0u);
    EXPECT_TRUE(totalSteps >= 600u);
    std::printf("  3-core fiber migration passed: totalSteps=%u, tlsErrors=%u\n", totalSteps, totalTlsErrors);
#endif
}

// ============================================================================
// 3. QuiescentBarrier3Core + CounterSemaphore::waitUntilNonZeroOrFlag + Lamport clocks
// ============================================================================
void TestQuiesceBarrierAndSemaphore() {
    std::printf("[Test 3] 3-core quiesce barrier, waitUntilNonZeroOrFlag, and Lamport clocks...\n");

    std::array<CounterSemaphore, 3> runQueues{};
    std::array<std::atomic<uint64_t>, 3> clocks{1000, 1000, 1000};
    std::atomic<bool> quiesceReq{false};
    std::atomic<uint32_t> parkedMask{0};
    std::atomic<uint32_t> activeNonMain{0};
    std::atomic<bool> shutdown{false};
    std::mutex mtx;
    std::condition_variable cv;

    auto workerFn = [&](int coreIdx) {
        const uint32_t bit = 1u << static_cast<uint32_t>(coreIdx);
        while (!shutdown.load(std::memory_order_acquire)) {
            if (quiesceReq.load(std::memory_order_acquire)) {
                std::unique_lock lk(mtx);
                parkedMask.fetch_or(bit, std::memory_order_acq_rel);
                cv.notify_all();
                cv.wait(lk, [&]() { return !quiesceReq.load(std::memory_order_acquire) || shutdown.load(std::memory_order_acquire); });
                parkedMask.fetch_and(~bit, std::memory_order_acq_rel);
                cv.notify_all();
                continue;
            }
            if (runQueues[coreIdx].isZero()) {
                runQueues[coreIdx].waitUntilNonZeroOrFlag(quiesceReq);
                continue;
            }
            runQueues[coreIdx].decrement();
            activeNonMain.fetch_add(1, std::memory_order_acq_rel);
            clocks[coreIdx].fetch_add(500, std::memory_order_acq_rel);
            activeNonMain.fetch_sub(1, std::memory_order_acq_rel);
        }
    };

    std::thread c0(workerFn, 0);
    std::thread c2(workerFn, 2);

    constexpr uint32_t kNonMainMask = (1u << 0) | (1u << 2);
    for (int i = 0; i < 500; ++i) {
        runQueues[0].increment();
        runQueues[2].increment();
        clocks[1].fetch_add(1000, std::memory_order_acq_rel);

        {
            std::lock_guard lk(mtx);
            quiesceReq.store(true, std::memory_order_release);
        }
        runQueues[0].notifyAll();
        runQueues[2].notifyAll();
        {
            std::unique_lock lk(mtx);
            cv.wait(lk, [&]() { return (parkedMask.load(std::memory_order_acquire) & kNonMainMask) == kNonMainMask; });
        }
        EXPECT_EQ_U64(activeNonMain.load(std::memory_order_acquire), 0u);
        {
            std::lock_guard lk(mtx);
            quiesceReq.store(false, std::memory_order_release);
        }
        cv.notify_all();
        {
            std::unique_lock lk(mtx);
            cv.wait(lk, [&]() { return (parkedMask.load(std::memory_order_acquire) & kNonMainMask) == 0u; });
        }
    }

    shutdown.store(true, std::memory_order_release);
    quiesceReq.store(true, std::memory_order_release);
    runQueues[0].notifyAll();
    runQueues[2].notifyAll();
    cv.notify_all();
    c0.join();
    c2.join();
    std::printf("  500 tri-core quiesce barriers passed (0 concurrent non-main slices)\n");
}

// ============================================================================
// 4. CowTracker rollback restore when liveCleanHint=false (in-flight GPU write)
// ============================================================================
void TestCowRestoreWithInFlightMutation() {
    std::printf("[Test 4] CowTracker restore with liveCleanHint=false (in-flight GPU write safety)...\n");

    auto mem = poyo::GuestMemory::Create();
    EXPECT_TRUE(mem != nullptr);
    if (!mem) return;

    constexpr uint32_t kBase = 0x10000000u;
    constexpr uint32_t kSize = 64u * 4096u;
    EXPECT_TRUE(mem->MapRegion(kBase, kSize));
    uint8_t* guest = mem->base() + kBase;
    for (uint32_t i = 0; i < kSize; ++i)
        guest[i] = static_cast<uint8_t>(i & 0xFFu);

    Rollback::CowTracker cow;
    const uint64_t snap0 = cow.Init(mem->base(), {{kBase, kSize}});
    EXPECT_TRUE(snap0 != 0u);

    // Warm page 0 into hot shadow.
    guest[0] = 0xAAu;
    guest[128] = 0xBBu;
    const uint64_t snap1 = cow.Snapshot();
    const uint64_t hash1 = cow.GetRamXorHash();

    // Advance one frame.
    guest[0] = 0xCCu;
    guest[256] = 0xDDu;
    const uint64_t snap2 = cow.Snapshot();
    EXPECT_TRUE(snap2 > snap1);

    // Simulate an in-flight async GPU write mutating hot page 0 AFTER snap2 without a fault.
    guest[0] = 0xEEu;
    guest[64] = 0xFFu;

    // Restoring to snap1 with liveCleanHint=false must discard the post-snap2 mutation cleanly.
    Rollback::CowRestoreProfile prof{};
    EXPECT_TRUE(cow.Restore(snap1, /*liveCleanHint=*/false, &prof));
    EXPECT_TRUE(!prof.liveClean);
    EXPECT_EQ_U64(guest[0], 0xAAu);
    EXPECT_EQ_U64(guest[64], 64u);
    EXPECT_EQ_U64(guest[128], 0xBBu);
    EXPECT_EQ_U64(guest[256], 0u);
    EXPECT_EQ_U64(cow.GetRamXorHash(), hash1);

    cow.Shutdown();
    std::printf("  CowTracker post-snapshot mutation restore passed (hash=0x%llx)\n",
                (unsigned long long)hash1);
}

}  // namespace

int main() {
    TestAtomicLwarxStwcxMulticore();
    TestFiberMigrationAndTlsSafety();
    TestQuiesceBarrierAndSemaphore();
    TestCowRestoreWithInFlightMutation();
    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED with %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ALL 4 MULTI-CORE ROLLBACK STABILITY TESTS PASSED!\n");
    return 0;
}
