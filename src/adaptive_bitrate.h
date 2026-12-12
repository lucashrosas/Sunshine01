/**
 * @file src/adaptive_bitrate.h
 * @brief Declarations for the adaptive video bitrate controller.
 */
#pragma once

// standard includes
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
    int previous_bitrate_kbps;  ///< Bitrate before the window was evaluated.
    int bitrate_kbps;  ///< Bitrate after the window was evaluated.

    /**
     * @brief Check whether the window changed the bitrate.
     *
     * @return `true` when the bitrate after the window differs from the one before it.
     */
    bool changed() const {
      return bitrate_kbps != previous_bitrate_kbps;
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
     */
    controller_t(mode_e mode, int max_bitrate_kbps, clock::time_point now);

    /**
     * @brief Check whether the controller changes the bitrate.
     *
     * @return `true` when a mode other than `mode_e::disabled` is set and the ceiling is positive.
     */
    bool enabled() const;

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

    mutable std::mutex _mutex;  ///< Guards the state below, shared by the control and video threads.
    int _current_bitrate_kbps;  ///< Bitrate the encoder should use now.
    const clock::time_point _started;  ///< Time the stream started, for the startup grace.
    clock::time_point _window_start;  ///< Start of the running evaluation window.
    clock::time_point _last_congestion;  ///< End of the last window that counted as congestion.
    clock::time_point _last_decrease;  ///< Time of the last decrease.
    bool _decreased_once = false;  ///< Whether a decrease has happened, so the first one skips the cooldown.

    std::uint64_t _window_sent = 0;  ///< Data packets sent in the running window.
    std::uint64_t _window_recovered = 0;  ///< Lost data packets rebuilt by FEC in the running window.
    std::uint64_t _window_unrecovered = 0;  ///< Lost data packets in unrecoverable FEC blocks in the running window.
    int _window_fec_frame_losses = 0;  ///< Unrecoverable frames reported through FEC status in the running window.
    int _window_frame_requests = 0;  ///< IDR and invalidation requests in the running window, after the startup grace.
    int _window_ignored_frame_requests = 0;  ///< IDR and invalidation requests ignored in the running window during the startup grace.
    int _carried_frame_requests = 0;  ///< Requests from the previous window that didn't count yet and wait for another one.
  };

}  // namespace adaptive_bitrate
