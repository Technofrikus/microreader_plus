#pragma once

// Keeps a microreader::crash_info::CrashRecord in RTC_NOINIT memory, which
// survives a panic/watchdog/brownout reset, and fills it from the heap's
// failed-allocation callback. See lib/microreader/CrashInfo.h.

#include <cstdint>

#include "microreader/CrashInfo.h"

namespace crash_rtc {

// First thing in app_main: keeps the previous session's record if this boot
// follows a crash, starts a fresh one, registers the failed-alloc callback.
void init();

// Samples the heap and stores it with the current screen and book.
void note(const char* screen, const char* book, uint32_t boot);

// The previous session's record, once, if this boot follows a crash.
bool take(microreader::crash_info::CrashRecord& out, int& reset_reason);

}  // namespace crash_rtc
