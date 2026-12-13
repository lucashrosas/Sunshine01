/**
 * @file src/display_pacing.cpp
 * @brief Sunshine01: capture in step with the client's screen (display-rate match).
 */
// standard includes
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

// local includes
#include "display_pacing.h"

using namespace std::literals;

namespace display_pacing {
  namespace {
    constexpr double MIN_PERIOD_NS = 4'000'000.0;  // 250 Hz
    constexpr double MAX_PERIOD_NS = 50'000'000.0;  // 20 Hz

    /**
     * @brief Wrap a phase difference into [-period/2, period/2).
     */
    double wrap(double value, double period) {
      double r = std::fmod(value + period / 2.0, period);
      if (r < 0) {
        r += period;
      }
      return r - period / 2.0;
    }

    std::mutex global_mutex;
    std::optional<controller_t> global_controller;
  }  // namespace

  std::optional<report_t> parse_report(const void *payload, std::size_t size) {
    if (payload == nullptr || size < sizeof(report_t)) {
      return std::nullopt;
    }
    report_t report;
    std::memcpy(&report, payload, sizeof(report));
    if (report.magic != REPORT_MAGIC || report.version != REPORT_VERSION) {
      return std::nullopt;
    }
    return report;
  }

  std::string_view to_string(result_e result) {
    switch (result) {
      case result_e::accepted:
        return "accepted"sv;
      case result_e::bad_period:
        return "bad_period"sv;
      case result_e::rate_mismatch:
        return "rate_mismatch"sv;
      case result_e::few_samples:
        return "few_samples"sv;
    }
    return "unknown"sv;
  }

  controller_t::controller_t(const settings_t &settings, double stream_fps):
      settings_ {settings},
      stream_fps_ {stream_fps} {
  }

  update_t controller_t::on_report(const report_t &report, clock::time_point now) {
    update_t update;
    update.ticks = ticks_;
    update.new_frames = new_frames_;
    update.late_ticks = late_ticks_;
    ticks_ = 0;
    new_frames_ = 0;
    late_ticks_ = 0;

    const double tick = report.tick_period_ns;
    const double display = report.display_period_ns;
    update.tick_ns = tick;
    update.trim_ns = trim_ns_;
    update.locked = locked_;

    if (tick < MIN_PERIOD_NS || tick > MAX_PERIOD_NS || display < MIN_PERIOD_NS || display > MAX_PERIOD_NS || tick > display * 1.01) {
      update.result = result_e::bad_period;
      return update;
    }
    if (stream_fps_ > 0) {
      const double tick_fps = 1e9 / tick;
      if (std::abs(tick_fps - stream_fps_) / stream_fps_ > settings_.max_rate_mismatch) {
        update.result = result_e::rate_mismatch;
        return update;
      }
    }
    if (report.samples < settings_.min_samples) {
      update.result = result_e::few_samples;
      return update;
    }

    const double target_ns = std::chrono::duration<double, std::nano>(settings_.target_lead).count();
    const double error_ns = wrap(report.lead_median_us * 1000.0 - target_ns, tick);
    update.error_us = std::llround(error_ns / 1000.0);

    const bool fresh = !active(now);
    if (fresh) {
      // First report, or the first after reports stopped: start from the client's period.
      trim_ns_ = 0;
      good_reports_ = 0;
      locked_ = false;
    } else {
      // Fold part of the error into the frequency, spread over the ticks since the last report.
      const double elapsed_ns = std::chrono::duration<double, std::nano>(now - *last_report_).count();
      const double ticks = std::max(1.0, std::round(elapsed_ns / tick));
      const double max_trim = tick * settings_.max_trim_fraction;
      trim_ns_ = std::clamp(trim_ns_ + settings_.frequency_gain * error_ns / ticks, -max_trim, max_trim);
    }
    tick_ns_ = tick;
    // Replace (don't add to) the queued phase change: the report already shows most of the last one.
    pending_shift_ns_ = settings_.phase_gain * error_ns;
    last_report_ = now;

    const bool was_locked = locked_;
    if (std::abs(error_ns) < std::chrono::duration<double, std::nano>(settings_.lock_threshold).count()) {
      good_reports_ = std::min(good_reports_ + 1, settings_.lock_reports);
    } else {
      good_reports_ = 0;
    }
    if (!locked_ && good_reports_ >= settings_.lock_reports) {
      locked_ = true;
    } else if (locked_ && good_reports_ == 0) {
      locked_ = false;
    }

    update.result = result_e::accepted;
    update.shift_ns = std::llround(pending_shift_ns_);
    update.trim_ns = trim_ns_;
    update.tick_ns = tick_ns_;
    update.locked = locked_;
    update.lock_changed = locked_ != was_locked;
    return update;
  }

