#include "ReaderScreen.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "../Application.h"
#include "../DiagnosticLog.h"
#include "../HeapLog.h"
#include "../content/CoverSleep.h"
#include "../display/BlinkImages.h"
#include "../display/ui_font_small.h"
#include "../display/ui_font_medium.h"
#include "../display/ui_font_large.h"

#ifdef ESP_PLATFORM
#include <sys/stat.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#else
#include <chrono>
#include <filesystem>
#endif

namespace microreader {

// Monotonic milliseconds since boot. On ESP32 this is the system timer
// (independent of the RTC, available on both X3 and X4); on desktop it is a
// steady_clock for accurate ETA timing in the emulator.
uint32_t ReaderScreen::now_ms_() {
#ifdef ESP_PLATFORM
  return static_cast<uint32_t>(esp_timer_get_time() / 1000);
#else
  return static_cast<uint32_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
#endif
}

// ---------------------------------------------------------------------------
// ReaderScreen — image size resolution
// ---------------------------------------------------------------------------

// resolve_image_size_ removed — image size resolution is now handled by
// make_image_size_query() (MrbReader.h), stored in image_size_fn_.

bool ReaderScreen::decode_image_to_buffer_(uint16_t img_key, uint32_t offset, DrawBuffer& buf, int dest_x, int dest_y,
                                           uint16_t max_w, uint16_t max_h, uint16_t src_y, uint16_t clip_h) {
  char cache_path[256];
  snprintf(cache_path, sizeof(cache_path), "%s/img_%u_%ux%u.bin", book_cache_dir_.c_str(),
           static_cast<unsigned>(img_key), static_cast<unsigned>(max_w), static_cast<unsigned>(max_h));

  FILE* cache_f = std::fopen(cache_path, "rb");
  if (cache_f) {
    uint16_t header[2] = {0, 0};
    if (std::fread(header, 2, 2, cache_f) == 2) {
      uint16_t cached_w = header[0];
      uint16_t cached_h = header[1];
      uint16_t row_bytes = (cached_w + 7) / 8;
      std::vector<uint8_t> row_buf(row_bytes);
      for (uint16_t r = 0; r < cached_h; ++r) {
        if (std::fread(row_buf.data(), 1, row_bytes, cache_f) != row_bytes)
          break;
        if (r < src_y)
          continue;
        uint16_t dest_row = static_cast<uint16_t>(r - src_y);
        if (clip_h > 0 && dest_row >= clip_h)
          break;
        buf.blit_1bit_row(dest_x, dest_y + dest_row, row_buf.data(), cached_w);
      }
      std::fclose(cache_f);
      return true;
    }
    std::fclose(cache_f);
  }

  StdioZipFile file;
  if (!file.open(path_.c_str()))
    return false;
  ZipEntry entry;
  if (ZipReader::read_local_entry(file, offset, entry) != ZipError::Ok)
    return false;

  FILE* cache_w = std::fopen(cache_path, "wb");
  if (cache_w) {
    uint16_t dummy[2] = {0, 0};
    std::fwrite(dummy, 2, 2, cache_w);
  }

  // Set up a sink that blits each dithered row directly to the DrawBuffer.
  struct BlitCtx {
    DrawBuffer* buf;
    int x, y;
    uint16_t src_y;
    uint16_t clip_h;  // max rows to render (0 = no clip)
    FILE* cache_w;
    uint16_t out_w;
    uint16_t out_h;
  };
  BlitCtx ctx{&buf, dest_x, dest_y, src_y, clip_h, cache_w, 0, 0};
  ImageRowSink sink;
  sink.ctx = &ctx;
  sink.emit_row = [](void* c, uint16_t row, const uint8_t* data, uint16_t width) {
    auto* bc = static_cast<BlitCtx*>(c);
    bc->out_w = width;
    if (row >= bc->out_h)
      bc->out_h = static_cast<uint16_t>(row + 1);

    if (bc->cache_w) {
      uint16_t row_bytes = static_cast<uint16_t>((width + 7) / 8);
      std::fwrite(data, 1, row_bytes, bc->cache_w);
    }

    if (row < bc->src_y)
      return;
    uint16_t dest_row = static_cast<uint16_t>(row - bc->src_y);
    if (bc->clip_h > 0 && dest_row >= bc->clip_h)
      return;
    bc->buf->blit_1bit_row(bc->x, bc->y + dest_row, data, width);
  };

  // Pixel sink for Adam7 interlaced PNGs: writes pixels directly to the
  // DrawBuffer with no intermediate output buffer.  Caching is skipped for
  // Adam7 (pixels arrive out of order so we can't write a sequential cache).
  struct PixelCtx {
    DrawBuffer* buf;
    int x, y;
    uint16_t src_y;
    uint16_t clip_h;
    uint16_t out_w;
    uint16_t out_h;
  };
  PixelCtx pctx{&buf, dest_x, dest_y, src_y, clip_h, 0, 0};
  ImagePixelSink psink;
  psink.ctx = &pctx;
  psink.set_pixel = [](void* c, uint16_t px, uint16_t py, bool white) {
    auto* pc = static_cast<PixelCtx*>(c);
    if (px >= pc->out_w)
      pc->out_w = static_cast<uint16_t>(px + 1);
    if (py >= pc->out_h)
      pc->out_h = static_cast<uint16_t>(py + 1);
    if (py < pc->src_y)
      return;
    uint16_t dest_row = static_cast<uint16_t>(py - pc->src_y);
    if (pc->clip_h > 0 && dest_row >= pc->clip_h)
      return;
    pc->buf->set_pixel(pc->x + static_cast<int>(px), pc->y + static_cast<int>(dest_row), white);
  };

  // Use the active display buffer as the work buffer to avoid a 44KB heap
  // allocation.  The active buffer is safe to overwrite here: it is not
  // needed for this render pass and will be cleared before the next refresh.
  DecodedImage dims;  // only width/height will be set; data stays empty
  auto err = decode_image_from_entry(file, entry, max_w, max_h, dims, buf.scratch_buf2(), DrawBuffer::kBufSize,
                                     /*scale_to_fill=*/true, &sink, &psink);

  if (cache_w) {
    if (err == ImageError::Ok && ctx.out_w > 0 && ctx.out_h > 0) {
      std::fseek(cache_w, 0, SEEK_SET);
      uint16_t header[2] = {ctx.out_w, ctx.out_h};
      std::fwrite(header, 2, 2, cache_w);
    }
    std::fclose(cache_w);
    // Delete cache file if decode failed, or if Adam7 pixel_sink was used
    // (pixels written directly to DrawBuffer, no sequential cache data written).
    if (err != ImageError::Ok || ctx.out_w == 0) {
#ifdef ESP_PLATFORM
      unlink(cache_path);
#else
      std::remove(cache_path);
#endif
    }
  }

  return err == ImageError::Ok;
}

// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Bookmark / key-file helpers (must precede start())
// ---------------------------------------------------------------------------

// FNV-1a 32-bit hash of an arbitrary byte string.
static uint32_t fnv1a_32(const std::string& s) {
  uint32_t h = 2166136261u;
  for (unsigned char c : s)
    h = (h ^ c) * 16777619u;
  return h;
}

// Build a stable, filesystem-safe book key from raw metadata.
// Always produces an 8-char lowercase hex string derived from a hash of
// title + author + language — works for any language/script.
static std::string make_book_key(const EpubMetadata& meta) {
  std::string raw = meta.title;
  if (meta.author && !meta.author->empty()) {
    raw += '|';
    raw += *meta.author;
  }
  if (meta.language && !meta.language->empty()) {
    raw += '|';
    raw += *meta.language;
  }
  char hex[9];
  snprintf(hex, sizeof(hex), "%08lx", static_cast<unsigned long>(fnv1a_32(raw)));
  return std::string(hex);
}

// Build the legacy slug key used by older versions (ASCII-only sanitization).
// Used only when loading, to migrate existing .pos files to the new key.
static std::string make_book_key_legacy(const EpubMetadata& meta, const char* epub_path) {
  auto sanitize = [](const std::string& s) {
    std::string out;
    bool last_dash = false;
    for (unsigned char c : s) {
      if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
        out += static_cast<char>(c);
        last_dash = false;
      } else if (c >= 'A' && c <= 'Z') {
        out += static_cast<char>(c + 32);
        last_dash = false;
      } else if (!last_dash) {
        out += '-';
        last_dash = true;
      }
    }
    while (!out.empty() && out.back() == '-')
      out.pop_back();
    while (!out.empty() && out.front() == '-')
      out.erase(out.begin());
    return out;
  };

  if (!meta.title.empty()) {
    std::string title_part = sanitize(meta.title);
    if (!title_part.empty()) {
      std::string key = title_part;
      if (meta.author && !meta.author->empty()) {
        std::string a = sanitize(*meta.author);
        if (!a.empty()) {
          key += '-';
          key += a;
        }
      }
      if (meta.language && !meta.language->empty()) {
        std::string l = sanitize(*meta.language);
        if (!l.empty()) {
          key += '-';
          key += l;
        }
      }
      if (key.size() > 80)
        key.resize(80);
      return key;
    }
  }
  // Fallback: epub basename.
  const char* name = epub_path;
  const char* sep = std::strrchr(epub_path, '/');
#ifdef _WIN32
  const char* bsep = std::strrchr(epub_path, '\\');
  if (bsep && (!sep || bsep > sep))
    sep = bsep;
#endif
  if (sep)
    name = sep + 1;
  const char* dot = std::strrchr(name, '.');
  size_t len = dot ? static_cast<size_t>(dot - name) : std::strlen(name);
  return std::string(name, len);
}

// ---------------------------------------------------------------------------
// ETA tracking
// ---------------------------------------------------------------------------

// Counts visible text characters (UTF-8 bytes) on the current page by summing
// LayoutWord.len over all PageTextItem lines. This matches the char_count metric
// stored in the MRB index, so the ETA is consistent with progress_pct().
uint32_t ReaderScreen::count_page_chars_() const {
  uint32_t chars = 0;
  for (const auto& item : page_.items) {
    if (const PageTextItem* ti = std::get_if<PageTextItem>(&item)) {
      for (const LayoutWord& w : ti->line.words)
        chars += w.len;
    }
  }
  return chars;
}

