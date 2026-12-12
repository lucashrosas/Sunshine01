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
    double loss_threshold;  ///< Fraction of video data packets lost in FEC blocks the client could not rebuild, in one window, that counts as congestion.
    double recovered_loss_threshold;  ///< Fraction of video data packets lost but rebuilt by FEC, in one window, that counts as congestion.
    int frame_loss_threshold;  ///< Lost frames in one window that count as congestion.
    double decrease_factor;  ///< Multiplier applied to the current bitrate when congestion is detected.
    double increase_step;  ///< Fraction of the maximum bitrate added after a clean period.
    double min_fraction;  ///< Lowest bitrate allowed, as a fraction of the maximum bitrate.
    std::chrono::milliseconds window;  ///< Length of one evaluation window.
    std::chrono::milliseconds decrease_cooldown;  ///< Minimum time between two decreases.
    std::chrono::milliseconds clean_time_before_increase;  ///< Time without congestion required before each increase.
    std::chrono::milliseconds startup_grace;  ///< Time after the stream starts during which IDR and reference frame invalidation requests are ignored.
    std::chrono::milliseconds frame_loss_confirm_window;  ///< Longest gap between two IDR or invalidation requests for them to count as frame losses.
  };

  /**
   * @brief Get the tuning values for an adaptive bitrate mode.
   *
   * @param mode Mode whose profile is requested.
   * @return Profile used for the mode. The Wi-Fi profile is returned for `mode_e::disabled`.
   */
  profile_t profile_for(mode_e mode);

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
   * @brief Get the bitrate the encoder starts a stream with.
   *
   * Applies the `max_bitrate` setting to the bitrate the client requested, the same way for every encoder,
   * so the adaptive bitrate controller and the encoder start from the same value.
   *
   * @param requested_kbps Bitrate requested by the client.
   * @param max_bitrate_kbps Configured `max_bitrate`, where zero or less means no limit.
   * @return Requested bitrate, capped at `max_bitrate_kbps` when that is positive.
   */
  int starting_bitrate_kbps(int requested_kbps, int max_bitrate_kbps);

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
    double loss_ratio;  ///< All lost packets divided by sent, or zero when nothing was sent.
    std::uint64_t recovered_packets_lost;  ///< Lost data packets in FEC blocks the client rebuilt.
    double recovered_loss_ratio;  ///< Recovered lost packets divided by sent, or zero when nothing was sent.
    std::uint64_t unrecoverable_packets_lost;  ///< Lost data packets in FEC blocks the client could not rebuild.
    double unrecoverable_loss_ratio;  ///< Unrecoverable lost packets divided by sent, or zero when nothing was sent.
    int frame_losses;  ///< Lost frames counted during the window.
    int ignored_frame_loss_requests;  ///< IDR or invalidation requests not counted, because the stream had just started or no second request followed yet.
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
     * @brief Record a lost frame reported without FEC details, such as an IDR request or a reference frame invalidation.
     *
     * The client also asks for an IDR frame for reasons that have nothing to do with the network, such as a decoder reset.
     * So requests are ignored during the profile's startup grace, and a request counts only when another one
     * arrives within the profile's confirmation window. The first request of such a pair then counts too.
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

    const clock::time_point _stream_start;  ///< Time the stream started, for the startup grace.

    mutable std::mutex _mutex;  ///< Guards the state below, shared by the control and video threads.
    int _current_bitrate_kbps;  ///< Bitrate the encoder should use now.
    clock::time_point _window_start;  ///< Start of the running evaluation window.
    clock::time_point _last_congestion;  ///< End of the last window that counted as congestion.
    clock::time_point _last_decrease;  ///< Time of the last decrease.
    bool _decreased_once = false;  ///< Whether a decrease has happened, so the first one skips the cooldown.

    std::uint64_t _window_sent = 0;  ///< Data packets sent in the running window.
    std::uint64_t _window_recovered_lost = 0;  ///< Data packets lost but rebuilt by FEC in the running window.
    std::uint64_t _window_unrecoverable_lost = 0;  ///< Data packets lost in blocks FEC could not rebuild in the running window.
    int _window_fec_frame_losses = 0;  ///< Unrecoverable frames reported through FEC status in the running window.
    int _window_reported_frame_losses = 0;  ///< Confirmed frame losses reported without FEC details in the running window.
    int _window_ignored_frame_loss_requests = 0;  ///< IDR or invalidation requests not counted in the running window.
    std::optional<clock::time_point> _last_frame_loss_request;  ///< Time of the last IDR or invalidation request after the startup grace.
    bool _last_frame_loss_request_counted = false;  ///< Whether the last request was already counted as a frame loss.
  };

}  // namespace adaptive_bitrate
