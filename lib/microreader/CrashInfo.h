#pragma once

// Heap state just before a crash, written to <data_dir>/crash_log.csv on the
// boot after it.
//
// The core dump keeps only the task stacks, so it shows *where* an allocation
// failed but not what the heap looked like. The platform keeps a CrashRecord
// in memory that survives a panic reset (ESP32: RTC_NOINIT) and updates it
//   - on every button press and every few seconds (Application::update):
//     screen, open book, free heap, largest block, minimum free since boot;
//   - from the heap's failed-allocation callback: requested size and the heap
//     at that moment (the allocation that aborts is the last one recorded).
// On the next boot, if the reset was a crash (panic, watchdog, brownout), the
// platform hands the record to Application, which appends one CSV row.
//
// Header-only and platform-free so it can be unit-tested.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace microreader {
namespace crash_info {

inline constexpr uint32_t kMagic = 0x48454150;  // "HEAP"

struct CrashRecord {
  uint32_t magic = 0;
  uint32_t boot = 0;       // boot_count of the session that wrote it (0 = before it was known)
  uint32_t uptime_ms = 0;  // at the last sample
  uint32_t free = 0;       // free heap at the last sample
  uint32_t largest = 0;    // largest free block at the last sample
  uint32_t min_free = 0;   // minimum free heap since boot, at the last sample
  uint32_t fail_count = 0;      // failed allocations this session (nothrow ones included)
  uint32_t fail_size = 0;       // last failed allocation: requested bytes
  uint32_t fail_free = 0;       //   free heap then
  uint32_t fail_largest = 0;    //   largest free block then
  uint32_t fail_uptime_ms = 0;  //   time since boot (esp_timer)
  char screen[16] = {};
  char book[48] = {};  // tail of the file name, so the distinguishing part survives
  uint32_t check = 0;
};

// Checksum over everything but `check`. RTC_NOINIT memory holds garbage after
// a power-on; magic + checksum reject it.
inline uint32_t checksum(const CrashRecord& r) {
  const auto* p = reinterpret_cast<const uint8_t*>(&r);
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < offsetof(CrashRecord, check); ++i)
    h = (h ^ p[i]) * 16777619u;
  return h;
}

inline void seal(CrashRecord& r) {
  r.magic = kMagic;
  r.check = checksum(r);
}

inline bool valid(const CrashRecord& r) {
  return r.magic == kMagic && r.check == checksum(r);
}

// Reset reasons (esp_reset_reason_t) after which the record is worth logging:
// panic, interrupt/task/other watchdog, brownout.
inline bool is_crash_reset(int reset_reason) {
  return reset_reason == 4 || reset_reason == 5 || reset_reason == 6 || reset_reason == 7 || reset_reason == 9;
}

// Copies s into dst (size n, NUL-terminated). If s is longer, keeps its
// file name (after the last '/'), and if that is still too long its end.
inline void copy_tail(char* dst, size_t n, const char* s) {
  if (n == 0)
    return;
  if (!s) {
    dst[0] = '\0';
    return;
  }
  size_t len = std::strlen(s);
  if (len >= n) {
    if (const char* slash = std::strrchr(s, '/')) {
      s = slash + 1;
      len = std::strlen(s);
    }
    if (len >= n) {
      s += len - (n - 1);
      len = n - 1;
    }
  }
  std::memcpy(dst, s, len);
  dst[len] = '\0';
}

inline constexpr const char* kCsvHeader =
    "boot,reset_reason,crashed_boot,uptime_ms,screen,book,free,largest,min_free,"
    "fail_count,fail_size,fail_free,fail_largest,fail_uptime_ms\n";

// One CSV row (with '\n'). Commas in the book name become ';'.
inline int format_row(char* out, size_t n, uint32_t boot, int reset_reason, const CrashRecord& r) {
  char book[sizeof(r.book)];
  std::memcpy(book, r.book, sizeof(book));
  book[sizeof(book) - 1] = '\0';
  for (char* c = book; *c; ++c)
    if (*c == ',' || *c == '\n' || *c == '\r')
      *c = ';';
  char screen[sizeof(r.screen)];
  std::memcpy(screen, r.screen, sizeof(screen));
  screen[sizeof(screen) - 1] = '\0';
  return std::snprintf(out, n, "%lu,%d,%lu,%lu,%s,%s,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu\n", (unsigned long)boot,
                       reset_reason, (unsigned long)r.boot, (unsigned long)r.uptime_ms, screen, book,
                       (unsigned long)r.free, (unsigned long)r.largest, (unsigned long)r.min_free,
                       (unsigned long)r.fail_count, (unsigned long)r.fail_size, (unsigned long)r.fail_free,
                       (unsigned long)r.fail_largest, (unsigned long)r.fail_uptime_ms);
}

}  // namespace crash_info
}  // namespace microreader