void ReaderScreen::track_page_time_() {
  last_valid_reading_ms_ = 0;
  if (page_display_start_ms_ == 0)
    return;

  // Real elapsed time on this page, measured with the monotonic clock.
  // Wrap-safe: unsigned subtraction yields the correct delta as long as the
  // page was shown for less than ~49.7 days (uint32 wrap period).
  uint32_t elapsed_ms = now_ms_() - page_display_start_ms_;
  // Record the measured wall-clock time for the debug overlay, regardless of
  // whether the sample passes the min/max guards (so the raw reading time is
  // always visible).
  last_page_elapsed_ms_ = elapsed_ms;

  // Apply safeguards: only count if within valid range.
  if (elapsed_ms >= kMinPageTimeMs && elapsed_ms <= kMaxPageTimeMs) {
    // Convert page time to ms-per-char (Q16 fixed-point) using the character
    // count of the page that was just displayed. Pages with no text (e.g. image-
    // only pages) are skipped — they would produce a degenerate ratio.
    const uint32_t page_chars = count_page_chars_();
    if (page_chars > 0) {
      // Clamp the raw sample to a sane range before it can skew the average or
      // overflow the Q16 value (a 5-min page with very few chars would wrap).
      uint64_t ms_per_char_q16 = (static_cast<uint64_t>(elapsed_ms) << kMsPerCharShift) / page_chars;
      if (ms_per_char_q16 < kMinMsPerCharQ16)
        ms_per_char_q16 = kMinMsPerCharQ16;
      else if (ms_per_char_q16 > kMaxMsPerCharQ16)
        ms_per_char_q16 = kMaxMsPerCharQ16;
      uint32_t sample_q16 = static_cast<uint32_t>(ms_per_char_q16);

      if (!has_valid_eta_) {
        // With no global/book seed, wait for three pages and use their median.
        // This avoids adopting a single distracted first page as the speed.
        eta_initial_samples_[eta_initial_sample_count_++] = sample_q16;
        if (eta_initial_sample_count_ == eta_initial_samples_.size()) {
          auto samples = eta_initial_samples_;
          if (samples[0] > samples[1]) std::swap(samples[0], samples[1]);
          if (samples[1] > samples[2]) std::swap(samples[1], samples[2]);
          if (samples[0] > samples[1]) std::swap(samples[0], samples[1]);
          avg_ms_per_char_ = samples[1];
          book_avg_ms_per_char_ = samples[1];
          has_valid_eta_ = true;
          book_eta_sample_count_ = 3;
          book_long_eta_sample_count_ = 3;
        }
      } else {
        // Classify a page against its expected reading time before it reaches
        // either average. Long pages are only pauses when they are both at
        // least two minutes and three times slower than expected; a fast page
        // is symmetric at less than one third of expected. A real pace change
        // has to persist for five consecutive pages before it is trusted.
        const uint64_t expected_ms =
            (static_cast<uint64_t>(page_chars) * avg_ms_per_char_) >> kMsPerCharShift;
        int8_t outlier_direction = 0;
        if (elapsed_ms > std::max<uint64_t>(kPauseMinTimeMs, expected_ms * 3u))
          outlier_direction = 1;
        else if (static_cast<uint64_t>(elapsed_ms) * 3u < expected_ms)
          outlier_direction = -1;

        if (outlier_direction == 0) {
          eta_outlier_direction_ = 0;
          eta_outlier_streak_ = 0;
        } else {
          if (eta_outlier_direction_ == outlier_direction) {
            if (eta_outlier_streak_ < UINT8_MAX)
              ++eta_outlier_streak_;
          } else {
            eta_outlier_direction_ = outlier_direction;
            eta_outlier_streak_ = 1;
          }
          if (eta_outlier_streak_ < kEtaOutlierConfirmSamples) {
            page_display_start_ms_ = 0;
            return;
          }
          // Once confirmed, let the responsive estimate catch up over a few
          // accepted pages. The book average remains deliberately slow.
          if (eta_outlier_streak_ == kEtaOutlierConfirmSamples)
            eta_transition_samples_ = kEtaWarmupSamples;
        }

        const bool warming_up = book_eta_sample_count_ < kEtaWarmupSamples;
        // Symmetric winsorizing relative to the current pace. A single slow
        // distracted page and a single unusually fast page get identical
        // protection; sustained changes still move the EMA over several pages.
        const bool transitioning = eta_transition_samples_ > 0;
        const uint32_t low_pct = transitioning ? 50u : (warming_up ? 55u : 70u);
        const uint32_t high_pct = transitioning ? 200u : (warming_up ? 145u : 130u);
        const uint32_t low = static_cast<uint32_t>((static_cast<uint64_t>(avg_ms_per_char_) * low_pct) / 100u);
        const uint32_t high = static_cast<uint32_t>((static_cast<uint64_t>(avg_ms_per_char_) * high_pct) / 100u);
        if (sample_q16 < low)
          sample_q16 = low;
        else if (sample_q16 > high)
          sample_q16 = high;

        const uint32_t alpha = transitioning ? kEtaWarmupAlphaQ16
                                              : (warming_up ? kEtaWarmupAlphaQ16 : kEtaAlphaQ16);
        const uint32_t delta = sample_q16 > avg_ms_per_char_ ? sample_q16 - avg_ms_per_char_
                                                             : avg_ms_per_char_ - sample_q16;
        const uint32_t correction = static_cast<uint32_t>((static_cast<uint64_t>(delta) * alpha) >> kMsPerCharShift);
        avg_ms_per_char_ = sample_q16 > avg_ms_per_char_ ? avg_ms_per_char_ + correction
                                                         : avg_ms_per_char_ - correction;
        if (book_eta_sample_count_ < kEtaWarmupSamples)
          ++book_eta_sample_count_;
        if (eta_transition_samples_ > 0)
          --eta_transition_samples_;

        // The book ETA has its own long-running speed. Give a short book a
        // useful personal calibration, then settle to a stable ~60-page EMA.
        if (book_avg_ms_per_char_ == 0) {
          book_avg_ms_per_char_ = avg_ms_per_char_;
        } else {
          const uint32_t book_alpha = book_long_eta_sample_count_ < kBookEtaEarlySamples
                                          ? kBookEtaEarlyAlphaQ16
                                      : book_long_eta_sample_count_ < kBookEtaMiddleSamples
                                          ? kBookEtaMiddleAlphaQ16
                                          : kBookEtaAlphaQ16;
          const uint32_t book_delta = sample_q16 > book_avg_ms_per_char_
                                          ? sample_q16 - book_avg_ms_per_char_
                                          : book_avg_ms_per_char_ - sample_q16;
          const uint32_t book_correction = static_cast<uint32_t>(
              (static_cast<uint64_t>(book_delta) * book_alpha) >> kMsPerCharShift);
          book_avg_ms_per_char_ = sample_q16 > book_avg_ms_per_char_
                                      ? book_avg_ms_per_char_ + book_correction
                                      : book_avg_ms_per_char_ - book_correction;
        }
        if (book_long_eta_sample_count_ < UINT8_MAX)
          ++book_long_eta_sample_count_;
      }

      if (has_valid_eta_) {
        last_valid_reading_ms_ = elapsed_ms;
        // Keep a slow-moving global fallback for books that have no local
        // calibration yet. It never drives an already-open book's ETA.
        uint32_t& global = reader_settings_.avg_ms_per_char;
        if (global == 0) {
          global = avg_ms_per_char_;
        } else {
          const uint32_t delta = avg_ms_per_char_ > global ? avg_ms_per_char_ - global : global - avg_ms_per_char_;
          const uint32_t correction = static_cast<uint32_t>((static_cast<uint64_t>(delta) * kGlobalEtaAlphaQ16) >> kMsPerCharShift);
          global = avg_ms_per_char_ > global ? global + correction : global - correction;
        }
      }
    }
  } else {
    // An invalidly short flip or a very long dwell is not evidence for a
    // consecutive pace change.
    eta_outlier_direction_ = 0;
    eta_outlier_streak_ = 0;
  }
  // Reset start timestamp for next page (will be re-stamped on render)
  page_display_start_ms_ = 0;
}

void ReaderScreen::reset_eta_() {
  has_valid_eta_ = false;
  avg_ms_per_char_ = 0;
  book_avg_ms_per_char_ = 0;
  page_display_start_ms_ = 0;
  last_valid_reading_ms_ = 0;
  displayed_book_eta_ms_ = UINT64_MAX;
  eta_initial_sample_count_ = 0;
  eta_outlier_direction_ = 0;
  eta_outlier_streak_ = 0;
  eta_transition_samples_ = 0;

  // A book-local calibration wins over the global fallback. The latter makes
  // the ETA useful immediately for a book that has never been read before.
  if (loaded_book_avg_ms_per_char_ > 0) {
    avg_ms_per_char_ = loaded_book_avg_ms_per_char_;
    book_eta_sample_count_ = loaded_book_eta_sample_count_;
    book_avg_ms_per_char_ = loaded_book_long_avg_ms_per_char_ > 0 ? loaded_book_long_avg_ms_per_char_
                                                                   : loaded_book_avg_ms_per_char_;
    book_long_eta_sample_count_ = loaded_book_long_avg_ms_per_char_ > 0
                                      ? loaded_book_long_eta_sample_count_
                                      : loaded_book_eta_sample_count_;
    has_valid_eta_ = true;
  } else if (reader_settings_.avg_ms_per_char > 0) {
    avg_ms_per_char_ = reader_settings_.avg_ms_per_char;
    book_avg_ms_per_char_ = avg_ms_per_char_;
    book_eta_sample_count_ = 0;
    book_long_eta_sample_count_ = 0;
    has_valid_eta_ = true;
  } else {
    book_eta_sample_count_ = 0;
    book_long_eta_sample_count_ = 0;
  }
  loaded_book_avg_ms_per_char_ = 0;
  loaded_book_eta_sample_count_ = 0;
  loaded_book_long_avg_ms_per_char_ = 0;
  loaded_book_long_eta_sample_count_ = 0;
}

