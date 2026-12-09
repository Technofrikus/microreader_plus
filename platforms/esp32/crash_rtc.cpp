#include "crash_rtc.h"

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

namespace ci = microreader::crash_info;

namespace {

RTC_NOINIT_ATTR ci::CrashRecord g_rec;

ci::CrashRecord s_prev;
int s_prev_reason = 0;
bool s_have_prev = false;

// Writers: the main task (note) and any task whose allocation fails (the
// callback, e.g. NimBLE). Heap figures are read outside the lock: the heap
// functions take the heap's own lock.
portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

uint32_t now_ms() {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

// Every failed allocation counts: malloc()/new report caps MALLOC_CAP_DEFAULT,
// not MALLOC_CAP_8BIT, so filtering on caps would drop exactly those.
void on_alloc_failed(size_t size, uint32_t /*caps*/, const char* /*function_name*/) {
  const uint32_t free = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  const uint32_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  const uint32_t t = now_ms();
  portENTER_CRITICAL(&s_mux);
  g_rec.fail_count++;
  g_rec.fail_size = static_cast<uint32_t>(size);
  g_rec.fail_free = free;
  g_rec.fail_largest = largest;
  g_rec.fail_uptime_ms = t;
  ci::seal(g_rec);
  portEXIT_CRITICAL(&s_mux);
}

}  // namespace

namespace crash_rtc {

void init() {
  const int reason = static_cast<int>(esp_reset_reason());
  if (ci::is_crash_reset(reason) && ci::valid(g_rec)) {
    s_prev = g_rec;
    s_prev_reason = reason;
    s_have_prev = true;
  }
  g_rec = ci::CrashRecord{};
  ci::seal(g_rec);
  heap_caps_register_failed_alloc_callback(on_alloc_failed);
}

void note(const char* screen, const char* book, uint32_t boot) {
  const uint32_t free = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  const uint32_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  const uint32_t min_free = heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);
  const uint32_t t = now_ms();
  char scr[sizeof(g_rec.screen)];
  char bk[sizeof(g_rec.book)];
  ci::copy_tail(scr, sizeof(scr), screen);
  ci::copy_tail(bk, sizeof(bk), book);
  portENTER_CRITICAL(&s_mux);
  g_rec.boot = boot;
  g_rec.uptime_ms = t;
  g_rec.free = free;
  g_rec.largest = largest;
  g_rec.min_free = min_free;
  __builtin_memcpy(g_rec.screen, scr, sizeof(scr));
  __builtin_memcpy(g_rec.book, bk, sizeof(bk));
  ci::seal(g_rec);
  portEXIT_CRITICAL(&s_mux);
}

bool take(ci::CrashRecord& out, int& reset_reason) {
  if (!s_have_prev)
    return false;
  s_have_prev = false;
  out = s_prev;
  reset_reason = s_prev_reason;
  return true;
}

}  // namespace crash_rtc