  std::optional<std::chrono::nanoseconds> controller_t::next_interval(clock::time_point now) {
    if (!active(now) || tick_ns_ <= 0) {
      return std::nullopt;
    }
    const double max_step = std::chrono::duration<double, std::nano>(settings_.max_step_per_tick).count();
    const double step = std::clamp(pending_shift_ns_, -max_step, max_step);
    pending_shift_ns_ -= step;
    const double interval = std::max(tick_ns_ / 2.0, tick_ns_ + trim_ns_ + step);
    return std::chrono::nanoseconds {std::llround(interval)};
  }

  void controller_t::note_tick(bool new_frame, std::chrono::nanoseconds lateness) {
    ++ticks_;
    if (new_frame) {
      ++new_frames_;
    }
    if (lateness > 1ms) {
      ++late_ticks_;
    }
  }

  bool controller_t::active(clock::time_point now) const {
    return last_report_ && now - *last_report_ <= settings_.report_timeout;
  }

  void begin_session(const settings_t &settings, double stream_fps) {
    std::lock_guard lock {global_mutex};
    global_controller.emplace(settings, stream_fps);
  }

  void end_session() {
    std::lock_guard lock {global_mutex};
    global_controller.reset();
  }

  std::optional<update_t> submit_report(const report_t &report) {
    std::lock_guard lock {global_mutex};
    if (!global_controller) {
      return std::nullopt;
    }
    return global_controller->on_report(report, clock::now());
  }

  std::optional<std::chrono::nanoseconds> next_capture_interval() {
    std::lock_guard lock {global_mutex};
    if (!global_controller) {
      return std::nullopt;
    }
    return global_controller->next_interval(clock::now());
  }

  void note_capture(bool new_frame, std::chrono::nanoseconds lateness) {
    std::lock_guard lock {global_mutex};
    if (global_controller) {
      global_controller->note_tick(new_frame, lateness);
    }
  }

  std::string event_fields(const report_t &report, const update_t &update) {
    std::string out;
    out.reserve(400);
    out += "\"seq\":" + std::to_string(report.sequence);
    out += ",\"result\":\"" + std::string {to_string(update.result)} + '"';
    out += ",\"display_period_ns\":" + std::to_string(report.display_period_ns);
    out += ",\"tick_period_ns\":" + std::to_string(report.tick_period_ns);
    out += ",\"lead_us\":" + std::to_string(report.lead_median_us);
    out += ",\"lead_spread_us\":" + std::to_string(report.lead_spread_us);
    out += ",\"error_us\":" + std::to_string(update.error_us);
    out += ",\"shift_us\":" + std::to_string(update.shift_ns / 1000);
    out += ",\"trim_ns\":" + std::to_string(std::llround(update.trim_ns));
    out += ",\"locked\":"s + (update.locked ? "true" : "false");
    out += ",\"samples\":" + std::to_string(report.samples);
    out += ",\"client_decoded\":" + std::to_string(report.frames_decoded);
    out += ",\"client_rendered\":" + std::to_string(report.frames_rendered);
    out += ",\"host_ticks\":" + std::to_string(update.ticks);
    out += ",\"host_new_frames\":" + std::to_string(update.new_frames);
    out += ",\"host_late_ticks\":" + std::to_string(update.late_ticks);
    return out;
  }
}  // namespace display_pacing