uint64_t ReaderScreen::book_eta_ms_(uint64_t remaining_chars) const {
  if (!has_valid_eta_ || book_avg_ms_per_char_ == 0)
    return UINT64_MAX;
  if (remaining_chars == 0)
    return 0;
  if (remaining_chars > UINT64_MAX / book_avg_ms_per_char_)
    return UINT64_MAX;
  const uint64_t long_eta = (remaining_chars * book_avg_ms_per_char_) >> kMsPerCharShift;
  const uint64_t current_eta = eta_ms_(remaining_chars);
  if (current_eta == UINT64_MAX || long_eta >= kBookEtaBlendWindowMs)
    return long_eta;
  // During the final hour, linearly blend in current pace. The final quarter
  // hour is fully responsive, so the book ETA joins the chapter ETA smoothly.
  if (long_eta <= kBookEtaFinalSyncWindowMs)
    return current_eta;
  const uint64_t current_weight = kBookEtaBlendWindowMs - long_eta;
  const uint64_t blend_span = kBookEtaBlendWindowMs - kBookEtaFinalSyncWindowMs;
  if (current_eta >= long_eta)
    return long_eta + ((current_eta - long_eta) * current_weight) / blend_span;
  return long_eta - ((long_eta - current_eta) * current_weight) / blend_span;
}

uint64_t ReaderScreen::book_eta_long_ms_(uint64_t remaining_chars) const {
  if (!has_valid_eta_ || book_avg_ms_per_char_ == 0 ||
      remaining_chars > UINT64_MAX / book_avg_ms_per_char_)
    return UINT64_MAX;
  return (remaining_chars * book_avg_ms_per_char_) >> kMsPerCharShift;
}

void ReaderScreen::update_displayed_book_eta_() {
  if (!has_valid_eta_)
    return;
  const uint64_t total_chars = mrb_.total_char_count();
  if (total_chars == 0)
    return;
  uint64_t chars_before = 0;
  for (size_t i = 0; i < chapter_idx_; ++i)
    chars_before += mrb_.chapter_char_count(static_cast<uint16_t>(i));
  const uint64_t cur = chars_before +
                       (chapter_src_ ? chapter_src_->char_before_para(page_pos_.paragraph) : 0) + page_pos_.text_offset;
  const uint64_t raw = book_eta_ms_(cur >= total_chars ? 0 : total_chars - cur);
  if (raw == UINT64_MAX)
    return;
  if (displayed_book_eta_ms_ == UINT64_MAX) {
    displayed_book_eta_ms_ = raw;
    return;
  }

  // First account for actual reading time, then allow the model's correction
  // to move by 2% (at least 2 min, at most 10 min) per page turn.
  uint64_t expected = displayed_book_eta_ms_;
  if (last_valid_reading_ms_ > 0)
    expected = expected > last_valid_reading_ms_ ? expected - last_valid_reading_ms_ : 0;
  uint64_t limit = expected / 50u;
  if (limit < 120000u)
    limit = 120000u;
  if (limit > 600000u)
    limit = 600000u;
  if (raw > expected) {
    displayed_book_eta_ms_ = raw - expected > limit ? expected + limit : raw;
  } else {
    displayed_book_eta_ms_ = expected - raw > limit ? (expected > limit ? expected - limit : 0) : raw;
  }
}

void ReaderScreen::start(DrawBuffer& buf, IRuntime& runtime) {
  buf_ = &buf;
  runtime_ = &runtime;
  book_key_.clear();
  pos_path_.clear();
  MR_LOGI("reader", "start: path='%s'", path_.c_str());
  MR_DIAG("reader", "start path=%s", path_.c_str());

  if (app_ && app_->font_manager())
    app_->font_manager()->ensure_ready(buf);
  MR_LOGI("reader", "font ready");
  MR_DIAG("reader", "font_ready");

  // Build cache path: <data_dir>/cache/<stem>/book.mrb
  // Shared with Application's sleep-time cover lookup — if the two ever
  // disagreed, the cover built here would never be found again.
  book_cache_dir_ = book_cache_dir_for(data_dir_.c_str(), path_.c_str());
#ifdef ESP_PLATFORM
  mkdir(book_cache_dir_.c_str(), 0775);
#else
  std::filesystem::create_directories(book_cache_dir_);
#endif
  mrb_path_ = book_cache_dir_ + "/book.mrb";

  MR_LOGI("reader", "mrb_path='%s'", mrb_path_.c_str());
  bool mrb_ok = mrb_.open(mrb_path_.c_str());
  MR_LOGI("reader", "mrb_ok=%d", (int)mrb_ok);
  MR_DIAG("reader", "mrb_open ok=%u", static_cast<unsigned>(mrb_ok));

  const bool cache_only = cache_only_;
  cache_only_ = false;
  if (!mrb_ok && cache_only) {
    MR_LOGI("reader", "cache-only open: MRB missing — returning to book list");
    MR_DIAG("reader", "cache_only_miss");
    open_ok_ = false;
    if (app_) app_->pop_screen();
    return;
  }
  buf_was_touched_ = false;
  open_error_ = "Failed to open book";

  if (!mrb_ok) {
    // Upload the current frame before scratch buffer use so the display
    // controller has a valid reference frame for partial refreshes.
    MR_LOGI("reader", "mrb miss — opening epub: '%s'", path_.c_str());
    MR_DIAG("reader", "conversion_begin");
    {
      FILE* check = std::fopen(path_.c_str(), "r");
      if (!check) {
        MR_LOGI("reader", "epub not found: '%s'", path_.c_str());
        open_ok_ = false;
        goto show_error;
      }
      std::fclose(check);
    }
    buf_was_touched_ = true;
    buf.sync_bw_ram();
    buf.show_loading("Converting...", 0);
    // On an X3 the full-frame upload above leaves the driver's ~52 KB mirror
    // buffer allocated. Opening and converting the book need that heap (with
    // Bluetooth on it was the difference between converting and aborting), and
    // the progress updates only use the small region path. Convert All does
    // the same; the buffer is reallocated on the next full-frame upload.
    buf.release_display_memory();

#ifdef ESP_PLATFORM
    int64_t open_start = esp_timer_get_time();
#endif
    auto err = book_.open(path_.c_str(), buf.scratch_buf1(), buf.scratch_buf2());
#ifdef ESP_PLATFORM
    long open_ms = (long)((esp_timer_get_time() - open_start) / 1000);
    ESP_LOGI("perf", "Book::open: %ldms", open_ms);
#endif
    if (err != EpubError::Ok || book_.chapter_count() == 0) {
      MR_LOGI("reader", "epub open failed: err=%d chapters=%u", (int)err, (unsigned)book_.chapter_count());
      MR_DIAG("reader", "epub_open_failed err=%d chapters=%u", static_cast<int>(err),
              static_cast<unsigned>(book_.chapter_count()));
      open_ok_ = false;
      goto show_error;
    }

#ifdef ESP_PLATFORM
    int64_t conv_start = esp_timer_get_time();
#endif
    // X3 partial refreshes wait for the panel, so updating after every spine
    // item can dominate conversion time on books with many short chapters.
    // X4 returns while the panel is busy (show_loading() drops that redraw),
    // allowing finer 5% progress without delaying the parser or SD writes.
    const int progress_step = buf.config().model == DeviceModel::X3 ? 25 : 5;
    int last_progress_bucket = 0;  // The initial 0% indicator is already shown above.
    if (!convert_epub_to_mrb_streaming(book_, mrb_path_.c_str(), buf.scratch_buf1(), buf.scratch_buf2(),
                                       [&buf, progress_step, &last_progress_bucket](int done, int total) {
                                         const int pct = total > 0 ? (done * 100 / total) : 0;
                                         const int bucket = std::clamp(pct / progress_step, 0, 100 / progress_step);
                                         if (bucket <= last_progress_bucket)
                                           return;
                                         last_progress_bucket = bucket;
                                         buf.show_loading("Converting...", bucket * progress_step);
                                       },
                                       nullptr, DrawBuffer::kBufSize)) {
      MR_LOGI("reader", "mrb conversion failed");
      MR_DIAG("reader", "conversion_failed");
      open_error_ = conversion_read_error() ? "SD card read error" : "Failed to open book";
      std::remove(mrb_path_.c_str());  // don't leave a half-written MRB behind (Convert All does the same)
      open_ok_ = false;
      goto show_error;
    }
#ifdef ESP_PLATFORM
    long conv_ms = (long)((esp_timer_get_time() - conv_start) / 1000);
    long total_ms = (long)((esp_timer_get_time() - open_start) / 1000);
    ESP_LOGI("perf", "Conversion: %ldms  (open+convert=%ldms)", conv_ms, total_ms);
#endif
    // The EPUB's own cover declaration is only readable while the book is
    // open. Note where the cover lives now; rendering it happens after the
    // close, when the heap is at its freest for this whole open sequence.
    const int cover_entry = book_.epub().cover_entry_index();
    const uint32_t cover_offset =
        (cover_entry >= 0 && static_cast<size_t>(cover_entry) < book_.epub().zip().entry_count())
            ? book_.epub().zip().entry(static_cast<size_t>(cover_entry)).local_header_offset
            : 0u;

    book_.close();

    // Build the sleep-screen cover here rather than at sleep time: the work is
    // the same either way, but here it lands inside a progress bar that is
    // already running, and both display buffers are free and about to be reset
    // anyway. Only when cover mode is actually selected — otherwise every book
    // would pay for a feature it may never use. Failure is non-fatal: the book
    // still opens and sleep falls back to the chosen image.
    if (app_ && app_->sleep_image_path() == kCoverSleepPath) {
      // Books that declare no cover fall back to the first image in document
      // order, which the MRB just written records as image 0.
      uint32_t offset = cover_offset;
      if (offset == 0)
        cover_offset_from_mrb(mrb_path_.c_str(), offset);
      if (offset != 0) {
        buf.show_loading("Preparing cover...", 0);
        const std::string cover_path =
            cover_cache_path(book_cache_dir_, buf.config().panel_width, buf.config().physical_height);
        build_cover_cache(path_.c_str(), offset, cover_path.c_str(), buf);
      }
    }

    // Reset both display buffers to white after scratch use (conversion
    // corrupted them). render_page_ will fill the inactive buffer fresh.
    buf.reset_after_scratch(true);

    mrb_ok = mrb_.open(mrb_path_.c_str());
    if (!mrb_ok) {
      MR_LOGI("reader", "mrb open failed after conversion");
      MR_DIAG("reader", "mrb_reopen_failed");
      open_ok_ = false;
      goto show_error;
    }
  }

  // Derive a stable book key from MRB metadata (title + author).
  // This survives epub file renames while staying unique across different books.
  book_key_ = make_book_key(mrb_.metadata());
  pos_path_ = std::string(data_dir_) + "/data/" + book_key_ + ".pos";

  open_ok_ = true;
  chapter_idx_ = 0;
  page_pos_ = PagePosition{0, 0};
  image_size_fn_ = make_image_size_query(mrb_, path_, static_cast<uint16_t>(buf.width()));
  saved_chapter_idx_ = 0;
  saved_page_pos_ = PagePosition{0, 0};
  loaded_book_avg_ms_per_char_ = 0;
  loaded_book_eta_sample_count_ = 0;
  load_position_();
  load_chapter_(saved_chapter_idx_);
  if (!chapter_src_) {
    // Fallback to chapter 0 if saved index is invalid.
    saved_chapter_idx_ = 0;
    saved_page_pos_ = PagePosition{0, 0};
    load_chapter_(0);
  }
  if (!chapter_src_) {
    open_ok_ = false;
    goto show_error;
  }
  page_pos_ = saved_page_pos_;
  layout_engine_ = TextLayout{};
  layout_engine_.set_source(*chapter_src_);
  layout_engine_.set_image_size_fn(image_size_fn_);
  layout_engine_.set_hyphenation_lang(detect_language(mrb_.metadata().language));
  reset_eta_();  // Reset ETA tracking for new book/session
  last_blink_ms_ = now_ms_();
  blink_minutes_seen_ = reader_settings_.blink_minutes;
  render_page_(buf);
  // Stamp the start of the first page's display for ETA measurement.
  page_display_start_ms_ = now_ms_();
#ifdef ESP_PLATFORM
  ESP_LOGI("reader", "BOOK_OK: %s", path_.c_str());
#endif
  MR_DIAG("reader", "ready chapter=%u paragraph=%u", static_cast<unsigned>(chapter_idx_),
          static_cast<unsigned>(page_pos_.paragraph));
  return;

show_error:
#ifdef ESP_PLATFORM
  ESP_LOGE("reader", "BOOK_FAIL: %s", path_.c_str());
#endif
  MR_DIAG("reader", "failed");
  if (buf_was_touched_) {
    buf.fill(true);
    buf.draw_text(kPaddingLeft, kPaddingTop, open_error_, true, kScale);
  }
}

