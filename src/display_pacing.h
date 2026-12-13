/**
 * @file src/display_pacing.h
 * @brief Sunshine01: capture in step with the client's screen (display-rate match).
 *
 * A stream at a fixed 60 fps against a client screen that really runs at, say, 59.87 Hz drifts
 * slowly in and out of phase. While each decoded frame lands close to the moment the client
 * composes its next screen refresh, small timing changes make one refresh get no new frame
 * (the old one stays on screen twice) and the next one get two (one is thrown away).
 * On a Galaxy A50 that showed up as bursts of dropped and repeated frames every ~8 seconds.
 *
 * With this feature, Moonlight S01 measures its real refresh period and, every ~0.5 s, how long
 * before the next refresh each frame finishes decoding (the "lead"). It sends both to the host
 * in a control message (type 0x5511). The host then captures one frame per client refresh period
 * and nudges the capture moments until the lead sits at a target value, far from the edge where
 * frames get dropped. That is a small phase-locked loop: a proportional phase correction plus a
 * slow frequency trim that absorbs the clock difference between the two devices.
 *
 * The controller here has no platform code, so it can be unit tested. The capture loop asks
 * next_capture_interval() for the time to the next capture; nothing changes until a client sends
 * reports, and pacing stops by itself when reports stop.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace display_pacing {
  /// Clock used for capture timing (the same clock as the capture loop).
  using clock = std::chrono::steady_clock;

  /// Control message type of the display pacing report (Sunshine protocol extension range).
  constexpr std::uint16_t REPORT_TYPE = 0x5511;

  /// Magic at the start of the report payload ("S01P" in little-endian byte order).
  constexpr std::uint32_t REPORT_MAGIC = 0x50313053;

  /// Version of the report payload this host understands.
  constexpr std::uint16_t REPORT_VERSION = 1;

  /// Report flag: the client had on-screen timestamps for the window (it always should).
  constexpr std::uint16_t FLAG_RENDER_TIMESTAMPS = 0x0001;

#pragma pack(push, 1)

  /**
   * @brief Report payload sent by Moonlight S01 (little-endian, after the control header).
   */
  struct report_t {
    std::uint32_t magic;  ///< REPORT_MAGIC.
    std::uint16_t version;  ///< REPORT_VERSION.
    std::uint16_t flags;  ///< FLAG_* bits.
    std::uint32_t sequence;  ///< Report counter, starting at 1.
    std::uint32_t display_period_ns;  ///< Measured refresh period of the client screen.
    std::uint32_t tick_period_ns;  ///< Period the host should capture at: display period / frames per refresh.
    std::int32_t lead_median_us;  ///< Median time from decode end to the next screen refresh, within one tick.
    std::int32_t lead_spread_us;  ///< 90th minus 10th percentile of the lead.
    std::uint16_t samples;  ///< Frames that went into the median.
    std::uint16_t frames_decoded;  ///< Frames decoded since the last report.
    std::uint16_t frames_rendered;  ///< Frames that reached the screen since the last report.
    std::uint16_t reserved;  ///< Zero.
  };

