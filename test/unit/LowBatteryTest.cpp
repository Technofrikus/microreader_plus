#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "microreader/LowBattery.h"
#include "microreader/display/DrawBuffer.h"

using namespace microreader;
namespace lb = microreader::low_battery;

namespace {

constexpr int kLow = lb::kShutdownMv - 50;
constexpr int kOk = lb::kShutdownMv + 50;

TEST(LowBatteryGuard, SamplesOnlyAfterInterval) {
  lb::Guard g;
  EXPECT_FALSE(g.tick(lb::kSampleIntervalMs - 1));
  EXPECT_TRUE(g.tick(1));
  EXPECT_FALSE(g.tick(1));
}

TEST(LowBatteryGuard, NeedsConsecutiveLowSamples) {
  lb::Guard g;
  for (int i = 0; i < lb::kSamplesNeeded - 1; ++i)
    EXPECT_FALSE(g.sample(kLow, false));
  EXPECT_TRUE(g.sample(kLow, false));
}

TEST(LowBatteryGuard, GoodReadingResetsCount) {
  lb::Guard g;
  for (int i = 0; i < lb::kSamplesNeeded - 1; ++i)
    g.sample(kLow, false);
  EXPECT_FALSE(g.sample(kOk, false));
  EXPECT_EQ(g.low_count(), 0);
  EXPECT_FALSE(g.sample(kLow, false));
}

TEST(LowBatteryGuard, ExternalPowerAndBadReadingsNeverShutDown) {
  lb::Guard g;
  for (int i = 0; i < 10; ++i) {
    EXPECT_FALSE(g.sample(kLow, true));
    EXPECT_FALSE(g.sample(std::nullopt, false));
    EXPECT_FALSE(g.sample(0, false));      // failed ADC read
    EXPECT_FALSE(g.sample(8190, false));   // saturated ADC
  }
}

TEST(LowBatteryBoot, NormalWhenBatteryFineOrUnknown) {
  EXPECT_EQ(lb::boot_action(kOk, false, false), lb::BootAction::Normal);
  EXPECT_EQ(lb::boot_action(std::nullopt, true, true), lb::BootAction::Normal);
  EXPECT_EQ(lb::boot_action(lb::kBootMv, true, false), lb::BootAction::Normal);
}

TEST(LowBatteryBoot, ShowsIconOnceThenSleepsQuietly) {
  EXPECT_EQ(lb::boot_action(kLow, false, false), lb::BootAction::ShowIcon);
  EXPECT_EQ(lb::boot_action(kLow, true, false), lb::BootAction::SleepQuiet);
}

TEST(LowBatteryBoot, HysteresisAfterShutdownOrBrownout) {
  const int bounced = (lb::kShutdownMv + lb::kBootMv) / 2;  // rested battery
  EXPECT_EQ(lb::boot_action(bounced, false, false), lb::BootAction::Normal);
  EXPECT_EQ(lb::boot_action(bounced, true, false), lb::BootAction::SleepQuiet);
  EXPECT_EQ(lb::boot_action(bounced, false, true), lb::BootAction::ShowIcon);
}

class CapturingDisplay final : public IDisplay {
 public:
  void full_refresh(const uint8_t* pixels, RefreshMode, bool turn_off, bool) override {
    frame_.assign(pixels, pixels + DeviceConfig::kMaxPixelBytes);
    turn_off_ = turn_off;
  }
  void partial_refresh(const uint8_t*, const uint8_t*) override {}
  void deep_sleep() override {
    slept_ = true;
  }
  std::vector<uint8_t> frame_;
  bool turn_off_ = false;
  bool slept_ = false;
};

// Logical portrait pixel (Deg90) → white? Mirrors DrawBuffer::fill_rect's
// mapping: physical x = ly, physical y = physical_height - 1 - lx.
bool white_at(const std::vector<uint8_t>& frame, const DeviceConfig& cfg, int lx, int ly) {
  const int px = ly;
  const int py = cfg.physical_height - 1 - lx;
  return (frame[py * cfg.stride + px / 8] >> (7 - (px & 7))) & 1;
}

TEST(LowBatteryIcon, DrawsBatteryWithBoltAndSleeps) {
  CapturingDisplay display;
  const DeviceConfig cfg = DeviceConfig::x4();
  DrawBuffer buf(display, cfg);
  lb::show_icon(buf);

  ASSERT_FALSE(display.frame_.empty());
  EXPECT_TRUE(display.turn_off_);
  EXPECT_TRUE(display.slept_);

  const lb::IconLayout l = lb::icon_layout(buf.width(), buf.height());
  const auto& f = display.frame_;
  // Screen corner: white.
  EXPECT_TRUE(white_at(f, cfg, 5, 5));
  // Body wall (left, middle) and the cap: black.
  EXPECT_FALSE(white_at(f, cfg, l.body_x + lb::kWall / 2, l.body_y + lb::kBodyH / 2));
  EXPECT_FALSE(white_at(f, cfg, l.body_x + lb::kBodyW / 2, l.body_y - lb::kCapH / 2));
  // Inside the body, away from the bolt (top-left corner): white.
  EXPECT_TRUE(white_at(f, cfg, l.body_x + lb::kWall + 12, l.body_y + lb::kWall + 12));
  // Bolt: the middle bar (unit y 70..104) is solid around unit x 50.
  const int bx = l.bolt_x + 50 * lb::kBoltW / lb::kBoltUnitsW;
  const int by = l.bolt_y + 87 * lb::kBoltH / lb::kBoltUnitsH;
  EXPECT_FALSE(white_at(f, cfg, bx, by));
  // Left of the upper stroke, inside the body: white (the bolt is not a block).
  EXPECT_TRUE(white_at(f, cfg, l.bolt_x + 5, l.bolt_y + 5));
}

}  // namespace