void ReaderScreen::resume(DrawBuffer& buf, IRuntime& runtime) {
  buf_ = &buf;
  runtime_ = &runtime;
  if (!open_ok_)
    return;
  // Time spent in a child screen (options, chapters, links) is not reading time.
  last_blink_ms_ += now_ms_() - paused_at_ms_;

  // Handle pending chapter jump (from ChapterSelectScreen).
  if (app_ && app_->chapter_select()->has_pending()) {
    saved_chapter_idx_ = app_->chapter_select()->pending_chapter();
    saved_page_pos_ = PagePosition{app_->chapter_select()->pending_para_index(), 0, 0};
    app_->chapter_select()->clear_pending();
    load_chapter_(saved_chapter_idx_);
    page_pos_ = saved_page_pos_;
    layout_engine_.set_source(*chapter_src_);
    layout_engine_.set_image_size_fn(image_size_fn_);
    layout_engine_.set_hyphenation_lang(detect_language(mrb_.metadata().language));
  } else if (app_ && app_->links_screen()->has_pending()) {
    if (nav_history_.size() < kMaxNavHistory)
      nav_history_.push_back({saved_chapter_idx_, saved_page_pos_});
    saved_chapter_idx_ = app_->links_screen()->pending_chapter();
    saved_page_pos_ = PagePosition{app_->links_screen()->pending_para(), 0, 0};
    app_->links_screen()->clear_pending();
    load_chapter_(saved_chapter_idx_);
    page_pos_ = saved_page_pos_;
    layout_engine_.set_source(*chapter_src_);
    layout_engine_.set_image_size_fn(image_size_fn_);
    layout_engine_.set_hyphenation_lang(detect_language(mrb_.metadata().language));
  }
  // Check if font settings changed (font_size_idx may have been updated in options).
  if (const BitmapFontSet* fset = ext_font_set_ ? ext_font_set_ : (font_set_.valid() ? &font_set_ : nullptr)) {
    auto* mutable_fset = const_cast<BitmapFontSet*>(fset);
    mutable_fset->set_base_size_index(reader_settings_.font_size_idx);
    reader_settings_.font_size_idx = static_cast<uint8_t>(mutable_fset->base_size_index());
  }

  // Make sure to apply settings when coming from the reader options screen
  if (chapter_src_)
    layout_engine_.set_source(*chapter_src_);

  render_page_(buf);
  // Stamp the start of the resumed page's display for ETA measurement.
  // resume() is called when returning from a child screen (options/chapter/
  // links); the previous page's elapsed time is discarded because the user
  // was not actively reading during that time.
  page_display_start_ms_ = now_ms_();
  save_position_();
}

void ReaderScreen::stop() {
  image_size_fn_ = {};
  chapter_src_.reset();
  mrb_.close();
  book_.close();
  if (open_ok_)
    save_position_();
  page_ = PageContent{};
  layout_engine_ = TextLayout{};
  // Swap with empty strings: shrink_to_fit() did not release the buffers on the device.
  std::string().swap(mrb_path_);
  std::string().swap(pos_path_);
  std::string().swap(book_key_);
  nav_history_.clear();
  reset_eta_();
  open_ok_ = false;
  // saved_chapter_idx_ / saved_page_pos_ are intentionally NOT reset here —
  // resume() uses them as the nav-history origin when a link jump is pending.
  buf_ = nullptr;
}

bool ReaderScreen::blink_due_() {
  const uint8_t minutes = reader_settings_.blink_minutes;
  if (minutes != blink_minutes_seen_) {
    // Switched on or to another interval: count from now, not from the book's open.
    blink_minutes_seen_ = minutes;
    last_blink_ms_ = now_ms_();
  }
  if (minutes == 0)
    return false;
  if (ReaderSettings::blink_every_page(minutes))
    return true;
  return now_ms_() - last_blink_ms_ >= static_cast<uint32_t>(minutes) * 60000u;
}

void ReaderScreen::show_blink_(DrawBuffer& buf) {
  const int x = (buf.width() - kBlinkWidth) / 2;
  const int y = (buf.height() - kBlinkHeight) / 2;
  // Stamped whatever happens, so a skipped blink is not retried on every page turn.
  last_blink_ms_ = now_ms_();

  // Only the black pixels go over the page; the white of the bitmap is transparent.
  // Frame 1: open eye over a copy of the page on the glass.
  if (!buf.start_overlay_frame()) {
    MR_LOGI("reader", "blink skipped: displayed frame unknown");
    return;
  }
  buf.draw_ink_1bit(kBlink1, x, y, kBlinkWidth, kBlinkHeight);
  buf.refresh();
  // refresh() swapped the buffers, so the frame being drawn is the clean page again.
  buf.draw_ink_1bit(kBlink2, x, y, kBlinkWidth, kBlinkHeight);
  buf.refresh();
  // ...and now it is frame 1 again (page + open eye): show it as it is.
  buf.refresh();
  // The caller renders the next page over the last frame.
  last_blink_ms_ = now_ms_();
}

