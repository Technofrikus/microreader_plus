#pragma once

#include <cstdint>
#include <functional>

#include "FontManager.h"
#include "DebugConfig.h"
#include "Input.h"
#include "LowBattery.h"
#include "Runtime.h"
#include "ScreenManager.h"
#include "display/DrawBuffer.h"
#include "screens/ChapterSelectScreen.h"
#include "screens/DeleteConfirmScreen.h"
#ifdef ESP_PLATFORM
#include "screens/FirmwareUpdateScreen.h"
#endif
#include "screens/IScreen.h"
#include "screens/LinksScreen.h"
#include "screens/MainMenu.h"
#include "screens/ReaderOptionsScreen.h"
#include "screens/ReaderScreen.h"
#include "screens/SettingsScreen.h"
#include "screens/SleepImageScreen.h"
#include "screens/BluetoothScreen.h"
#include "screens/demo/BouncingBallDemo.h"
#include "screens/demo/GrayscaleDemo.h"

namespace microreader {

// All navigable screens in the application.
enum class ControlMode : uint8_t {
  Default = 0,
  SideInverted = 1,
  FrontInverted = 2,
  Inverted = 3
};

enum class ScreenId : uint8_t {
  None = 0,
  MainMenu,
  Reader,
  Settings,
  ReaderOptions,
  ChapterSelect,
  Links,
  DeleteConfirm,
  FirmwareUpdate,
  SleepImage,
  Bluetooth,
  BouncingBall,
  GrayscaleDemo,
};

class Application {
 public:
  Application() = default;

  void set_books_dir(const char* dir) {
    menu_.set_books_dir(dir);
  }

  void set_data_dir(const char* dir) {
    data_dir_ = dir;
    reader_.set_data_dir(dir ? dir : "");
    settings_.set_data_dir(dir);
  }

  // The input source the main loop polls. Set by run_loop_iteration() so a
  // screen doing long blocking work can check for a button press mid-way
  // instead of only between ticks.
  void set_input_source(IInputSource* input) {
    input_ = input;
  }
  // Presses accumulated since the last poll (which this consumes). Empty when
  // no input source has been set.
  ButtonState poll_input() {
    return input_ ? input_->poll_buttons() : ButtonState{};
  }

  // Path to data directory for settings/state persistence
  const char* data_dir_ = nullptr;

  // Path to the single unified settings file (cached after set_data_dir)
  std::string settings_path_;
  // Book path to auto-open on next start() (set by load_settings_)
  std::string pending_book_path_;
  // Screen to auto-open on next start() (set by load_settings_)
  std::string pending_screen_;

  // Save all persistent state to the settings file
  void save_settings_();
  // Load all persistent state from the settings file
  void load_settings_();
  // Common sleep sequence (save state, show sleep image, set running_=false)
  void do_sleep_(DrawBuffer& buf);

  // Sleep screen showing the current (or last-read) book's cover.
  // Returns false when there is no usable cover, so the caller can fall back.
  bool show_cover_sleep_(DrawBuffer& buf);

  // Put one sleep-image value on the panel, leaving it powered down. `value`
  // uses the encoding of sleep_image_path_, except that auto-cycle has already
  // been resolved to a concrete image by the caller.
  bool show_sleep_value_(const std::string& value, DrawBuffer& buf);

  // Append a row to battery_log.csv for power-off drain diagnostics.
  // event is "BOOT" or "SLEEP". No-op if data_dir_ or runtime_ is unset.
  void log_battery_event_(const char* event);

  // Crash diagnostics (CrashInfo.h): note_state_() hands the screen and book
  // to the runtime, which samples the heap; log_previous_crash_() appends the
  // crashed session's record to crash_log.csv on the boot after a crash.
  void note_state_(IRuntime& runtime);
  void log_previous_crash_();

  // Low battery: save state, put the charge icon on the glass, stop running.
  void do_low_battery_sleep_(DrawBuffer& buf);

  // Font management. set_reader_font() also propagates to the reader screen.
  void set_reader_font(const BitmapFontSet* fonts) {
    reader_font_ = fonts;
    reader_.set_fonts(fonts);
    if (fonts && fonts->num_fonts() > 0) {
      ReaderSettings& settings = reader_.reader_settings();
      const uint8_t resolved = static_cast<uint8_t>(fonts->clamp_size_index(settings.font_size_idx));
      if (resolved != settings.font_size_idx) {
        settings.font_size_idx = resolved;
        // During start(), the screen stack is still empty; saving there would
        // overwrite the restored screen with "menu". start() persists the
        // normalized value after it has rebuilt the stack instead.
        if (!settings_path_.empty() && !screen_mgr_.empty())
          save_settings_();
      }
    }
  }
  void set_font_manager(FontManager* fm) {
    font_manager_ = fm;
  }
  FontManager* font_manager() const {
    return font_manager_;
  }
  ReaderSettings& reader_settings() {
    return reader_.reader_settings();
  }
  const ReaderSettings& reader_settings() const {
    return reader_.reader_settings();
  }

