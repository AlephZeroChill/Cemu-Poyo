#include "ir/helpers.h"

namespace poyo::ir {
namespace {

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

uint64_t HLwarx(State& s, const Bus& bus, uint32_t, uint64_t a, uint64_t, uint64_t) noexcept {
    const uint32_t aligned = static_cast<uint32_t>(a) & ~3u;
    const uint32_t off = aligned & layout::kWindowMask;
    const uint32_t beVal = __atomic_load_n(reinterpret_cast<const uint32_t*>(bus.base + off), __ATOMIC_ACQUIRE);
    const uint32_t hostVal = Bswap32(beVal);
    s.reserve = 1;
    s.reserveAddress = aligned;
    s.reserveValue = hostVal;
    return hostVal;
}

uint64_t HStwcx(State& s, const Bus& bus, uint32_t, uint64_t a, uint64_t b, uint64_t) noexcept {
    const uint32_t aligned = static_cast<uint32_t>(a) & ~3u;
    // Matches Dolphin's behaviour (tested by interp_reservation): a mismatched-address stwcx. fails and leaves the
    // existing reservation intact; a matched-address stwcx. always consumes the reservation and commits via CAS.
    if (!s.reserve || s.reserveAddress != aligned) return 0;
    s.reserve = 0;

    const uint32_t off = aligned & layout::kWindowMask;
    const uint32_t desiredBe = Bswap32(static_cast<uint32_t>(b));
    const uint8_t pol = __atomic_load_n(&bus.Policy()[off >> layout::kPolicyShift], __ATOMIC_RELAXED);
    if (POYO_UNLIKELY((pol & layout::kPolicySlow) != 0)) {
        if (bus.slowStore) bus.slowStore(bus.user, aligned, reinterpret_cast<const uint8_t*>(&desiredBe), 4);
        return 1;
    }

    uint32_t expectedBe = Bswap32(s.reserveValue);
    auto* ptr = reinterpret_cast<uint32_t*>(bus.base + off);
    if (!__atomic_compare_exchange_n(ptr, &expectedBe, desiredBe, /*weak=*/false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 0;
    bus.Dirty()[off >> layout::kDirtyShift] = 1;
    if (POYO_UNLIKELY((pol & layout::kPolicyCode) != 0) && expectedBe != desiredBe) {
        if (bus.invalidate) bus.invalidate(bus.user, aligned, 4);
    }
    return 1;
}

// The time base changes between reads, so MfTb* are side effects (never merged or dropped by passes).
// Lwarx/Stwcx only touch State::reserve{,Address,Value} (never read/written by IR LoadReg/StoreReg once lowered
// through helpers), so kFlagSideEffect is sufficient without kFlagBarrier's full-register flush.
const HelperInfo kHelpers[] = {
    {"MfTbl", &HMfTbl, Type::I32, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect},
    {"MfTbu", &HMfTbu, Type::I32, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect},
    {"MfSpr", &HMfSpr, Type::I32, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect},
    {"MtSpr", &HMtSpr, Type::None, 1, {Type::I32, Type::None, Type::None}, kFlagSideEffect},
    {"MfTb", &HMfTb, Type::I32, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect},
    {"Lwarx", &HLwarx, Type::I32, 1, {Type::I32, Type::None, Type::None}, kFlagSideEffect},
    {"Stwcx", &HStwcx, Type::I32, 2, {Type::I32, Type::I32, Type::None}, kFlagSideEffect},
};
static_assert(sizeof(kHelpers) / sizeof(kHelpers[0]) == static_cast<size_t>(HelperId::Count));

const HelperInfo kInvalid = {"?", nullptr, Type::None, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect};

}  // namespace

const HelperInfo& GetHelperInfo(HelperId id) {
    const auto i = static_cast<size_t>(id);
    return i < static_cast<size_t>(HelperId::Count) ? kHelpers[i] : kInvalid;
}

}  // namespace poyo::ir
