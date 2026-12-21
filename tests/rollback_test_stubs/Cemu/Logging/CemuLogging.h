#pragma once
#include <cstdint>
using sint64 = int64_t;
using uint64 = uint64_t;
using uint32 = uint32_t;
#define cemu_assert_debug(x) ((void)0)
enum class LogType { Force };
template <typename... Args>
inline void cemuLog_log(LogType, const char*, Args&&...) {}
