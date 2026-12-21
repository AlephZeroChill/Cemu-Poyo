// Tests 2-level inline DirtyMap (64B) + DirtyChunkMap (64 KiB) tracking across:
//   - directStores=true + trackDirty=true (branchless fast path)
//   - directStores=false (full policy + dirty path)
//   - directStores=true + trackDirty=false (untracked fast path)
//   - aligned stores (stb/sth/stw/stfs/stfd), unaligned straddles across 64B line
//     and 64 KiB chunk boundaries, dcbz, stmw (StoreGuard/GStoreRun), psq_st,
//     stwcx., and GuestMemory::Write / Fill / MarkDirtyRange.
// Compiles and passes under BOTH POYO_WIIU=OFF (1 GiB Wii) and POYO_WIIU=ON (4 GiB Wii U).
#include "harness.h"

#include "mem/guest_memory.h"
#include "mem/layout.h"
#include "poyo/engine.h"
#include "poyo/state.h"

#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace poyo;

#if POYO_WIIU
constexpr uint32_t kCodeBase = 0x02000000u;
constexpr uint32_t kDataBase = 0x10000000u;
constexpr uint32_t kDataSize = 0x00200000u;  // 2 MiB (32 x 64 KiB chunks)
#else
constexpr uint32_t kCodeBase = 0x80004000u;
constexpr uint32_t kDataBase = 0x80200000u;
constexpr uint32_t kDataSize = 0x00200000u;  // 2 MiB (32 x 64 KiB chunks)
#endif

constexpr uint32_t AsmBlr() { return 0x4E800020u; }
constexpr uint32_t AsmStb(uint32_t rs, uint32_t ra, int16_t d) {
    return (38u << 26) | (rs << 21) | (ra << 16) | static_cast<uint16_t>(d);
}
constexpr uint32_t AsmSth(uint32_t rs, uint32_t ra, int16_t d) {
    return (44u << 26) | (rs << 21) | (ra << 16) | static_cast<uint16_t>(d);
}
constexpr uint32_t AsmStw(uint32_t rs, uint32_t ra, int16_t d) {
    return (36u << 26) | (rs << 21) | (ra << 16) | static_cast<uint16_t>(d);
}
constexpr uint32_t AsmStfd(uint32_t frs, uint32_t ra, int16_t d) {
    return (54u << 26) | (frs << 21) | (ra << 16) | static_cast<uint16_t>(d);
}
constexpr uint32_t AsmStmw(uint32_t rs, uint32_t ra, int16_t d) {
    return (47u << 26) | (rs << 21) | (ra << 16) | static_cast<uint16_t>(d);
}
constexpr uint32_t AsmDcbz(uint32_t ra, uint32_t rb) {
    return (31u << 26) | (ra << 16) | (rb << 11) | (1014u << 1);
}
constexpr uint32_t AsmLwarx(uint32_t rd, uint32_t ra, uint32_t rb) {
    return (31u << 26) | (rd << 21) | (ra << 16) | (rb << 11) | (20u << 1);
}
constexpr uint32_t AsmStwcx(uint32_t rs, uint32_t ra, uint32_t rb) {
    return (31u << 26) | (rs << 21) | (ra << 16) | (rb << 11) | (150u << 1) | 1u;
}
constexpr uint32_t AsmPsqSt(uint32_t frs, uint32_t ra, bool w, uint32_t i, int16_t d12) {
    return (60u << 26) | (frs << 21) | (ra << 16) | (uint32_t{w ? 1u : 0u} << 15) | ((i & 7u) << 12) |
           (static_cast<uint32_t>(d12) & 0xFFFu);
}
constexpr uint32_t AsmAddi(uint32_t rd, uint32_t ra, int16_t simm) {
    return (14u << 26) | (rd << 21) | (ra << 16) | static_cast<uint16_t>(simm);
}
constexpr uint32_t AsmBdnz(int16_t relBytes) {
    return (16u << 26) | (16u << 21) | (static_cast<uint16_t>(relBytes) & 0xFFFCu);
}

