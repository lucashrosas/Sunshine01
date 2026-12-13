/**
 * @file src/adaptive_bitrate.h
 * @brief Declarations for the adaptive video bitrate controller.
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string_view>

namespace adaptive_bitrate {

  /**
   * @brief Steady clock used by the controller for its evaluation windows.
   */
  using clock = std::chrono::steady_clock;

  /**
   * @brief Enumerates the adaptive bitrate modes that can be configured.
   */
  enum class mode_e {
    disabled,  ///< Keep the bitrate requested by the client for the whole session.
    wifi,  ///< React quickly to packet loss, for hosts or clients on a wireless network.
    wired,  ///< Tolerate more packet loss and stay close to the requested bitrate, for wired networks.
  };

  /**
   * @brief Convert a configuration value to an adaptive bitrate mode.
   *
   * @param view Configuration value, such as `disabled`, `wifi` or `wired`.
   * @return Matching mode, or `mode_e::disabled` for an unknown value.
   */
  mode_e mode_from_view(std::string_view view);

  /**
   * @brief Convert an adaptive bitrate mode to its configuration value.
   *
   * @param mode Mode to convert.
   * @return Configuration value naming the mode.
   */
  std::string_view to_string(mode_e mode);

  /**
   * @brief Tuning values that decide when and how much the bitrate changes.
   */
  struct profile_t {
    double loss_threshold;  ///< Fraction of video data packets lost in unrecoverable FEC blocks in one window that counts as congestion.
    double recovered_loss_threshold;  ///< Fraction of video data packets lost but rebuilt by FEC in one window that counts as congestion.
    int frame_loss_threshold;  ///< Unrecoverable frames in one window that count as congestion.
    int frame_requests_in_a_row;  ///< IDR or reference frame invalidation requests, in one window or two consecutive ones, needed before they count as lost frames.
    std::chrono::milliseconds frame_request_startup_grace;  ///< Time after the stream starts during which IDR and invalidation requests are ignored.
    double decrease_factor;  ///< Multiplier applied to the current bitrate when congestion is detected.
    double increase_step;  ///< Fraction of the maximum bitrate added after a clean period.
    double min_fraction;  ///< Lowest bitrate allowed, as a fraction of the maximum bitrate.
    std::chrono::milliseconds window;  ///< Length of one evaluation window.
    std::chrono::milliseconds decrease_cooldown;  ///< Minimum time between two decreases.
    std::chrono::milliseconds clean_time_before_increase;  ///< Time without congestion required before each increase.
    int fec_min_percentage;  ///< Lowest FEC percentage adaptive FEC goes down to on a clean network.
    int fec_max_percentage;  ///< Highest FEC percentage adaptive FEC goes up to.
    int fec_step_up;  ///< Percentage points added to FEC when a block was lost or used most of its parity.
    int fec_step_down;  ///< Percentage points removed from FEC after a clean period.
    std::chrono::milliseconds fec_clean_time_before_decrease;  ///< Time without FEC trouble required before FEC goes down.
    std::chrono::milliseconds fec_decrease_interval;  ///< Minimum time between two FEC decreases.
  };

  /**
   * @brief Get the tuning values for an adaptive bitrate mode.
   *
   * @param mode Mode whose profile is requested.
   * @return Profile used for the mode. The Wi-Fi profile is returned for `mode_e::disabled`.
   */
  profile_t profile_for(mode_e mode);

  /**
   * @brief Apply the `max_bitrate` setting to the bitrate the client asked for.
   *
   * The encoders and the adaptive bitrate controller both use this, so they start from the same bitrate.
   *
   * @param requested_kbps Bitrate the client asked for, in kbps.
   * @param max_bitrate_kbps Configured `max_bitrate` in kbps, or zero or less for no limit.
   * @return Bitrate the encoder should start with, in kbps.
   */
  int capped_bitrate_kbps(int requested_kbps, int max_bitrate_kbps);

  /**
   * @brief Find the highest FEC percentage, up to the one requested, that still fits a frame in the FEC block limit.
   *
   * A higher FEC percentage leaves room for fewer data packets per Reed-Solomon block, and the protocol
   * allows only `max_blocks` blocks per frame. This mirrors the block count the video thread computes,
   * so a large frame such as an IDR frame keeps FEC instead of being sent without it.
   *
   * @param requested_percentage FEC percentage the controller wants.
   * @param frame_packets Packets the frame takes before parity is added.
   * @param max_blocks FEC blocks allowed per frame.
   * @param max_shards Data and parity shards allowed per block.
   * @return The requested percentage, or a lower one that fits. Zero when even zero FEC doesn't fit.
   */
  int max_fec_percentage_for_frame(int requested_percentage, std::size_t frame_packets, int max_blocks, int max_shards);

  /**
   * @brief Per-frame forward error correction status reported by Moonlight.
   *
   * Moonlight sends this Sunshine protocol extension (control message 0x5502) when a frame needed
   * FEC recovery or could not be recovered.
   */
  struct frame_fec_status_t {
    std::uint32_t frame_index;  ///< Index of the frame the status describes.
    std::uint16_t highest_received_sequence_number;  ///< Highest RTP sequence number received for the frame.
    std::uint16_t next_contiguous_sequence_number;  ///< Next RTP sequence number expected in order.
    std::uint16_t missing_packets_before_highest_received;  ///< Packets missing before the highest received one.
    std::uint16_t total_data_packets;  ///< Data packets the host sent for the FEC block.
    std::uint16_t total_parity_packets;  ///< Parity packets the host sent for the FEC block.
    std::uint16_t received_data_packets;  ///< Data packets the client received for the FEC block.
    std::uint16_t received_parity_packets;  ///< Parity packets the client received for the FEC block.
    std::uint8_t fec_percentage;  ///< FEC percentage the block was sent with.
    std::uint8_t multi_fec_block_index;  ///< Index of the FEC block inside the frame.
    std::uint8_t multi_fec_block_count;  ///< Number of FEC blocks in the frame.

    /**
     * @brief Count the data packets that never reached the client.
     *
     * @return Missing data packets, or zero when the counters are inconsistent.
     */
    std::uint32_t lost_data_packets() const;

    /**
     * @brief Check whether the client could rebuild the FEC block.
     *
     * @return `true` when fewer packets arrived than the data packets needed to rebuild the block.
     */
    bool unrecoverable() const;

    /**
     * @brief Parity the block would have needed to rebuild every missing packet.
     *
     * @return Missing data and parity packets as a percentage of the block's data packets, or zero when it has none.
     */
    double parity_needed_percentage() const;
  };

  /**
   * @brief Size in bytes of the packed frame FEC status payload.
   */
  constexpr std::size_t FRAME_FEC_STATUS_SIZE = 21;

  /**
   * @brief Parse the big-endian frame FEC status payload sent by Moonlight.
   *
   * @param payload Control message payload, without the message header.
   * @return Parsed status, or `std::nullopt` when the payload is too short.
   */
  std::optional<frame_fec_status_t> parse_frame_fec_status(std::string_view payload);

  /**
   * @brief Summary of one finished evaluation window.
   */
  struct window_report_t {
    std::uint64_t data_packets_sent;  ///< Video data packets sent during the window.
    std::uint64_t data_packets_lost;  ///< Video data packets the client reported missing during the window, recovered or not.
    std::uint64_t data_packets_recovered;  ///< Missing video data packets the client rebuilt from FEC parity.
    std::uint64_t data_packets_unrecovered;  ///< Missing video data packets in FEC blocks the client couldn't rebuild.
    double loss_ratio;  ///< All lost packets divided by sent, or zero when nothing was sent.
    double recovered_loss_ratio;  ///< Recovered packets divided by sent, or zero when nothing was sent.
    double unrecovered_loss_ratio;  ///< Unrecovered packets divided by sent, or zero when nothing was sent.
    int fec_frame_losses;  ///< Frames with an unrecoverable FEC block reported during the window.
    int frame_requests;  ///< IDR and reference frame invalidation requests received during the window after the startup grace.
    int ignored_frame_requests;  ///< IDR and reference frame invalidation requests ignored during the startup grace.
    int counted_frame_requests;  ///< Requests counted as lost frames, because enough of them arrived in a row.
    int frame_losses;  ///< Lost frames used for the decision: the larger of `fec_frame_losses` and `counted_frame_requests`.
    bool recovered_loss_congestion;  ///< Whether recovered packet loss reached its threshold.
    bool unrecovered_loss_congestion;  ///< Whether unrecovered packet loss reached its threshold.
    bool frame_loss_congestion;  ///< Whether lost frames reached their threshold.
    bool congested;  ///< Whether the window counted as congestion.
    int previous_bitrate_kbps;  ///< Bitrate target before the window was evaluated.
    int bitrate_kbps;  ///< Bitrate target after the window was evaluated.
    double worst_block_parity_needed;  ///< Parity the worst reported block needed, as a percentage of its data packets.
    bool fec_trouble;  ///< Whether a block was lost or used at least half of its parity, which raises FEC.
    int previous_fec_percentage;  ///< FEC percentage before the window was evaluated.
    int fec_percentage;  ///< FEC percentage after the window was evaluated.
    int previous_encoder_bitrate_kbps;  ///< Bitrate the encoder used before the window.
    int encoder_bitrate_kbps;  ///< Bitrate the encoder should use now: the target, lowered when FEC is above its starting value.

    /**
     * @brief Check whether the window changed the encoder bitrate.
     *
     * @return `true` when the encoder bitrate after the window differs from the one before it.
     */
    bool changed() const {
      return encoder_bitrate_kbps != previous_encoder_bitrate_kbps;
    }

    /**
     * @brief Check whether the window changed the FEC percentage.
     *
     * @return `true` when the FEC percentage after the window differs from the one before it.
     */
    bool fec_changed() const {
      return fec_percentage != previous_fec_percentage;
    }
  };

  /**
   * @brief Adjusts the video bitrate of one stream from the packet loss the client reports.
   *
   * The controller lowers the bitrate when the client loses packets or frames, and raises it again
   * in small steps once the stream has been clean for a while, up to the bitrate the session started with.
   * All methods are thread safe.
   */
  class controller_t {
  public:
    /**
     * @brief Create a controller for one stream.
     *
     * @param mode Configured adaptive bitrate mode.
     * @param max_bitrate_kbps Bitrate the encoder was created with, used as the ceiling.
     * @param now Time the stream started.
     * @param base_fec_percentage FEC percentage from the configuration, used as the starting value.
     *        The session bitrate was already lowered to leave room for this much FEC.
     * @param adaptive_fec Whether the controller also changes the FEC percentage.
     */
    controller_t(mode_e mode, int max_bitrate_kbps, clock::time_point now, int base_fec_percentage = 20, bool adaptive_fec = false);

    /**
     * @brief Check whether the controller changes the bitrate.
     *
     * @return `true` when a mode other than `mode_e::disabled` is set and the ceiling is positive.
     */
    bool enabled() const;

    /**
     * @brief Check whether the controller changes the FEC percentage.
     *
     * @return `true` when the controller is enabled and adaptive FEC was requested.
     */
    bool adaptive_fec() const;

    /**
     * @brief Get the FEC percentage frames should use now.
     *
     * Safe to call for every frame: it doesn't take the lock.
     *
     * @return Current FEC percentage.
     */
    int current_fec_percentage() const;

    /**
     * @brief Get the FEC percentage the session started with.
     *
     * @return Starting FEC percentage.
     */
    int base_fec_percentage() const;

    /**
     * @brief Get the mode the controller was created with.
     *
     * @return Configured mode.
     */
    mode_e mode() const;

    /**
     * @brief Get the bitrate ceiling.
     *
     * @return Ceiling in kbps.
     */
    int max_bitrate_kbps() const;

    /**
     * @brief Get the lowest bitrate the controller will choose.
     *
     * @return Floor in kbps.
     */
    int min_bitrate_kbps() const;

    /**
     * @brief Get the bitrate the controller currently wants the encoder to use.
     *
     * @return Current bitrate in kbps.
     */
    int current_bitrate_kbps() const;

    /**
     * @brief Count video data packets sent to the client.
     *
     * @param count Data packets sent, parity packets excluded.
     */
    void on_data_packets_sent(std::uint64_t count);

    /**
     * @brief Record a frame FEC status reported by the client.
     *
     * @param status Parsed status.
     */
    void on_frame_fec_status(const frame_fec_status_t &status);

    /**
     * @brief Record an IDR or reference frame invalidation request from the client.
     *
     * One request alone doesn't count as congestion, because the client also asks for an IDR frame
     * when its decoder resets. Requests during the startup grace are ignored.
     *
     * @param now Time the request arrived.
     */
    void on_frame_loss(clock::time_point now);

    /**
     * @brief Evaluate the current window when it has finished.
     *
     * @param now Current time.
     * @return Report of the finished window, or `std::nullopt` while the window is still running or the controller is disabled.
     */
    std::optional<window_report_t> update(clock::time_point now);

  private:
    const mode_e _mode;  ///< Configured mode.
    const profile_t _profile;  ///< Tuning values for the mode.
    const int _max_bitrate_kbps;  ///< Bitrate ceiling in kbps.
    const int _min_bitrate_kbps;  ///< Bitrate floor in kbps.
    const bool _adaptive_fec;  ///< Whether FEC changes with the loss the client reports.
    const int _base_fec_percentage;  ///< FEC percentage from the configuration.
    std::atomic<int> _fec_percentage;  ///< FEC percentage frames use now, read by the video thread without the lock.

    mutable std::mutex _mutex;  ///< Guards the state below, shared by the control and video threads.
    int _current_bitrate_kbps;  ///< Bitrate the encoder should use now.
    const clock::time_point _started;  ///< Time the stream started, for the startup grace.
    clock::time_point _window_start;  ///< Start of the running evaluation window.
    clock::time_point _last_congestion;  ///< End of the last window that counted as congestion.
    clock::time_point _last_decrease;  ///< Time of the last decrease.
    bool _decreased_once = false;  ///< Whether a decrease has happened, so the first one skips the cooldown.
    int _encoder_bitrate_kbps;  ///< Bitrate the encoder uses now.
    clock::time_point _last_fec_trouble;  ///< End of the last window where a block was lost or used most of its parity.
    clock::time_point _last_fec_change;  ///< Time FEC last changed.

    std::uint64_t _window_sent = 0;  ///< Data packets sent in the running window.
    std::uint64_t _window_recovered = 0;  ///< Lost data packets rebuilt by FEC in the running window.
    std::uint64_t _window_unrecovered = 0;  ///< Lost data packets in unrecoverable FEC blocks in the running window.
    int _window_fec_frame_losses = 0;  ///< Unrecoverable frames reported through FEC status in the running window.
    int _window_frame_requests = 0;  ///< IDR and invalidation requests in the running window, after the startup grace.
    int _window_ignored_frame_requests = 0;  ///< IDR and invalidation requests ignored in the running window during the startup grace.
    int _carried_frame_requests = 0;  ///< Requests from the previous window that didn't count yet and wait for another one.
    double _window_worst_parity_needed = 0.0;  ///< Highest parity a reported block needed in the running window, in percent.

    /**
     * @brief Move the FEC percentage after a window.
     *
     * @param report Window report to read and fill in. The caller holds the lock.
     * @param now Time the window ended.
     */
    void update_fec(window_report_t &report, clock::time_point now);

    /**
     * @brief Bitrate the encoder should use for a target and FEC percentage.
     *
     * Above the starting FEC percentage, the video bitrate goes down so video plus parity stays
     * within what the session had at the starting percentage.
     *
     * @param target_kbps Bitrate chosen by the loss controller.
     * @param fec_percentage FEC percentage in use.
     * @return Encoder bitrate in kbps.
     */
    int encoder_bitrate_for(int target_kbps, int fec_percentage) const;
  };

}  // namespace adaptive_bitrate
