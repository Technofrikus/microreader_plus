#pragma once

// Low-battery shutdown: decide when the battery is too low to keep running,
// and draw the "please charge" icon that stays on the e-ink glass while the
// device sleeps.
//
// Why: an empty battery used to make the reader just stop. The display
// refresh draws a current peak, the voltage sags below the brownout level, the
// chip resets mid-refresh and the glass keeps whatever (half) frame it had.
// Every press of the power button repeats that. Instead the reader now shuts
// down on its own while there is still enough charge for one clean refresh,
// and at boot it refuses to start until the battery has recovered.
//
// Header-only and platform-free so the decisions are unit-tested.

#include <cstdint>
#include <optional>

#include "display/DrawBuffer.h"

namespace microreader {

namespace low_battery {

// Below this (several readings in a row while running) the reader shuts
// down. Chosen from an X3's battery_log.csv (2026-12): the last sessions
// before the battery gave out ended in a normal sleep at 3228 and 3161 mV
// (measured right after the sleep-image refresh, i.e. sagging), then a boot
// at 3313 mV died during use and one at 3081 mV died at once. The battery
// cut out without a brownout reset (every boot logged reset_reason 1 =
// power-on), so there is no warning from the chip: this check is the only
// one. On the X4's ADC curve 3250 mV is ~0 %.
inline constexpr int kShutdownMv = 3250;
// After a low-battery shutdown or a brownout reset the reader only boots again
// from this voltage on. The hysteresis stops a rested battery that bounced
// back just above kShutdownMv from booting, drawing a page and shutting down
// again on every press.
inline constexpr int kBootMv = 3450;
// Readings outside this range are measurement failures, not a battery.
inline constexpr int kMinPlausibleMv = 2500;
inline constexpr int kMaxPlausibleMv = 5000;

inline constexpr uint32_t kSampleIntervalMs = 15000;
inline constexpr int kSamplesNeeded = 3;  // consecutive low samples (~30-45 s)

inline bool plausible(std::optional<int> mv) {
  return mv.has_value() && *mv >= kMinPlausibleMv && *mv <= kMaxPlausibleMv;
}

// Runtime check, fed from the main loop. A single reading never shuts the
// device down: the voltage dips while the panel refreshes or the radio sends,
// so it takes kSamplesNeeded low readings in a row, kSampleIntervalMs apart.
class Guard {
 public:
  // Advance time; true when a new sample should be taken.
  bool tick(uint32_t dt_ms) {
    elapsed_ms_ += dt_ms;
    if (elapsed_ms_ < kSampleIntervalMs)
      return false;
    elapsed_ms_ = 0;
    return true;
  }

  // Feed one reading. Returns true when the reader must shut down.
  // External power (USB) and unusable readings reset the count.
  bool sample(std::optional<int> mv, bool external_power) {
    if (external_power || !plausible(mv) || *mv >= kShutdownMv) {
      low_count_ = 0;
      return false;
    }
    if (low_count_ < kSamplesNeeded)
      ++low_count_;
    return low_count_ >= kSamplesNeeded;
  }

  int low_count() const {
    return low_count_;
  }