struct TestRig {
    std::unique_ptr<GuestMemory> mem;
    std::unique_ptr<Engine> eng;

    bool Init(bool directStores, bool trackDirty) {
        std::string err;
        GuestMemory::Options mopt{};
        mem = GuestMemory::Create(mopt, &err);
        if (!mem) {
            std::fprintf(stderr, "GuestMemory::Create failed: %s\n", err.c_str());
            return false;
        }
#if POYO_WIIU
        if (!mem->MapRegion(kCodeBase, 0x10000u, &err) || !mem->MapRegion(kDataBase, kDataSize, &err)) {
            std::fprintf(stderr, "MapRegion failed: %s\n", err.c_str());
            return false;
        }
#endif
        EngineOptions eopt{};
        eopt.externalMemory = mem.get();
        eopt.codeBytes = 16ull << 20;
        eopt.dataBytes = 4ull << 20;
        eopt.directStores = directStores;
        eopt.trackDirty = trackDirty;
        eng = Engine::Create(eopt, &err);
        if (!eng) {
            std::fprintf(stderr, "Engine::Create failed: %s\n", err.c_str());
            return false;
        }
        return true;
    }

    void WriteCode(uint32_t pc, const std::vector<uint32_t>& words) {
        std::vector<uint32_t> be(words.size());
        for (size_t i = 0; i < words.size(); ++i) {
            const uint32_t w = words[i];
            be[i] = ((w & 0xFFu) << 24) | ((w & 0xFF00u) << 8) | ((w & 0xFF0000u) >> 8) | ((w >> 24) & 0xFFu);
        }
        mem->Write(pc, be.data(), static_cast<uint32_t>(be.size() * 4u));
        eng->InvalidateRange(pc, static_cast<uint32_t>(be.size() * 4u));
    }

    void ClearDirtyDataRegion() {
        const uint32_t canon = kDataBase & layout::kWindowMask;
        std::memset(mem->DirtyMap() + (canon >> layout::kDirtyShift), 0, kDataSize >> layout::kDirtyShift);
        std::memset(mem->DirtyChunkMap() + (canon >> layout::kDirtyChunkShift), 0, kDataSize >> layout::kDirtyChunkShift);
    }

    bool LineDirty(uint32_t addr) const {
        return mem->DirtyMap()[(addr & layout::kWindowMask) >> layout::kDirtyShift] != 0;
    }
    bool ChunkDirty(uint32_t addr) const {
        return mem->DirtyChunkMap()[(addr & layout::kWindowMask) >> layout::kDirtyChunkShift] != 0;
    }
};