  // Optional callback for "Invalidate Font" in the Settings menu (ESP32 only).
  void set_invalidate_font_fn(std::function<void()> fn) {
    invalidate_font_fn_ = std::move(fn);
  }
  // Called right before the low-battery icon is drawn, so the platform can
  // remember (in NVS) that the icon is on the glass even if the refresh
  // browns the chip out half-way. The next boot then stays asleep quietly
  // until the battery has recovered (see low_battery::boot_action()).
  void set_low_battery_latch_fn(std::function<void()> fn) {
    low_battery_latch_fn_ = std::move(fn);
  }
  // External power present (USB connected): the low-battery guard is off.
  void set_external_power(bool v) {
    external_power_ = v;
  }

  void invalidate_font() {
    if (invalidate_font_fn_)
      invalidate_font_fn_();
  }
  bool has_invalidate_font_fn() const {
    return static_cast<bool>(invalidate_font_fn_);
  }

  ReaderScreen* reader() {
    return &reader_;
  }
  // Returns true when the Reader is the top/active screen — used by the main
  // loop to decide whether scratch-needing index ops (Add/Rename) must be
  // deferred to avoid corrupting display buffers the Reader is rendering to.
  bool is_reader_active() const {
    return screen_mgr_.top() == &reader_;
  }
  // Returns the name() of the top/active screen for serial diagnostics.
  const char* top_screen_name() const {
    IScreen* top = screen_mgr_.top();
    return top ? top->name() : "none";
  }
  SettingsScreen* settings() {
    return &settings_;
  }
  ReaderOptionsScreen* reader_options() {
    return &reader_options_;
  }
  ChapterSelectScreen* chapter_select() {
    return &chapter_select_;
  }
  LinksScreen* links_screen() {
    return &links_screen_;
  }
  MainMenu* main_menu() {
    return &menu_;
  }
  DeleteConfirmScreen* delete_confirm() {
    return &delete_confirm_;
  }
  SleepImageScreen* sleep_image_screen() {
    return &sleep_image_screen_;
  }

  // Bluetooth HID remote; nullptr on platforms without one.
  void set_bluetooth(IBluetooth* bt) {
    bluetooth_ = bt;
  }
  IBluetooth* bluetooth() const {
    return bluetooth_;
  }

  ControlMode reader_controls() const {
    return reader_controls_;
  }
  void set_reader_controls(ControlMode v) {
    reader_controls_ = v;
    save_settings_();
  }

  ControlMode menu_controls() const {
    return menu_controls_;
  }
  void set_menu_controls(ControlMode v) {
    menu_controls_ = v;
    save_settings_();
  }

  bool reader_side_inverted() const {
    return reader_controls_ == ControlMode::SideInverted || reader_controls_ == ControlMode::Inverted;
  }
  bool reader_front_inverted() const {
    return reader_controls_ == ControlMode::FrontInverted || reader_controls_ == ControlMode::Inverted;
  }
  bool menu_side_inverted() const {
    return menu_controls_ == ControlMode::SideInverted || menu_controls_ == ControlMode::Inverted;
  }
  bool menu_front_inverted() const {
    return menu_controls_ == ControlMode::FrontInverted || menu_controls_ == ControlMode::Inverted;
  }

  bool rotate_display() const {
    return rotate_display_;
  }
  void set_rotate_display(bool v) {
    rotate_display_ = v;
    save_settings_();
  }

  int menu_font_size() const {
    return menu_font_size_;
  }
  void set_menu_font_size(int v) {
    menu_font_size_ = v;
    ListMenuScreen::set_font_size(v);
    save_settings_();
  }

  const std::string& custom_font_path() const {
    return custom_font_path_;
  }
  void set_custom_font_path(const std::string& path) {
    custom_font_path_ = path;
    save_settings_();
  }

  // Empty string = auto-cycle through all images on each sleep.
  const std::string& sleep_image_path() const {
    return sleep_image_path_;
  }
  void set_sleep_image_path(const std::string& path) {
    sleep_image_path_ = path;
    save_settings_();
  }

  // Show a sleep image without sleeping, so the picker can preview exactly
  // what a sleep would put on the glass. Clobbers both display buffers and
  // leaves the panel powered down — the caller must repaint with a full
  // refresh. Returns false if nothing reached the panel.
  bool preview_sleep_image(const std::string& value, DrawBuffer& buf) {
    return show_sleep_value_(value, buf);
  }

  const std::string& installed_font_path() const {
    return installed_font_path_;
  }
  void set_installed_font_path(const std::string& path) {
    installed_font_path_ = path;
    save_settings_();
  }

