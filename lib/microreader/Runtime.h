#pragma once

#include <cstdint>
#include <optional>

#include "CrashInfo.h"

#include "Input.h"
#include "display/DeviceConfig.h"

namespace microreader {

class IRuntime {
 public:
  virtual ~IRuntime() = default;

  virtual bool should_continue() const = 0;
  virtual uint32_t frame_time_ms() const = 0;
  virtual void wait_next_frame() = 0;

  // Read battery level (0-100 percentage).
  // Returns empty optional if the platform does not have a battery.
  virtual std::optional<uint8_t> battery_percentage() const = 0;

  // The device model this runtime is running on (X3 or X4).
  // Default returns X4; platform runtimes override with the detected model.
  virtual DeviceModel device_model() const {
    return DeviceModel::X4;
  }

  // Read raw battery voltage in millivolts (no hysteresis, always fresh).
  // Returns empty optional if the platform does not have a battery ADC.
  virtual std::optional<int> battery_voltage_mv() const { return std::nullopt; }

  // Crash diagnostics (see CrashInfo.h). note_state() samples the heap and
  // keeps it, with the screen and book, where it survives a crash reset.
  // take_crash_record() returns the previous session's record once, if this
  // boot follows a crash. Platforms without such memory do nothing.
  virtual void note_state(const char* /*screen*/, const char* /*book*/, uint32_t /*boot*/) {}
  virtual bool take_crash_record(crash_info::CrashRecord& /*out*/, int& /*reset_reason*/) { return false; }

  // Optional step-mode support for debugging.
  // step_mode() returns true when the loop should pause between ticks.
  // consume_step() returns true (exactly once per press) when the user
  // has requested one tick to advance.  Default: always run freely.
  virtual bool step_mode() const {
    return false;
  }
  virtual bool consume_step() {
    return false;
  }

  // Yield to the OS/RTOS scheduler.  Call inside tight loops to avoid
  // starving background tasks (e.g. the ESP32 watchdog).
  virtual void yield() {}
};

}  // namespace microreader