#pragma pack(pop)

  static_assert(sizeof(report_t) == 36, "display pacing report must be 36 bytes");

  /**
   * @brief Read a report from a control message payload.
   *
   * @param payload Payload bytes after the control header.
   * @param size Payload size in bytes.
   * @return The report, or nothing when it is too short or has the wrong magic or version.
   */
  std::optional<report_t> parse_report(const void *payload, std::size_t size);

  /**
   * @brief Tuning of the phase-locked loop.
   */
  struct settings_t {
    std::chrono::microseconds target_lead {5000};  ///< Wanted time from decode end to the next screen refresh.
    double phase_gain = 0.5;  ///< Fraction of the measured phase error corrected after each report.
    double frequency_gain = 0.05;  ///< Fraction of the phase error folded into the per-tick frequency trim.
    std::chrono::nanoseconds max_step_per_tick {250'000};  ///< Largest phase change applied to one capture interval.
    double max_trim_fraction = 0.002;  ///< Largest frequency trim, as a fraction of the tick period.
    std::chrono::milliseconds report_timeout {2000};  ///< Pacing stops when no report came for this long.
    std::chrono::microseconds lock_threshold {1000};  ///< Phase error under which a report counts toward lock.
    int lock_reports = 3;  ///< Reports in a row under the threshold to call the loop locked.
    double max_rate_mismatch = 0.03;  ///< Largest difference between the tick rate and the stream frame rate.
    int min_samples = 8;  ///< Fewest frames a report needs to be used.
  };

  /**
   * @brief Outcome of one report.
   */
  enum class result_e {
    accepted,  ///< The report updated the loop.
    bad_period,  ///< Tick or display period out of range (4 to 50 ms).
    rate_mismatch,  ///< Tick rate too far from the stream frame rate.
    few_samples,  ///< Too few frames in the report.
  };

  /**
   * @brief Name of a result, for logs.
   *
   * @param result Result to name.
   * @return Short name.
   */
  std::string_view to_string(result_e result);

  /**
   * @brief What the loop did with one report, for logs and tests.
   */
  struct update_t {
    result_e result = result_e::accepted;  ///< Whether the report was used.
    std::int64_t error_us = 0;  ///< Lead minus target, wrapped into half a tick (positive: frames ready too early).
    std::int64_t shift_ns = 0;  ///< Phase change queued for the next capture intervals (positive: capture later).
    double trim_ns = 0;  ///< Frequency trim added to every capture interval.
    double tick_ns = 0;  ///< Capture interval before trim and phase steps.
    bool locked = false;  ///< Loop locked after this report.
    bool lock_changed = false;  ///< Lock state changed with this report.
    std::uint32_t ticks = 0;  ///< Capture ticks since the previous report.
    std::uint32_t new_frames = 0;  ///< Ticks that captured a new desktop frame since the previous report.
    std::uint32_t late_ticks = 0;  ///< Ticks that woke more than 1 ms late since the previous report.
  };

  /**
   * @brief Phase-locked loop that turns client reports into capture intervals.
   */
  class controller_t {
  public:
    /**
     * @brief Create a controller for one stream.
     *
     * @param settings Loop tuning.
     * @param stream_fps Frame rate the client asked for.
     */
    controller_t(const settings_t &settings, double stream_fps);

    /**
     * @brief Use a report from the client.
     *
     * @param report Parsed report.
     * @param now Time the report arrived.
     * @return What the loop did with it.
     */
    update_t on_report(const report_t &report, clock::time_point now);

    /**
     * @brief Time from this capture to the next one.
     *
     * Call it once per capture. Each call consumes part of the queued phase change.
     *
     * @param now Current time.
     * @return The interval, or nothing when pacing is not active (no report yet, or reports stopped).
     */
    std::optional<std::chrono::nanoseconds> next_interval(clock::time_point now);

    /**
     * @brief Note what one paced capture got, for the per-report counters.
     *
     * @param new_frame The capture had a new desktop frame.
     * @param lateness How late the capture woke up compared to its target time.
     */
    void note_tick(bool new_frame, std::chrono::nanoseconds lateness);

    /**
     * @brief Whether a usable report arrived within the timeout.
     *
     * @param now Current time.
     * @return True while pacing.
     */
    bool active(clock::time_point now) const;

    /**
     * @brief Whether the loop is locked.
     *
     * @return True once the phase error stayed small for a few reports.
     */
    bool locked() const {
      return locked_;
    }

    /**
     * @brief Settings in use.
     *
     * @return Loop tuning.
     */
    const settings_t &settings() const {
      return settings_;
    }

  private:
    settings_t settings_;
    double stream_fps_;
    std::optional<clock::time_point> last_report_;
    double tick_ns_ = 0;
    double trim_ns_ = 0;
    double pending_shift_ns_ = 0;
    int good_reports_ = 0;
    bool locked_ = false;
    std::uint32_t ticks_ = 0;
    std::uint32_t new_frames_ = 0;
    std::uint32_t late_ticks_ = 0;
  };

  /**
   * @brief Start pacing support for a stream (called by the video thread of a session).
   *
   * Pacing itself starts only once the client sends reports.
   *
   * @param settings Loop tuning.
   * @param stream_fps Frame rate the client asked for.
   */
  void begin_session(const settings_t &settings, double stream_fps);

  /**
   * @brief Stop pacing for the stream that began last.
   */
  void end_session();

  /**
   * @brief Hand a report from the control stream to the active controller.
   *
   * @param report Parsed report.
   * @return What the loop did, or nothing when no session has pacing enabled.
   */
  std::optional<update_t> submit_report(const report_t &report);

  /**
   * @brief Interval to the next capture, for the capture loop.
   *
   * @return The interval, or nothing when the capture loop should pace itself as usual.
   */
  std::optional<std::chrono::nanoseconds> next_capture_interval();

  /**
   * @brief Note what one paced capture got.
   *
   * @param new_frame The capture had a new desktop frame.
   * @param lateness How late the capture woke up.
   */
  void note_capture(bool new_frame, std::chrono::nanoseconds lateness);

  /**
   * @brief Fields of the `display_pacing` event in host_events.jsonl.
   *
   * @param report Report from the client.
   * @param update What the loop did with it.
   * @return JSON fields without braces.
   */
  std::string event_fields(const report_t &report, const update_t &update);
}  // namespace display_pacing