void VerifyAllStoreKinds(bool directStores, bool trackDirty) {
    TestRig rig;
    REQUIRE(rig.Init(directStores, trackDirty));

    // Emit a single guest function exercising every store kind across distinct 64 KiB chunks:
    //   r3  = chunk 0 base (aligned stb/sth/stw/stfd)
    //   r4  = chunk 2 end - 2 (unaligned stw straddling 64B line AND 64 KiB chunk 2 -> chunk 3!)
    //   r5  = chunk 5 base + 0x40 (dcbz 32-byte zero)
    //   r6  = chunk 7 base + 0x100 (stmw r28..r31 -> StoreGuard / GStoreRun)
    //   r7  = chunk 9 base + 0x80 (lwarx + stwcx.)
    //   r8  = chunk 11 base + 0xC0 (psq_st float w=0 -> 8B)
    //   r9  = chunk 13 base + 0xC0 (psq_st quantized u16 via GQR1)
    //   r10 = chunk 15 end - 4 (unaligned stfd straddling chunk 15 -> chunk 16!)
    const uint32_t pc = kCodeBase + 0x100u;
    rig.WriteCode(pc, {
        AsmStb(11, 3, 0),
        AsmSth(11, 3, 0x42),
        AsmStw(11, 3, 0x80),
        AsmStfd(1, 3, 0x100),
        AsmStw(11, 4, 0),            // straddles 64 KiB chunk 2 -> 3
        AsmDcbz(0, 5),               // chunk 5
        AsmStmw(28, 6, 0),           // chunk 7 (16 bytes via StoreGuard)
        AsmLwarx(12, 0, 7),          // chunk 9
        AsmStwcx(11, 0, 7),          // chunk 9
        AsmPsqSt(1, 8, false, 0, 0), // chunk 11 (float)
        AsmPsqSt(1, 9, false, 1, 0), // chunk 13 (quantized u16 via GQR1)
        AsmStfd(1, 10, 0),           // straddles 64 KiB chunk 15 -> 16
        AsmBlr(),
    });

    rig.ClearDirtyDataRegion();

    State s{};
    s.gpr[3] = kDataBase + (0u << 16);
    s.gpr[4] = kDataBase + (3u << 16) - 2u;   // 2 bytes in chunk 2, 2 bytes in chunk 3
    s.gpr[5] = kDataBase + (5u << 16) + 0x40u;
    s.gpr[6] = kDataBase + (7u << 16) + 0x100u;
    s.gpr[7] = kDataBase + (9u << 16) + 0x80u;
    s.gpr[8] = kDataBase + (11u << 16) + 0xC0u;
    s.gpr[9] = kDataBase + (13u << 16) + 0xC0u;
    s.gpr[10] = kDataBase + (16u << 16) - 4u; // 4 bytes in chunk 15, 4 bytes in chunk 16
    s.gpr[11] = 0xDEADBEEFu;
    s.gpr[28] = 0x11111111u;
    s.gpr[29] = 0x22222222u;
    s.gpr[30] = 0x33333333u;
    s.gpr[31] = 0x44444444u;
    s.fpr[1].ps0 = std::bit_cast<uint64_t>(3.5);
    s.fpr[1].ps1 = std::bit_cast<uint64_t>(7.25);
    s.gqr[0] = 0u;
    s.gqr[1] = 5u; // store type 5 = u16, scale 0

    const RunResult res = rig.eng->Call(s, pc);
    REQUIRE(res.kind == ExitKind::Returned);

    // Check expected dirty lines and chunks.
    const bool expectMarked = (!directStores) || trackDirty;
    const uint32_t expectedLines[] = {
        s.gpr[3] + 0x00u,
        s.gpr[3] + 0x42u,
        s.gpr[3] + 0x80u,
        s.gpr[3] + 0x100u,
        s.gpr[4],
        s.gpr[4] + 3u,
        s.gpr[5],
        s.gpr[6],
        s.gpr[7],
        s.gpr[8],
        s.gpr[9],
        s.gpr[10],
        s.gpr[10] + 7u,
    };
    for (uint32_t addr : expectedLines) {
        CHECK_EQ(rig.LineDirty(addr), expectMarked);
        CHECK_EQ(rig.ChunkDirty(addr), expectMarked);
    }

    // Verify untouched chunks stay 0 (zero false dirty chunk marks!).
    const uint32_t cleanChunks[] = {1, 4, 6, 8, 10, 12, 14, 17, 18, 31};
    for (uint32_t c : cleanChunks) {
        CHECK_EQ(rig.ChunkDirty(kDataBase + (c << 16)), false);
    }
}

TEST(DirtyChunk_DirectTrackDirtyCoversAllStoresAndStraddles) {
    VerifyAllStoreKinds(/*directStores=*/true, /*trackDirty=*/true);
}

TEST(DirtyChunk_PolicyModeAlsoSetsChunks) {
    VerifyAllStoreKinds(/*directStores=*/false, /*trackDirty=*/false);
}

