#include "ir/helpers.h"
#include "mem/layout.h"

namespace poyo::ir {
namespace {

inline uint32_t Bswap32(uint32_t v) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
    return _byteswap_ulong(v);
#else
    return __builtin_bswap32(v);
#endif
}

uint64_t Timebase(const Bus& bus) noexcept { return bus.timebase ? bus.timebase(bus.user) : 0; }

uint64_t HMfTbl(State&, const Bus& bus, uint32_t, uint64_t, uint64_t, uint64_t) noexcept {
    return static_cast<uint32_t>(Timebase(bus));
}
uint64_t HMfTbu(State&, const Bus& bus, uint32_t, uint64_t, uint64_t, uint64_t) noexcept {
    return static_cast<uint32_t>(Timebase(bus) >> 32);
}
uint64_t HMfSpr(State& s, const Bus&, uint32_t n, uint64_t, uint64_t, uint64_t) noexcept { return s.spr[n & 1023]; }
uint64_t HMtSpr(State& s, const Bus&, uint32_t n, uint64_t a, uint64_t, uint64_t) noexcept {
    s.spr[n & 1023] = static_cast<uint32_t>(a);
    return 0;
}

uint64_t HMfTb(State& s, const Bus& bus, uint32_t n, uint64_t, uint64_t, uint64_t) noexcept {
    const uint64_t tb = Timebase(bus);
    s.spr[spr::kTbl] = static_cast<uint32_t>(tb);
    s.spr[spr::kTbu] = static_cast<uint32_t>(tb >> 32);
    return s.spr[n == spr::kTbu ? spr::kTbu : spr::kTbl];
}

// Reserved SPR slot 1023 stores the big-endian word observed by lwarx for atomic CAS in stwcx.
constexpr uint32_t kSprReserveValBe = 1023u;

uint64_t HLwarx(State& s, const Bus& bus, uint32_t, uint64_t a, uint64_t, uint64_t) noexcept {
    const uint32_t aligned = static_cast<uint32_t>(a) & ~3u;
    const uint32_t off = aligned & layout::kWindowMask;
    const uint32_t beVal = __atomic_load_n(reinterpret_cast<const uint32_t*>(bus.base + off), __ATOMIC_ACQUIRE);
    s.reserve = 1;
    s.reserveAddress = aligned;
    s.spr[kSprReserveValBe] = beVal;
    return Bswap32(beVal);
}

uint64_t HStwcx(State& s, const Bus& bus, uint32_t, uint64_t a, uint64_t b, uint64_t) noexcept {
    const uint32_t aligned = static_cast<uint32_t>(a) & ~3u;
    const uint32_t newVal = static_cast<uint32_t>(b);
    const bool valid = (s.reserve != 0 && s.reserveAddress == aligned);
    s.reserve = 0;
    if (!valid) return 0;

    const uint32_t off = aligned & layout::kWindowMask;
    const uint32_t desiredBe = Bswap32(newVal);
    const uint8_t* policy = bus.Policy();
    if (POYO_UNLIKELY(__atomic_load_n(&policy[off >> layout::kPolicyShift], __ATOMIC_RELAXED) != 0)) {
        if (bus.slowStore) bus.slowStore(bus.user, aligned, reinterpret_cast<const uint8_t*>(&desiredBe), 4);
        return 1;
    }

    uint32_t expectedBe = s.spr[kSprReserveValBe];
    auto* ptr = reinterpret_cast<uint32_t*>(bus.base + off);
    if (!__atomic_compare_exchange_n(ptr, &expectedBe, desiredBe, /*weak=*/false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    bus.Dirty()[off >> layout::kDirtyShift] = 1;
    return 1;
}

// The time base changes between reads, so MfTb* are side effects (never merged or dropped by passes).
const HelperInfo kHelpers[] = {
    {"MfTbl", &HMfTbl, Type::I32, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect},
    {"MfTbu", &HMfTbu, Type::I32, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect},
    {"MfSpr", &HMfSpr, Type::I32, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect},
    {"MtSpr", &HMtSpr, Type::None, 1, {Type::I32, Type::None, Type::None}, kFlagSideEffect},
    {"MfTb", &HMfTb, Type::I32, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect},
    {"Lwarx", &HLwarx, Type::I32, 1, {Type::I32, Type::None, Type::None}, kFlagSideEffect | kFlagBarrier},
    {"Stwcx", &HStwcx, Type::I32, 2, {Type::I32, Type::I32, Type::None}, kFlagSideEffect | kFlagBarrier},
};
static_assert(sizeof(kHelpers) / sizeof(kHelpers[0]) == static_cast<size_t>(HelperId::Count));

const HelperInfo kInvalid = {"?", nullptr, Type::None, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect};

}  // namespace

const HelperInfo& GetHelperInfo(HelperId id) {
    const auto i = static_cast<size_t>(id);
    return i < static_cast<size_t>(HelperId::Count) ? kHelpers[i] : kInvalid;
}

}  // namespace poyo::ir
