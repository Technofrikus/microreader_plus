#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <string>

#include "microreader/CrashInfo.h"

using namespace microreader::crash_info;

TEST(CrashInfo, SealedRecordIsValid) {
  CrashRecord r;
  EXPECT_FALSE(valid(r));
  r.free = 1234;
  seal(r);
  EXPECT_TRUE(valid(r));
  r.free = 1235;  // changed after sealing
  EXPECT_FALSE(valid(r));
}

TEST(CrashInfo, GarbageIsRejected) {
  CrashRecord r;
  std::memset(&r, 0xA5, sizeof(r));
  EXPECT_FALSE(valid(r));
  r.magic = kMagic;  // right magic, wrong checksum
  EXPECT_FALSE(valid(r));
}

TEST(CrashInfo, CrashResetReasons) {
  EXPECT_TRUE(is_crash_reset(4));   // panic
  EXPECT_TRUE(is_crash_reset(5));   // interrupt watchdog
  EXPECT_TRUE(is_crash_reset(6));   // task watchdog
  EXPECT_TRUE(is_crash_reset(7));   // other watchdog
  EXPECT_TRUE(is_crash_reset(9));   // brownout
  EXPECT_FALSE(is_crash_reset(1));  // power-on
  EXPECT_FALSE(is_crash_reset(3));  // software restart
  EXPECT_FALSE(is_crash_reset(8));  // deep-sleep wake
  EXPECT_FALSE(is_crash_reset(11)); // USB (flashing)
}

TEST(CrashInfo, CopyTailFitsWhole) {
  char b[16];
  copy_tail(b, sizeof(b), "short.epub");
  EXPECT_STREQ(b, "short.epub");
  copy_tail(b, sizeof(b), nullptr);
  EXPECT_STREQ(b, "");
}

TEST(CrashInfo, CopyTailKeepsFileName) {
  char b[16];
  copy_tail(b, sizeof(b), "/sdcard/books/long/dir/kollaps.epub");
  EXPECT_STREQ(b, "kollaps.epub");
}

TEST(CrashInfo, CopyTailKeepsEndOfLongName) {
  char b[8];
  copy_tail(b, sizeof(b), "/sdcard/books/abcdefghij.epub");
  EXPECT_STREQ(b, "ij.epub");
  EXPECT_EQ(std::strlen(b), sizeof(b) - 1);
}

TEST(CrashInfo, FormatRow) {
  CrashRecord r;
  r.boot = 968;
  r.uptime_ms = 120000;
  r.free = 30000;
  r.largest = 2800;
  r.min_free = 2100;
  r.fail_count = 2;
  r.fail_size = 2912;
  r.fail_free = 9000;
  r.fail_largest = 2048;
  r.fail_uptime_ms = 121000;
  copy_tail(r.screen, sizeof(r.screen), "Reader");
  copy_tail(r.book, sizeof(r.book), "Diamond, Kollaps.epub");
  char row[256];
  format_row(row, sizeof(row), 969, 4, r);
  EXPECT_EQ(std::string(row),
            "969,4,968,120000,Reader,Diamond; Kollaps.epub,30000,2800,2100,2,2912,9000,2048,121000\n");
  // Same number of fields as the header.
  auto fields = [](const char* s) { return std::count(s, s + std::strlen(s), ','); };
  EXPECT_EQ(fields(row), fields(kCsvHeader));
}