TEST(DirtyChunk_DirectUntrackedLeavesDirtyZero) {
    // Note: quantized psq_st via kStubPsqStore0 uses shared store stub which marks dirty,
    // so test plain aligned stw/dcbz/stmw in untracked directStores mode.
    TestRig rig;
    REQUIRE(rig.Init(/*directStores=*/true, /*trackDirty=*/false));
    const uint32_t pc = kCodeBase + 0x200u;
    rig.WriteCode(pc, {
        AsmStw(11, 3, 0),
        AsmDcbz(0, 5),
        AsmStmw(28, 6, 0),
        AsmBlr(),
    });
    rig.ClearDirtyDataRegion();

    State s{};
    s.gpr[3] = kDataBase;
    s.gpr[5] = kDataBase + (2u << 16);
    s.gpr[6] = kDataBase + (4u << 16);
    s.gpr[11] = 0x12345678u;
    REQUIRE(rig.eng->Call(s, pc).kind == ExitKind::Returned);

    CHECK_EQ(rig.LineDirty(s.gpr[3]), false);
    CHECK_EQ(rig.ChunkDirty(s.gpr[3]), false);
    CHECK_EQ(rig.LineDirty(s.gpr[5]), false);
    CHECK_EQ(rig.ChunkDirty(s.gpr[5]), false);
    CHECK_EQ(rig.LineDirty(s.gpr[6]), false);
    CHECK_EQ(rig.ChunkDirty(s.gpr[6]), false);
}

TEST(DirtyChunk_GuestMemoryMarkDirtyRangeAndWrite) {
    TestRig rig;
    REQUIRE(rig.Init(/*directStores=*/true, /*trackDirty=*/true));
    rig.ClearDirtyDataRegion();

    const uint32_t a = kDataBase + (3u << 16) - 16u;
    rig.mem->MarkDirtyRange(a, 64u); // crosses chunk 2 -> chunk 3
    CHECK_EQ(rig.LineDirty(a), true);
    CHECK_EQ(rig.LineDirty(a + 63u), true);
    CHECK_EQ(rig.ChunkDirty(kDataBase + (2u << 16)), true);
    CHECK_EQ(rig.ChunkDirty(kDataBase + (3u << 16)), true);
    CHECK_EQ(rig.ChunkDirty(kDataBase + (4u << 16)), false);

    rig.ClearDirtyDataRegion();
    const uint32_t b = kDataBase + (10u << 16) + 0x100u;
    uint32_t payload = 0xCAFEBABEu;
    CHECK_EQ(rig.mem->Write(b, &payload, sizeof(payload)), sizeof(payload));
    CHECK_EQ(rig.LineDirty(b), true);
    CHECK_EQ(rig.ChunkDirty(b), true);
    CHECK_EQ(rig.ChunkDirty(kDataBase + (9u << 16)), false);
}

TEST(DirtyChunk_StoreThroughputBenchmark) {
    // Compare 1M guest stores across directStores-only vs directStores+trackDirty vs full-policy.
    auto bench = [](bool direct, bool track) -> double {
        TestRig rig;
        if (!rig.Init(direct, track)) return -1.0;
        const uint32_t pc = kCodeBase + 0x300u;
        // Loop: stw r11, 0(r3); addi r3, r3, 4; bdnz -8; blr
        rig.WriteCode(pc, {
            AsmStw(11, 3, 0),
            AsmAddi(3, 3, 4),
            AsmBdnz(-8),
            AsmBlr(),
        });
        constexpr uint32_t kIters = 262144u; // 1 MiB = 16 chunks
        State s{};
        s.gpr[3] = kDataBase;
        s.gpr[11] = 0x5A5A5A5Au;
        s.ctr = kIters;
        // Warm compile
        if (rig.eng->Call(s, pc).kind != ExitKind::Returned) return -1.0;

        const auto t0 = std::chrono::steady_clock::now();
        for (int r = 0; r < 8; ++r) {
            s.gpr[3] = kDataBase;
            s.ctr = kIters;
            rig.eng->Call(s, pc);
        }
        const auto t1 = std::chrono::steady_clock::now();
        return std::chrono::duration<double, std::milli>(t1 - t0).count();
    };

    const double msDirect = bench(true, false);
    const double msTrack = bench(true, true);
    const double msPolicy = bench(false, false);
    CHECK(msDirect > 0.0);
    CHECK(msTrack > 0.0);
    CHECK(msPolicy > 0.0);
    std::printf("  [DirtyChunk bench 2M stw] direct=%.2fms  direct+trackDirty=%.2fms  policy+dirty=%.2fms\n",
                msDirect, msTrack, msPolicy);
}

}  // namespace