void ReaderScreen::update(const ButtonState& buttons, DrawBuffer& buf, IRuntime& runtime) {
  runtime_ = &runtime;
  if (!open_ok_) {
    // Auto-pop if the book was never found (no display was touched).
    // Otherwise wait for back button so user can see the error message.
    if (!buf_was_touched_) {
      app_->pop_screen();
      return;
    }
    // Still drain the history so stale events don't bleed into the next frame.
    Button btn;
    while (buttons.next_press(btn)) {
      if (btn == Button::Button0) {
        app_->pop_screen();
        return;
      }
    }
    return;
  }

  // Process press events in the order they arrived.
  int page_delta = 0;
  bool had_next_press = false;
  bool had_prev_press = false;

  bool side_inv = app_ && app_->reader_side_inverted();
  bool front_inv = app_ && app_->reader_front_inverted();

  Button logical_next_front = front_inv ? Button::Button2 : Button::Button3;
  Button logical_prev_front = front_inv ? Button::Button3 : Button::Button2;
  Button logical_next_side = side_inv ? Button::Up : Button::Down;
  Button logical_prev_side = side_inv ? Button::Down : Button::Up;

  Button btn;
  while (buttons.next_press(btn)) {
    if (btn == logical_next_front || btn == logical_next_side) {
      ++page_delta;
      had_next_press = true;
    } else if (btn == logical_prev_front || btn == logical_prev_side) {
      --page_delta;
      had_prev_press = true;
    } else {
      switch (btn) {
        case Button::Button0:
          if (!nav_history_.empty()) {
            // Navigate back to the previous position in the history stack.
            NavHistoryEntry origin = nav_history_.back();
            nav_history_.pop_back();
            MR_LOGI("nav", "back -> ch=%u para=%u (remaining history=%u)", (unsigned)origin.chapter_idx,
                    (unsigned)origin.page_pos.paragraph, (unsigned)nav_history_.size());
            load_chapter_(origin.chapter_idx);
            page_pos_ = origin.page_pos;
            layout_engine_.set_source(*chapter_src_);
            layout_engine_.set_image_size_fn(image_size_fn_);
            layout_engine_.set_hyphenation_lang(detect_language(mrb_.metadata().language));
            render_page_(buf);
            page_display_start_ms_ = now_ms_();
            buf.refresh();
            save_position_();
            return;
          }
          app_->pop_screen();
          return;
        case Button::Button1:  // select — deferred: may become a long-press (rotate)
          if (!nav_history_.empty()) {
            // Stay here: clear the nav history and redraw to remove hints.
            // Deferred to release so a long-press can claim the hold for rotation.
            select_press_pending_ = true;
            hold_ms_select_ = 0;
            long_select_triggered_ = false;
          } else {
            // Open the reader options menu. Also deferred to release so a
            // long-press can claim the hold for rotation instead.
            select_press_pending_ = true;
            hold_ms_select_ = 0;
            long_select_triggered_ = false;
          }
          break;
        default:
          break;
      }
    }
  }

  // Hold-down: 3-frame threshold (~200ms), then 1 page every 2 frames (~100ms).
  if (!had_next_press && (buttons.is_down(logical_next_front) || buttons.is_down(logical_next_side))) {
    if (hold_next_frames_ >= 3) {
      if ((hold_next_frames_ - 3) % 2 == 0) ++page_delta;
      ++hold_next_frames_;
    } else {
      ++hold_next_frames_;
    }
  } else {
    hold_next_frames_ = 0;
  }
  if (!had_prev_press && (buttons.is_down(logical_prev_front) || buttons.is_down(logical_prev_side))) {
    if (hold_prev_frames_ >= 3) {
      if ((hold_prev_frames_ - 3) % 2 == 0) --page_delta;
      ++hold_prev_frames_;
    } else {
      ++hold_prev_frames_;
    }
  } else {
    hold_prev_frames_ = 0;
  }

  // Select-button long-press: held past kLongSelectMs toggles rotation
  // (portrait <-> landscape). Released earlier → normal short tap (clear
  // nav-history back-stack if present, otherwise open the reader options menu).
  if (select_press_pending_) {
    const bool select_held = buttons.is_down(Button::Button1);
    if (select_held) {
      hold_ms_select_ += runtime.frame_time_ms();
      if (!long_select_triggered_ && hold_ms_select_ >= kLongSelectMs) {
        long_select_triggered_ = true;
        select_press_pending_ = false;  // consumed as a long-press, not a tap
        // Toggle rotation and re-render the current page in the new orientation.
        bool v = !app_->rotate_display();
        app_->set_rotate_display(v);
        buf.set_rotation(v ? Rotation::Deg0 : Rotation::Deg90);
        if (grayscale_active_) {
          buf.revert_grayscale();
          grayscale_active_ = false;
        }
        render_page_(buf);
        page_display_start_ms_ = now_ms_();
        buf.refresh();
        save_position_();
      }
    } else {
      // Released before threshold — short tap.
      select_press_pending_ = false;
      hold_ms_select_ = 0;
      long_select_triggered_ = false;
      if (!nav_history_.empty()) {
        nav_history_.clear();
        render_page_(buf);
        page_display_start_ms_ = now_ms_();
        buf.refresh();
        return;
      }
      saved_chapter_idx_ = chapter_idx_;
      saved_page_pos_ = page_pos_;
      app_->reader_options()->set_settings(&reader_settings_);
      app_->reader_options()->populate(mrb_.toc(), static_cast<uint16_t>(chapter_idx_), page_pos_.paragraph,
                                       mrb_.metadata().title, progress_pct(), chapter_progress_pct());
      app_->reader_options()->set_page_links(page_links_, mrb_.spine_files(), mrb_);
      app_->push_screen(ScreenId::ReaderOptions);
      return;
    }
  } else {
    hold_ms_select_ = 0;
    long_select_triggered_ = false;
  }

  bool changed = false;
  if (page_delta > 0) {
    for (int i = 0; i < page_delta; ++i) {
      // Track time before page change
      track_page_time_();
      changed = next_page_() || changed;
    }
  } else if (page_delta < 0) {
    for (int i = 0; i > page_delta; --i) {
      // Track time before page change
      track_page_time_();
      changed = prev_page_() || changed;
    }
  }

  if (changed) {
    if (grayscale_active_) {
      buf.revert_grayscale();
      grayscale_active_ = false;
    }
    // The eyes blink over the page being left; the new page follows.
    if (blink_due_())
      show_blink_(buf);
    render_page_(buf);
    // Stamp the start of this page's display for ETA measurement.
    page_display_start_ms_ = now_ms_();
    buf.refresh();
    update_displayed_book_eta_();
    save_position_();
  }

  // Deferred grayscale: only apply when no nav buttons are held, so rapid
  // page flipping stays fast and grayscale is applied once the user stops.
  if (grayscale_pending_ && !buttons.is_down(Button::Button2) && !buttons.is_down(Button::Button3) &&
      !buttons.is_down(Button::Up) && !buttons.is_down(Button::Down)) {
    grayscale_pending_ = false;
    apply_grayscale_(buf);
    grayscale_active_ = true;
  }
}

void ReaderScreen::load_chapter_(size_t idx) {
  chapter_src_.reset();
  if (idx < mrb_.chapter_count()) {
    chapter_src_ = std::make_unique<MrbChapterSource>(mrb_, static_cast<uint16_t>(idx));
    chapter_idx_ = idx;
    layout_engine_.set_source(*chapter_src_);
  }
}

void ReaderScreen::collect_page_links_() {
  page_links_.clear();
  if (!chapter_src_)
    return;

  // Collect the unique hrefs that appear in rendered layout words.
  // Using the layout words (not raw runs) means we only see links from lines
  // actually on this page — no off-screen content from paragraphs that span
  // a page boundary.
  static constexpr int kMaxLinks = 32;
  const char* seen_hrefs[kMaxLinks];
  uint16_t seen_para[kMaxLinks];
  int seen_count = 0;
  for (const auto& ci : page_.items) {
    const PageTextItem* item = std::get_if<PageTextItem>(&ci);
    if (!item)
      continue;
    for (const auto& w : item->line.words) {
      if (!w.href)
        continue;
      bool already = false;
      for (int k = 0; k < seen_count; ++k)
        if (seen_hrefs[k] == w.href) {
          already = true;
          break;
        }
      if (!already && seen_count < kMaxLinks) {
        seen_hrefs[seen_count] = w.href;
        seen_para[seen_count] = item->paragraph_index;
        ++seen_count;
      }
    }
  }

  // Now build labels from the source runs so the text is never split by
  // hyphenation or line-wrap — but only for hrefs we confirmed are on screen.
  static constexpr size_t kMaxLabel = 64;
  for (int k = 0; k < seen_count; ++k) {
    const char* href_ptr = seen_hrefs[k];
    const Paragraph& para = chapter_src_->paragraph(seen_para[k]);
    if (para.type != ParagraphType::Text)
      continue;
    std::string label;
    std::string href_str;
    for (const auto& run : para.text.runs) {
      if (run.href.empty() || run.href.c_str() != href_ptr)
        continue;
      if (href_str.empty())
        href_str = run.href;
      if (label.size() < kMaxLabel) {
        if (!label.empty() && label.back() != ' ')
          label += ' ';
        const size_t room = kMaxLabel - label.size();
        label.append(run.text, 0, room);
      }
    }
    if (!href_str.empty())
      page_links_.push_back({std::move(label), std::move(href_str)});
  }
}