  BookSortOrder sort_order() const {
    return menu_.sort_order();
  }
  void set_sort_order(BookSortOrder order) {
    menu_.set_sort_order(order);
    save_settings_();
  }

  // Called by MainMenu when the user opens a book: updates the open-order
  // counter in the index and persists both the index and settings. `buf`
  // (when available) is used to index the book on the fly (extracting
  // title/author) if it was added to the SD card outside the upload
  // pipeline and isn't in the index yet — otherwise set_last_opened() would
  // silently no-op and the book could never appear in the Recent section.
  void record_book_opened(const std::string& path, DrawBuffer* buf = nullptr);

  // Navigate to a screen: push on top of the current screen (current stays on stack).
  // Or replace the current screen (pop it first, then push the new one).
  // safe to call from within a screen's update(); the transition happens after update() returns.
  void push_screen(ScreenId id) {
    pending_push_ = id;
    pending_replace_ = ScreenId::None;
    pending_pop_count_ = 0;
  }
  void replace_screen(ScreenId id) {
    pending_push_ = ScreenId::None;
    pending_replace_ = id;
    pending_pop_count_ = 0;
  }
  void pop_screen(int count = 1) {
    pending_push_ = ScreenId::None;
    pending_replace_ = ScreenId::None;
    pending_pop_count_ = count;
  }

  bool has_pending_transition() const {
    return pending_push_ != ScreenId::None || pending_replace_ != ScreenId::None || pending_pop_count_ > 0;
  }

  void start(DrawBuffer& buf, IRuntime& runtime);

  // Reset the inactivity timer so the device won't sleep. Call each tick
  // whenever an external connection (e.g. USB serial) is active.
  void keep_awake() { inactivity_ms_ = 0; }
  // Auto-open a book by path (skips menu, for debugging).
  void auto_open_book(const char* epub_path, DrawBuffer& buf, IRuntime& runtime);
  void update(const ButtonState& buttons, uint32_t dt_ms, DrawBuffer& buf, IRuntime& runtime);
  bool running() const;
  uint64_t tick_count() const;
  uint32_t uptime_ms() const;

 private:
  ButtonState buttons_{};
  uint64_t ticks_ = 0;
  uint32_t uptime_ms_ = 0;
#if MR_DIAGNOSTIC_LOG
  uint32_t diag_heartbeat_ms_ = 0;
#endif
  uint32_t crash_note_ms_ = 0;  // time since the last note_state_()

  bool started_ = false;
  bool running_ = true;

  IInputSource* input_ = nullptr;
  IRuntime* runtime_ = nullptr;       // cached in start() for log_battery_event_()
  uint32_t boot_count_ = 0;           // incremented each boot, persisted to dedicated file

  static constexpr uint32_t kSleepTimeoutMs = 10u * 60u * 1000u;  // 10 minutes
  uint32_t inactivity_ms_ = 0;

  ControlMode reader_controls_ = ControlMode::Default;
  ControlMode menu_controls_ = ControlMode::Default;
  bool rotate_display_ = false;
  int menu_font_size_ = 0;
  uint16_t open_counter_ = 0;  // monotonically increasing; incremented each time a book is opened

  std::string custom_font_path_;
  std::string installed_font_path_;
  std::string sleep_image_path_;  // empty = auto-cycle
  int sleep_image_idx_ = 0;

  ScreenManager screen_mgr_;

  MainMenu menu_;
  ReaderScreen reader_;
  SettingsScreen settings_;
  ReaderOptionsScreen reader_options_;
  ChapterSelectScreen chapter_select_;
  LinksScreen links_screen_;
  DeleteConfirmScreen delete_confirm_;
  SleepImageScreen sleep_image_screen_;
  BluetoothScreen bluetooth_screen_;
  IBluetooth* bluetooth_ = nullptr;
#ifdef ESP_PLATFORM
  FirmwareUpdateScreen firmware_update_;
#endif

#ifdef MICROREADER_ENABLE_DEMOS
  BouncingBallDemo bouncing_ball_;
  GrayscaleDemo grayscale_demo_;
#endif

  ScreenId pending_push_ = ScreenId::None;
  ScreenId pending_replace_ = ScreenId::None;

  int pending_pop_count_ = 0;
  // Set whenever a screen transition (push/replace/pop) is applied. The next
  // update() consumes it to discard button presses that accumulated in the
  // hardware queue during the transition (or during a blocking on_select /
  // on_start that triggered it), preventing phantom navigation afterwards.
  bool pending_transition_ = false;

  const BitmapFontSet* reader_font_ = nullptr;
  FontManager* font_manager_ = nullptr;
  std::function<void()> invalidate_font_fn_;
  std::function<void()> low_battery_latch_fn_;
  low_battery::Guard low_battery_;
  bool external_power_ = false;

  IScreen* screen_for_(ScreenId id);
};

}  // namespace microreader