 private:
  uint32_t elapsed_ms_ = 0;
  int low_count_ = 0;
};

enum class BootAction : uint8_t {
  Normal,      // battery fine: boot as usual (and clear the latch)
  ShowIcon,    // too low, icon not on the glass yet: draw it, then sleep
  SleepQuiet,  // too low, icon already shown: go straight back to sleep
};

// `latched`: the icon was drawn by an earlier shutdown and is still on the
// glass. `brownout_reset`: the chip was reset by the brownout detector, i.e.
// the battery gave out without the guard catching it.
inline BootAction boot_action(std::optional<int> mv, bool latched, bool brownout_reset) {
  if (!plausible(mv))
    return BootAction::Normal;  // no measurement: never lock the user out
  const int needed = (latched || brownout_reset) ? kBootMv : kShutdownMv;
  if (*mv >= needed)
    return BootAction::Normal;
  return latched ? BootAction::SleepQuiet : BootAction::ShowIcon;
}

// --- Icon ---------------------------------------------------------------------
// An empty battery standing upright with a lightning bolt inside: "charge
// me". No text, so it needs no font and reads the same in every language.
// Geometry in portrait logical coordinates, centred on the screen.

inline constexpr int kBodyW = 200;
inline constexpr int kBodyH = 340;
inline constexpr int kWall = 14;
inline constexpr int kCapW = 84;
inline constexpr int kCapH = 30;
// Bolt outline in a 100 x 180 unit box, scaled into the body.
inline constexpr int kBoltUnitsW = 100;
inline constexpr int kBoltUnitsH = 180;
inline constexpr int kBoltW = 130;
inline constexpr int kBoltH = 234;
inline constexpr int kBoltPts[][2] = {
    {58, 0}, {4, 106}, {44, 106}, {30, 180}, {96, 66}, {56, 66}, {84, 0},
};
inline constexpr int kBoltN = sizeof(kBoltPts) / sizeof(kBoltPts[0]);

struct IconLayout {
  int body_x, body_y;  // top-left of the battery body (below the cap)
  int bolt_x, bolt_y;  // top-left of the bolt box
};

inline IconLayout icon_layout(int screen_w, int screen_h) {
  IconLayout l{};
  const int total_h = kCapH + kBodyH;
  l.body_x = (screen_w - kBodyW) / 2;
  l.body_y = (screen_h - total_h) / 2 + kCapH;
  l.bolt_x = l.body_x + (kBodyW - kBoltW) / 2;
  l.bolt_y = l.body_y + (kBodyH - kBoltH) / 2;
  return l;
}

// Scanline fill of the bolt polygon (even-odd rule; it is not convex).
inline void fill_bolt(DrawBuffer& buf, int ox, int oy) {
  for (int y = 0; y < kBoltH; ++y) {
    // Sample at the pixel centre, in polygon units.
    const float uy = (y + 0.5f) * kBoltUnitsH / kBoltH;
    float xs[kBoltN];
    int n = 0;
    for (int i = 0; i < kBoltN; ++i) {
      const float x0 = static_cast<float>(kBoltPts[i][0]), y0 = static_cast<float>(kBoltPts[i][1]);
      const float x1 = static_cast<float>(kBoltPts[(i + 1) % kBoltN][0]);
      const float y1 = static_cast<float>(kBoltPts[(i + 1) % kBoltN][1]);
      if ((uy >= y0) == (uy >= y1))
        continue;  // edge does not cross this scanline (horizontal edges included)
      xs[n++] = x0 + (uy - y0) * (x1 - x0) / (y1 - y0);
    }
    for (int i = 1; i < n; ++i)  // insertion sort, n <= 7
      for (int j = i; j > 0 && xs[j] < xs[j - 1]; --j) {
        const float t = xs[j];
        xs[j] = xs[j - 1];
        xs[j - 1] = t;
      }
    for (int i = 0; i + 1 < n; i += 2) {
      const int x1 = ox + static_cast<int>(xs[i] * kBoltW / kBoltUnitsW + 0.5f);
      const int x2 = ox + static_cast<int>(xs[i + 1] * kBoltW / kBoltUnitsW + 0.5f);
      buf.fill_row(oy + y, x1, x2, /*white=*/false);
    }
  }
}

// Draw the icon into the render buffer (portrait), without refreshing.
inline void draw_icon(DrawBuffer& buf) {
  buf.set_rotation(Rotation::Deg90);
  buf.fill(true);
  const IconLayout l = icon_layout(buf.width(), buf.height());
  // Body: black block with a white inside = thick outline.
  buf.fill_rect(l.body_x, l.body_y, kBodyW, kBodyH, false);
  buf.fill_rect(l.body_x + kWall, l.body_y + kWall, kBodyW - 2 * kWall, kBodyH - 2 * kWall, true);
  // Terminal cap on top.
  buf.fill_rect(l.body_x + (kBodyW - kCapW) / 2, l.body_y - kCapH, kCapW, kCapH, false);
  fill_bolt(buf, l.bolt_x, l.bolt_y);
}

// Put the icon on the glass and power the panel down. The frame stays
// visible without power until the next boot.
inline void show_icon(DrawBuffer& buf) {
  draw_icon(buf);
  buf.full_refresh(RefreshMode::Half, /*turnOffScreen=*/true);
  buf.deep_sleep();
}

}  // namespace low_battery

}  // namespace microreader