void ReaderScreen::render_page_(DrawBuffer& buf) {
  const int W = buf.width();
  const int H = buf.height();

#ifdef ESP_PLATFORM
  int64_t t0 = esp_timer_get_time();
#endif

  // Use proportional font if available, otherwise fallback to fixed.
  FixedFont fixed_font(kGlyphW * kScale, kGlyphH * kScale + 4);
  const BitmapFontSet* fset = ext_font_set_ ? ext_font_set_ : (font_set_.valid() ? &font_set_ : nullptr);
  if (fset) {
    auto* mutable_fset = const_cast<BitmapFontSet*>(fset);
    mutable_fset->set_base_size_index(reader_settings_.font_size_idx);
    reader_settings_.font_size_idx = static_cast<uint8_t>(mutable_fset->base_size_index());
  }
  IFont& font = fset ? static_cast<IFont&>(const_cast<BitmapFontSet&>(*fset)) : static_cast<IFont&>(fixed_font);
  std::optional<Alignment> align_override = std::nullopt;
  if (reader_settings_.align_override != AlignOverride::Book) {
    if (reader_settings_.align_override == AlignOverride::Left)
      align_override = Alignment::Start;
    else if (reader_settings_.align_override == AlignOverride::Center)
      align_override = Alignment::Center;
    else if (reader_settings_.align_override == AlignOverride::Right)
      align_override = Alignment::End;
    else if (reader_settings_.align_override == AlignOverride::Justify)
      align_override = Alignment::Justify;
  }

  const bool landscape = buf.rotation() == Rotation::Deg0;
  PageOptions opts = make_page_opts(&reader_settings_, W, H);
  opts.align_override = align_override;
  opts.padding_right = reader_settings_.h_padding();
  if (landscape && !nav_history_.empty()) {
    // Hints are drawn in portrait coords; portrait Y=pct_top..800 maps to landscape X=pct_top..800.
    // Ensure padding_right clears that strip so text doesn't overlap the hints.
    const uint16_t hint_strip = (reader_settings_.progress_bar_mode != ProgressBarMode::None) ? 18u : 16u;
    opts.padding_right = std::max(opts.padding_right, hint_strip);
  }
  opts.padding_bottom = bottom_padding_(landscape);
  opts.padding_left = reader_settings_.h_padding();
  opts.padding_top = static_cast<uint16_t>(kPaddingTop + reader_settings_.v_padding());
#if MR_ETA_DEBUG
  // Reserve space at the top for the ETA debug overlay so book text is pushed
  // below it instead of overlapping.
  opts.padding_top = static_cast<uint16_t>(opts.padding_top + kEtaDebugTopReserve);
#endif
  opts.line_height_multiplier_percent = reader_settings_.line_height_multiplier_percent();
  opts.center_text = true;
  opts.override_publisher_fonts = reader_settings_.override_publisher_fonts;
  layout_engine_.set_font(font);
  layout_engine_.set_options(opts);
  page_pos_ = layout_engine_.resolve_stable_position(page_pos_);
  layout_engine_.set_position(page_pos_);

#ifdef ESP_PLATFORM
  int64_t t_layout = esp_timer_get_time();
#endif
  page_ = layout_engine_.layout();
  collect_page_links_();
#ifdef ESP_PLATFORM
  long layout_us = (long)(esp_timer_get_time() - t_layout);
#endif
  // ─────────────────────────────────
  struct ImageToDraw {
    uint16_t key;
    int x, y, w, h;
    uint32_t offset;
    uint16_t src_y = 0;
    uint16_t clip_h = 0;  // rendered slice height (0 = full)
  };
  std::vector<ImageToDraw> images;
  auto collect_img = [&](const PageImageItem& img_item) {
    const int img_w = static_cast<int>(img_item.width);
    const int img_h = static_cast<int>(img_item.height);
    if (img_w <= 0 || img_h <= 0)
      return;
    if (img_item.key >= mrb_.image_count())
      return;
    ImageToDraw itd;
    itd.key = img_item.key;
    itd.x = static_cast<int>(img_item.x_offset);
    itd.y = static_cast<int>(img_item.y_offset);  // y_offset is absolute (vertical centering baked in)
    itd.w = img_w;
    // Use full_height as max_h so the decoder scales to the correct aspect ratio;
    // src_y crops to the visible slice within that full render.
    itd.h = img_item.full_height > 0 ? static_cast<int>(img_item.full_height) : img_h;
    itd.offset = mrb_.image_ref(img_item.key).local_header_offset;
    itd.src_y = img_item.y_crop;
    // Clip rendered rows to the slice height so the image doesn't overflow past
    // its layout-assigned area (e.g. into the page number zone or page N+1).
    itd.clip_h = static_cast<uint16_t>(img_h);
    images.push_back(itd);
  };
  for (const auto& ci : page_.items) {
    if (const PageImageItem* img = std::get_if<PageImageItem>(&ci)) {
      collect_img(*img);
    } else if (const PageTextItem* ti = std::get_if<PageTextItem>(&ci)) {
      if (ti->inline_image.has_value())
        collect_img(*ti->inline_image);
    }
  }

  grayscale_pending_ = (fset && fset->has_grayscale() && reader_settings_.antialias_enabled);

  // ── BW rendering
  // ────────────────────────────────────────────────────────
#ifdef ESP_PLATFORM
  int64_t t_draw = esp_timer_get_time();
#endif
  buf.fill(true);

  if (fset) {
    render_text_(buf, *fset, GrayPlane::BW, false, reader_settings_.h_padding());
  } else {
    for (const auto& ci : page_.items) {
      const PageTextItem* item = std::get_if<PageTextItem>(&ci);
      if (!item)
        continue;
      for (const auto& w : item->line.words) {
        if (w.len == 0)
          continue;
        char text[64];
        int tlen = static_cast<int>(w.len);
        if (tlen > 63)
          tlen = 63;
        std::memcpy(text, w.text, tlen);
        text[tlen] = '\0';
        buf.draw_text_no_bg(reader_settings_.h_padding() + w.x, static_cast<int>(item->y_offset), text, false /*black*/,
                            kScale);
      }
    }
  }

  for (const auto& hr : page_.items) {
    const PageHrItem* h = std::get_if<PageHrItem>(&hr);
    if (!h)
      continue;
    const int hr_y = static_cast<int>(h->y_offset) + static_cast<int>(h->height) / 2;
    buf.fill_rect(static_cast<int>(h->x_offset), hr_y - 1, static_cast<int>(h->width), 2, false);
  }

  for (const auto& itd : images) {
    if (!decode_image_to_buffer_(itd.key, itd.offset, buf, itd.x, itd.y, static_cast<uint16_t>(itd.w),
                                 static_cast<uint16_t>(itd.h), itd.src_y, itd.clip_h)) {
      buf.fill_rect(itd.x, itd.y, itd.w, itd.h, false);
    }
  }

  draw_bottom_(buf, landscape, runtime_);

#if MR_ETA_DEBUG
  draw_eta_debug_(buf);
#endif

  // ── Timing
  // ──────────────────────────────────────────────────────────────
  int n_words = 0;
  for (const auto& ci : page_.items)
    if (const PageTextItem* ti = std::get_if<PageTextItem>(&ci))
      n_words += static_cast<int>(ti->line.words.size());

#ifdef ESP_PLATFORM
  long render_us = (long)(esp_timer_get_time() - t0);
  long draw_us = (long)(esp_timer_get_time() - t_draw);
  ESP_LOGI("perf",
           "render_page: %ldms total (layout=%ldms[miss=%d para=%ldms hyph=%ldms metrics=%ldms] draw=%ldms) words=%d "
           "images=%d",
           render_us / 1000, layout_us / 1000, g_layout_cache_misses, (long)(g_layout_para_us / 1000),
           (long)(g_layout_hyph_us / 1000), (long)(g_layout_metrics_us / 1000), draw_us / 1000, n_words,
           (int)images.size());
#endif
}

uint16_t ReaderScreen::bottom_padding_(bool landscape) const {
  const uint16_t base =
      static_cast<uint16_t>(reader_settings_.progress_bottom() + reader_settings_.v_padding() + (landscape ? 2 : 0));
  if (nav_history_.empty() || landscape)
    return base;
  const uint16_t kBarH = landscape ? 5 : 4;
  // Text is 16px tall, drawn at kBarY - 20 (kBarY = H - kBarH).
  // Total reserved from bottom = kBarH (bar) + 20 (text offset above bar).
  const uint16_t text_reserve = static_cast<uint16_t>(kBarH + 20);
  const bool has_status_text =
      reader_settings_.status_left != StatusInfo::None || reader_settings_.status_middle != StatusInfo::None ||
      reader_settings_.status_right != StatusInfo::None;
  if (!has_status_text && reader_settings_.progress_bar_mode == ProgressBarMode::None)
    return std::max(base, static_cast<uint16_t>(16 + reader_settings_.v_padding() + 2));
  if (reader_settings_.progress_bar_mode != ProgressBarMode::None)
    return std::max(base, static_cast<uint16_t>(text_reserve + reader_settings_.v_padding()));
  return base;
}

void ReaderScreen::format_status_(StatusInfo info, char* out, size_t outsz, IRuntime* runtime) const {
  out[0] = '\0';
  switch (info) {
    case StatusInfo::None:
      break;
    case StatusInfo::PercentBook:
      snprintf(out, outsz, "%d%%", progress_pct());
      break;
    case StatusInfo::PercentChapter:
      snprintf(out, outsz, "%d%%", chapter_progress_pct());
      break;
    case StatusInfo::EtaBook: {
      eta_display::format_minutes(eta_minutes_book(), out, outsz);
      break;
    }
    case StatusInfo::EtaChapter: {
      eta_display::format_minutes(eta_minutes_chapter(), out, outsz);
      break;
    }
    case StatusInfo::EstimatedTimeRead: {
      const int minutes = estimated_time_read_minutes_book();
      if (minutes < 0) {
        eta_display::format_minutes(minutes, out, outsz);
      } else {
        char time[24];
        eta_display::format_minutes(minutes, time, sizeof(time));
        snprintf(out, outsz, "%s", time);
      }
      break;
    }
    case StatusInfo::Battery: {
      if (runtime) {
        auto pct = runtime->battery_percentage();
        if (pct.has_value())
          snprintf(out, outsz, "%d%%", static_cast<int>(*pct));
        else
          snprintf(out, outsz, "--%%");
      } else {
        snprintf(out, outsz, "--%%");
      }
      break;
    }
    case StatusInfo::BatteryIcon:
      // Icon-only slot: no text. The glyph is drawn by draw_battery_icon_().
      out[0] = '\0';
      break;
    case StatusInfo::ParaChapter:
      snprintf(out, outsz, "%u", static_cast<unsigned int>(chapter_para()));
      break;
    case StatusInfo::ParaBook:
      snprintf(out, outsz, "%u", static_cast<unsigned int>(book_para()));
      break;
    case StatusInfo::ParaChapterTotal: {
      const uint32_t cur = chapter_para();
      const uint32_t total = chapter_src_ ? static_cast<uint32_t>(chapter_src_->paragraph_count()) : 0;
      snprintf(out, outsz, "%u/%u", static_cast<unsigned int>(cur), static_cast<unsigned int>(total));
      break;
    }
    case StatusInfo::ParaBookTotal: {
      const uint32_t cur = book_para();
      const uint32_t total = mrb_.paragraph_count();
      snprintf(out, outsz, "%u/%u", static_cast<unsigned int>(cur), static_cast<unsigned int>(total));
      break;
    }
  }
}

// --- Battery icon (scaled to the status-bar size) ---------------------------
// Mirrors the procedural battery glyph from ListMenuScreen::draw_bottom_() but
// scales with StatusSize and omits the percent text. Drawn as a 1-bit outline
// with a charge-level fill. Cost: a handful of fill_rect/fill_row calls, only
// on page turns (e-reader repaints), so it is effectively free.
int ReaderScreen::battery_icon_width_(StatusSize size) const {
  switch (size) {
    case StatusSize::Large:  return 30;
    case StatusSize::Medium: return 24;
    default:                 return 18;
  }
}

int ReaderScreen::battery_icon_height_(StatusSize size) const {
  switch (size) {
    case StatusSize::Large:  return 14;
    case StatusSize::Medium: return 11;
    default:                 return 8;
  }
}

void ReaderScreen::draw_battery_icon_(DrawBuffer& buf, int x, int y, StatusSize size, int pct) const {
  const int w = battery_icon_width_(size);
  const int h = battery_icon_height_(size);
  const int nub = std::max(1, h / 4);  // small terminal on the right
  const int nub_w = std::max(1, w / 12);

  // Outline (rounded-ish corners): top/bottom edges + left/right edges.
  buf.fill_rect(x + 1, y, w - 2, 1, false);
  buf.fill_rect(x + 1, y + h - 1, w - 2, 1, false);
  buf.fill_rect(x, y + 1, 1, h - 2, false);
  buf.fill_rect(x + w - 1, y + 1, 1, h - 2, false);
  // Terminal nub on the right.
  buf.fill_rect(x + w, y + (h - nub) / 2, nub_w, nub, false);

  // Charge fill: width tracks pct (clamped 0..100). Empty/unknown → outline only.
  if (pct >= 0) {
    const int inner_x = x + 2;
    const int inner_w = w - 4;
    const int filled = (pct * inner_w) / 100;
    if (filled > 0) {
      const int fy0 = y + 2;
      const int fy1 = y + h - 2;
      // Sloped right edge: fuller = wider, matching the main-menu glyph style.
      const int max_fill = inner_w;
      for (int ry = fy0; ry < fy1; ++ry) {
        const int slope = (ry - fy0 < (fy1 - fy0) / 2) ? (ry - fy0) : (fy1 - 1 - ry);
        const int extra = std::min(slope, 2);
        const int x2 = inner_x + std::min(filled + extra, max_fill);
        buf.fill_row(ry, inner_x, x2, false);
      }
    }
  }
}

void ReaderScreen::draw_bottom_(DrawBuffer& buf, bool landscape, IRuntime* runtime) {
  const int W = buf.width();
  const int H = buf.height();

  if (mrb_.paragraph_count() > 0) {
    // Calculate bar dimensions
    const int kBarH = landscape ? 5 : 4;
    const int kBarY = H - kBarH;

    // Draw progress bar if enabled (unchanged behaviour).
    if (reader_settings_.progress_bar_mode != ProgressBarMode::None) {
      int pct = (reader_settings_.progress_bar_mode == ProgressBarMode::Chapter)
                    ? chapter_progress_pct()
                    : progress_pct();
      const int bar_w = pct * W / 100;
      buf.fill_rect(0, kBarY, bar_w, kBarH, false);         // filled portion (black)
      buf.fill_rect(bar_w, kBarY, W - bar_w, kBarH, true);  // unfilled portion (white)
    }

    // Three-slot status text: left / middle / right.
    // Drawn in the current rotation frame (like the progress bar) so the slots
    // sit along the physical bottom edge in both portrait and landscape.
    const bool has_status_text =
        reader_settings_.status_left != StatusInfo::None ||
        reader_settings_.status_middle != StatusInfo::None ||
        reader_settings_.status_right != StatusInfo::None;
    if (has_status_text) {
      // Pick the status-bar font by the user-selected size (reuses UI assets).
      BitmapFont status_font;
      if (reader_settings_.status_size == StatusSize::Large)
        status_font.init(kFontData_ui_large_mbf, kFontData_ui_large_mbf_size);
      else if (reader_settings_.status_size == StatusSize::Medium)
        status_font.init(kFontData_ui_medium_mbf, kFontData_ui_medium_mbf_size);
      else
        status_font.init(kFontData_ui_small_mbf, kFontData_ui_small_mbf_size);
      if (status_font.valid()) {
        // Use the current rotation frame (W/H already reflect it) so the status
        // bar follows the bottom edge in both portrait and landscape.
        const int bar_h = (reader_settings_.progress_bar_mode != ProgressBarMode::None) ? 4 : 0;
        const int text_bottom = H - bar_h - 2;  // baseline sits this far from bottom
        const int baseline = text_bottom - static_cast<int>(status_font.y_advance()) +
                             static_cast<int>(status_font.baseline());
        const int pad = 6;

        char left[32], mid[32], right[32];
        format_status_(reader_settings_.status_left, left, sizeof(left), runtime);
        format_status_(reader_settings_.status_middle, mid, sizeof(mid), runtime);
        format_status_(reader_settings_.status_right, right, sizeof(right), runtime);

        // Slot x-positions (left edge of the content for each slot).
        const int icon_w = battery_icon_width_(reader_settings_.status_size);
        const int left_x = pad + icon_w;
        const int mid_x = W / 2;
        const int right_x = W - pad - icon_w;

        // Vertical placement: align the icon's bottom with the text baseline.
        const int icon_top = baseline - battery_icon_height_(reader_settings_.status_size);

        auto draw_slot = [&](StatusInfo info, const char* text, int x, int align) {
          if (info == StatusInfo::BatteryIcon) {
            const int pct = (runtime && runtime->battery_percentage().has_value())
                                ? static_cast<int>(*runtime->battery_percentage())
                                : -1;
            // Align the icon the same way as text for this slot.
            int icon_x = x;
            if (align == 1)
              icon_x = x - icon_w / 2;       // center
            else if (align == -1)
              icon_x = x - icon_w;           // right edge at x
            draw_battery_icon_(buf, icon_x, icon_top, reader_settings_.status_size, pct);
          } else if (text[0] != '\0') {
            int draw_x = x;
            if (align == 1) {
              // Centered slot: anchor the text center on x.
              const int tw = static_cast<int>(status_font.word_width(text, std::strlen(text), FontStyle::Regular));
              draw_x = x - tw / 2;
            } else if (align == -1) {
              // Right slot: anchor the right edge so longer strings (e.g.
              // "1h 30m") don't overflow off-screen and clip the minutes.
              const int tw = static_cast<int>(status_font.word_width(text, std::strlen(text), FontStyle::Regular));
              draw_x = x - tw;
            }
            // align == 0 (left slot): keep left-anchored at x.
            buf.draw_text_proportional(draw_x, baseline, text, std::strlen(text), status_font, false);
          }
        };

        draw_slot(reader_settings_.status_left, left, left_x, 0);
        draw_slot(reader_settings_.status_middle, mid, mid_x, 1);
        draw_slot(reader_settings_.status_right, right, right_x, -1);
      }
    }
  }

  if (nav_history_.empty())
    return;

  if (!hint_font_.valid())
    hint_font_.init(kFontData_ui_small_mbf, kFontData_ui_small_mbf_size);
  if (!hint_font_.valid())
    return;

  // Always draw hints in portrait (Deg90) coordinates so they land at the same
  // physical button locations regardless of current rotation.
  const Rotation saved_rotation = buf.rotation();
  buf.set_rotation_transform(Rotation::Deg90);
  const int W90 = buf.width();
  const int H90 = buf.height();

  const int pair0 = W90 * 163 / 550;
  const int gap = 50;
  const int btn0_pos = pair0 - gap;  // Button0 = back
  const int btn1_pos = pair0 + gap;  // Button1 = stay
  const int pct_top = (reader_settings_.progress_bar_mode != ProgressBarMode::None) ? H90 - 18 : H90 - 16;
  const int text_y = pct_top + static_cast<int>(hint_font_.baseline());

  const char* kBack = "back";
  const char* kStay = "stay";
  const size_t back_len = std::strlen(kBack);
  const size_t stay_len = std::strlen(kStay);
  const int bw = hint_font_.word_width(kBack, back_len, FontStyle::Regular);
  const int sw = hint_font_.word_width(kStay, stay_len, FontStyle::Regular);

  buf.draw_text_proportional(btn0_pos - bw / 2, text_y, kBack, back_len, hint_font_, false);
  buf.draw_text_proportional(btn1_pos - sw / 2, text_y, kStay, stay_len, hint_font_, false);

  buf.set_rotation_transform(saved_rotation);
}

#if MR_ETA_DEBUG
void ReaderScreen::draw_eta_debug_(DrawBuffer& buf) const {
  // Overlay along the top edge of the page, mirroring the status bar at the
  // bottom. Uses the small UI font so it needs no extra assets. Metrics are
  // laid out left-to-right and wrap to a second row when they exceed the page
  // width, so nothing runs off the right edge.
  BitmapFont dbg_font;
  dbg_font.init(kFontData_ui_small_mbf, kFontData_ui_small_mbf_size);
  if (!dbg_font.valid())
    return;

  const int W = buf.width();
  // 4px extra inset below the side pad: the bezel above the screen clips the
  // top rows, so shift the whole block down a bit.
  const int top = 4;

  // ms/char (Q16) as a readable decimal, e.g. "8.3".
  char ms_per_char[16];
  {
    const uint32_t q = avg_ms_per_char_;
    const uint32_t whole = q >> kMsPerCharShift;
    const uint32_t frac = ((q & (kMsPerCharScale - 1)) * 10u) >> kMsPerCharShift;
    std::snprintf(ms_per_char, sizeof(ms_per_char), "%u.%u", (unsigned)whole,
                  (unsigned)frac);
  }

  const uint32_t page_chars = count_page_chars_();
  const uint32_t chapter_chars =
      mrb_.chapter_char_count(static_cast<uint16_t>(chapter_idx_));
  const uint32_t chap_pos =
      (chapter_src_ ? chapter_src_->char_before_para(page_pos_.paragraph) : 0) +
      page_pos_.text_offset;
  // Calculated page time: ms/c * char count. This is the estimated reading
  // time for this page based on the EMA ms-per-char, not wall-clock time
  // (which is meaningless on e-ink since the screen doesn't update between
  // page turns).
  const uint64_t page_ms =
      (has_valid_eta_ && page_chars > 0)
          ? (static_cast<uint64_t>(page_chars) * avg_ms_per_char_) >> kMsPerCharShift
          : 0;

  // Formats a non-negative integer with thousands separators, e.g. 1234567 ->
  // "1,234,567".
  auto with_thousands = [](char* out, size_t outsz, uint32_t v) {
    char tmp[16];
    std::snprintf(tmp, sizeof(tmp), "%u", (unsigned)v);
    const size_t len = std::strlen(tmp);
    size_t o = 0;
    for (size_t i = 0; i < len; ++i) {
      if (i > 0 && (len - i) % 3 == 0 && o < outsz - 1)
        out[o++] = ',';
      if (o < outsz - 1)
        out[o++] = tmp[i];
    }
    out[o] = '\0';
  };

  // Calculated page time in seconds with 2 decimals, e.g. "12.34s".
  char page_secs[16];
  std::snprintf(page_secs, sizeof(page_secs), "%u.%02us",
                (unsigned)(page_ms / 1000), (unsigned)((page_ms % 1000) / 10));

  // Measured wall-clock time the previous page was actually displayed, in
  // seconds with 2 decimals, e.g. "14.87s". This is the real reading time
  // (from the monotonic clock) as opposed to the calculated estimate above.
  char measured_secs[16];
  std::snprintf(measured_secs, sizeof(measured_secs), "%u.%02us",
                (unsigned)(last_page_elapsed_ms_ / 1000),
                (unsigned)((last_page_elapsed_ms_ % 1000) / 10));

  char chap_pos_s[16], chap_total_s[16], page_chars_s[16];
  with_thousands(chap_pos_s, sizeof(chap_pos_s), chap_pos);
  with_thousands(chap_total_s, sizeof(chap_total_s), chapter_chars);
  with_thousands(page_chars_s, sizeof(page_chars_s), page_chars);

  // Each metric is a small self-contained segment. Only the metrics not already
  // shown on the status bar are included here. They are joined into a single
  // line with a pipe separator and centered horizontally.
  char seg[4][48];
  std::snprintf(seg[0], sizeof(seg[0]), "ms/c %s v%d", ms_per_char,
                has_valid_eta_ ? 1 : 0);
  std::snprintf(seg[1], sizeof(seg[1]), "page %s %sch", page_secs,
                page_chars_s);
  std::snprintf(seg[2], sizeof(seg[2]), "meas %s", measured_secs);
  std::snprintf(seg[3], sizeof(seg[3]), "chap %s/%s", chap_pos_s,
                chap_total_s);
  const int n = 4;

  // Measure the full line (segments plus " | " separators) so we can center it.
  int total_w = 0;
  for (int i = 0; i < n; ++i) {
    total_w += static_cast<int>(dbg_font.word_width(seg[i], std::strlen(seg[i]), FontStyle::Regular));
    if (i < n - 1)
      total_w += static_cast<int>(dbg_font.word_width(" | ", 3, FontStyle::Regular));
  }
  const int start_x = (W - total_w) / 2;

  int cursor = start_x;
  const int baseline = top + static_cast<int>(dbg_font.baseline());
  for (int i = 0; i < n; ++i) {
    buf.draw_text_proportional(cursor, baseline, seg[i], std::strlen(seg[i]), dbg_font, false);
    cursor += static_cast<int>(dbg_font.word_width(seg[i], std::strlen(seg[i]), FontStyle::Regular));
    if (i < n - 1) {
      buf.draw_text_proportional(cursor, baseline, " | ", 3, dbg_font, false);
      cursor += static_cast<int>(dbg_font.word_width(" | ", 3, FontStyle::Regular));
    }
  }
}
#endif

bool ReaderScreen::render_current_page(DrawBuffer& buf) {
  if (!open_ok_)
    return false;
  render_page_(buf);
  return true;
}

bool ReaderScreen::next_page_and_render(DrawBuffer& buf) {
  if (!open_ok_)
    return false;
  if (!next_page_())
    return false;
  if (grayscale_active_) {
    buf.revert_grayscale();
    grayscale_active_ = false;
  }
  render_page_(buf);
  return true;
}

bool ReaderScreen::is_open_ok() const {
  return open_ok_;
}

void ReaderScreen::bench_render(DrawBuffer& buf, int iterations) {
#ifdef ESP_PLATFORM
  if (!open_ok_) {
    ESP_LOGW("bench", "bench_render: no book open");
    return;
  }
  // Navigate to the start of the book.
  load_chapter_(0);
  page_pos_ = PagePosition{0, 0};

  const int n = (iterations > 200) ? 200 : (iterations < 1 ? 1 : iterations);
  long total_ms = 0;
  long min_ms = INT32_MAX, max_ms = 0;
  int pages_done = 0;

  for (int i = 0; i < n; ++i) {
    int64_t t0 = esp_timer_get_time();
    render_page_(buf);
    long ms = (long)((esp_timer_get_time() - t0) / 1000);
    int word_count = 0;
    for (const auto& ci : page_.items)
      if (const PageTextItem* ti = std::get_if<PageTextItem>(&ci))
        word_count += (int)ti->line.words.size();
    ESP_LOGI("bench", "page[%d/%d]: %ldms words=%d", i + 1, n, ms, word_count);
    total_ms += ms;
    if (ms < min_ms)
      min_ms = ms;
    if (ms > max_ms)
      max_ms = ms;
    ++pages_done;
    if (page_.at_chapter_end && chapter_idx_ + 1 >= mrb_.chapter_count())
      break;
    next_page_();
  }

  long avg_ms = pages_done > 0 ? total_ms / pages_done : 0;
  ESP_LOGI("bench", "RENDER_BENCH:pages=%d,min=%ldms,max=%ldms,avg=%ldms,total=%ldms", pages_done, min_ms, max_ms,
           avg_ms, total_ms);
#endif
}

size_t ReaderScreen::current_chapter_index() const {
  return chapter_idx_;
}

void ReaderScreen::render_text_(DrawBuffer& buf, const BitmapFontSet& fset, GrayPlane plane, bool white,
                                int left_padding) {
  uint8_t* render = buf.render_buf();
  for (const auto& ci : page_.items) {
    const PageTextItem* item = std::get_if<PageTextItem>(&ci);
    if (!item)
      continue;
    int baseline_y = static_cast<int>(item->y_offset) + item->baseline;
    buf.draw_layout_line(render, left_padding, baseline_y, item->line, fset, plane, white);
  }
}

void ReaderScreen::apply_grayscale_(DrawBuffer& buf) {
  const BitmapFontSet* fset = ext_font_set_ ? ext_font_set_ : (font_set_.valid() ? &font_set_ : nullptr);
  if (!fset || !fset->has_grayscale())
    return;

  buf.fill(false);
  render_text_(buf, *fset, GrayPlane::LSB, true, reader_settings_.h_padding());
  buf.write_ram_bw();

  buf.fill(false);
  render_text_(buf, *fset, GrayPlane::MSB, true, reader_settings_.h_padding());
  buf.write_ram_red();

  if (buf.config().model == DeviceModel::X3)
    buf.set_grayscale_1p(true);
  buf.grayscale_refresh();
}

bool ReaderScreen::next_page_() {
  if (page_.at_chapter_end) {
    if (chapter_idx_ + 1 < mrb_.chapter_count()) {
      load_chapter_(chapter_idx_ + 1);
      page_pos_ = PagePosition{0, 0};
      return true;
    }
    return false;
  }
  PagePosition next = page_.end;
  // If the page ended mid-image (offset > 0 into an image paragraph or
  // mid-promoted-inline-image), snap back to the start of that paragraph
  // so the next page shows the full image.
  // We only do this if the image wasn't the first thing on the current page,
  // to avoid infinite loops on images taller than the screen.
  if (next.offset > 0 && chapter_src_ && next.paragraph < chapter_src_->paragraph_count()) {
    if (page_pos_.paragraph != next.paragraph) {
      if (chapter_src_->paragraph(next.paragraph).type == ParagraphType::Image ||
          layout_engine_.is_mid_promoted_image(next))
        next.offset = 0;
    }
  }
  page_pos_ = next;
  return true;
}

bool ReaderScreen::prev_page_() {
  if (page_pos_ == PagePosition{0, 0}) {
    if (chapter_idx_ > 0) {
      load_chapter_(chapter_idx_ - 1);
      // Jump to the last page of the previous chapter using backward layout.
      const uint16_t end_para = static_cast<uint16_t>(chapter_src_->paragraph_count());
      layout_engine_.set_position(PagePosition{end_para, 0});
      auto pc = layout_engine_.layout_backward();
      page_pos_ = pc.start;
      return true;
    }
    return false;
  }

  // If the current page starts mid-image, snap end to the bottom of that image
  // so layout_backward produces the page ending at the image bottom — which
  // naturally includes the full image (rows 0..end) plus whatever text fits above.
  PagePosition end = layout_engine_.snap_to_image_end(page_pos_);
  layout_engine_.set_position(end);
  auto pc = layout_engine_.layout_backward();
  page_pos_ = pc.start;
  return true;
}

// ---------------------------------------------------------------------------
// Bookmark persistence
// ---------------------------------------------------------------------------

void ReaderScreen::save_position_() {
  if (pos_path_.empty())
    return;
  const std::string& path = pos_path_;
  FILE* f = std::fopen(path.c_str(), "w");
  if (!f)
    return;
  std::fprintf(f, "%u %u %u %u %lu %u %lu %u\n", static_cast<unsigned>(chapter_idx_),
               static_cast<unsigned>(page_pos_.paragraph), static_cast<unsigned>(page_pos_.offset),
               static_cast<unsigned>(page_pos_.text_offset), static_cast<unsigned long>(avg_ms_per_char_),
               static_cast<unsigned>(book_eta_sample_count_), static_cast<unsigned long>(book_avg_ms_per_char_),
               static_cast<unsigned>(book_long_eta_sample_count_));
  std::fclose(f);
}

void ReaderScreen::load_position_() {
  if (pos_path_.empty())
    return;

  // Try the current (hash-based) key first.
  FILE* f = std::fopen(pos_path_.c_str(), "r");
  bool migrating = false;

  // If not found, try the legacy slug key so existing .pos files still load.
  if (!f) {
    std::string legacy_key = make_book_key_legacy(mrb_.metadata(), path_.c_str());
    std::string legacy_path = std::string(data_dir_) + "/data/" + legacy_key + ".pos";
    if (legacy_path != pos_path_) {
      f = std::fopen(legacy_path.c_str(), "r");
      if (f) {
        migrating = true;
        MR_LOGI("reader", "Migrating legacy pos file: '%s' -> '%s'", legacy_path.c_str(), pos_path_.c_str());
#ifdef ESP_PLATFORM
        unlink(legacy_path.c_str());
#else
        std::remove(legacy_path.c_str());
#endif
      }
    }
  }

  if (!f)
    return;
  unsigned ch = 0, para = 0, line = 0, to = 0, book_avg = 0, book_samples = 0, book_long_avg = 0,
           book_long_samples = 0;
  int scanned = std::fscanf(f, "%u %u %u %u %u %u %u %u", &ch, &para, &line, &to, &book_avg, &book_samples,
                            &book_long_avg, &book_long_samples);
  std::fclose(f);
  if (scanned >= 3) {
    saved_chapter_idx_ = ch;
    saved_page_pos_ = PagePosition{static_cast<uint16_t>(para), static_cast<uint16_t>(line), static_cast<uint32_t>(to)};
    if (scanned >= 6 && book_samples > 0 && book_avg >= kMinMsPerCharQ16 && book_avg <= kMaxMsPerCharQ16) {
      loaded_book_avg_ms_per_char_ = book_avg;
      loaded_book_eta_sample_count_ =
          static_cast<uint8_t>(book_samples > kEtaWarmupSamples ? kEtaWarmupSamples : book_samples);
    }
    if (scanned >= 8 && book_long_samples > 0 && book_long_avg >= kMinMsPerCharQ16 &&
        book_long_avg <= kMaxMsPerCharQ16) {
      loaded_book_long_avg_ms_per_char_ = book_long_avg;
      loaded_book_long_eta_sample_count_ = static_cast<uint8_t>(book_long_samples);
    }
    MR_LOGI("reader", "Loaded pos ch=%u para=%u line=%u to=%u (scanned=%d)", ch, para, line, to, scanned);
    // Write to the new path only when migrating from the legacy key.
    if (migrating) {
      FILE* fw = std::fopen(pos_path_.c_str(), "w");
      if (fw) {
        std::fprintf(fw, "%u %u %u %u %u %u %u %u\n", ch, para, line, to, book_avg, book_samples, book_long_avg,
                     book_long_samples);
        std::fclose(fw);
      }
    }
  }
}

}  // namespace microreader
