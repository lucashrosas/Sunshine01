/**
 * @file src/adaptive_bitrate.cpp
 * @brief Definitions for the adaptive video bitrate controller.
 */
// standard includes
#include <algorithm>
#include <cmath>

// local includes
#include "adaptive_bitrate.h"

namespace adaptive_bitrate {

  namespace {
    /**
     * @brief Read a big-endian 16-bit value.
     *
     * @param data First byte of the value.
     * @return Value in host byte order.
     */
    std::uint16_t read_be16(const unsigned char *data) {
      return static_cast<std::uint16_t>((data[0] << 8) | data[1]);
    }

    /**
     * @brief Read a big-endian 32-bit value.
     *
     * @param data First byte of the value.
     * @return Value in host byte order.
     */
    std::uint32_t read_be32(const unsigned char *data) {
      return (static_cast<std::uint32_t>(data[0]) << 24) |
             (static_cast<std::uint32_t>(data[1]) << 16) |
             (static_cast<std::uint32_t>(data[2]) << 8) |
             static_cast<std::uint32_t>(data[3]);
    }

    /**
     * @brief Compute the bitrate floor for a profile.
     *
     * @param profile Profile providing the floor fraction.
     * @param max_bitrate_kbps Bitrate ceiling.
     * @return Floor in kbps, at least 1 when the ceiling is positive.
     */
    int min_bitrate_for(const profile_t &profile, int max_bitrate_kbps) {
      if (max_bitrate_kbps <= 0) {
        return 0;
      }
      const auto floor = static_cast<int>(std::lround(max_bitrate_kbps * profile.min_fraction));
      return std::clamp(floor, 1, max_bitrate_kbps);
    }
  }  // namespace

  mode_e mode_from_view(std::string_view view) {
    if (view == "wifi") {
      return mode_e::wifi;
    }
    if (view == "wired") {
      return mode_e::wired;
    }
    return mode_e::disabled;
  }

  std::string_view to_string(mode_e mode) {
    switch (mode) {
      case mode_e::wifi:
        return "wifi";
      case mode_e::wired:
        return "wired";
      case mode_e::disabled:
      default:
        return "disabled";
    }
  }

  profile_t profile_for(mode_e mode) {
    using namespace std::chrono_literals;

    if (mode == mode_e::wired) {
      return profile_t {
        .loss_threshold = 0.06,
        .recovered_loss_threshold = 0.15,
        .frame_loss_threshold = 2,
        .decrease_factor = 0.85,
        .increase_step = 0.10,
        .min_fraction = 0.50,
        .window = 500ms,
        .decrease_cooldown = 1000ms,
        .clean_time_before_increase = 2000ms,
        .startup_grace = 3000ms,
        .frame_loss_confirm_window = 1000ms,
      };
    }

    return profile_t {
      .loss_threshold = 0.03,
      .recovered_loss_threshold = 0.10,
      .frame_loss_threshold = 1,
      .decrease_factor = 0.75,
      .increase_step = 0.05,
      .min_fraction = 0.25,
      .window = 500ms,
      .decrease_cooldown = 1000ms,
      .clean_time_before_increase = 4000ms,
      .startup_grace = 3000ms,
      .frame_loss_confirm_window = 1000ms,
    };
  }

  int starting_bitrate_kbps(int requested_kbps, int max_bitrate_kbps) {
    return max_bitrate_kbps > 0 ? std::min(requested_kbps, max_bitrate_kbps) : requested_kbps;
  }

  std::uint32_t frame_fec_status_t::lost_data_packets() const {
    if (received_data_packets >= total_data_packets) {
      return 0;
    }
    return static_cast<std::uint32_t>(total_data_packets - received_data_packets);
  }

  bool frame_fec_status_t::unrecoverable() const {
    return static_cast<std::uint32_t>(received_data_packets) + received_parity_packets < total_data_packets;
  }

  std::optional<frame_fec_status_t> parse_frame_fec_status(std::string_view payload) {
    if (payload.size() < FRAME_FEC_STATUS_SIZE) {
      return std::nullopt;
    }

    const auto *data = reinterpret_cast<const unsigned char *>(payload.data());
    return frame_fec_status_t {
      .frame_index = read_be32(data),
      .highest_received_sequence_number = read_be16(data + 4),
      .next_contiguous_sequence_number = read_be16(data + 6),
      .missing_packets_before_highest_received = read_be16(data + 8),
      .total_data_packets = read_be16(data + 10),
      .total_parity_packets = read_be16(data + 12),
      .received_data_packets = read_be16(data + 14),
      .received_parity_packets = read_be16(data + 16),
      .fec_percentage = data[18],
      .multi_fec_block_index = data[19],
      .multi_fec_block_count = data[20],
    };
  }

  controller_t::controller_t(mode_e mode, int max_bitrate_kbps, clock::time_point now):
      _mode {mode},
      _profile {profile_for(mode)},
      _max_bitrate_kbps {std::max(max_bitrate_kbps, 0)},
      _min_bitrate_kbps {min_bitrate_for(_profile, _max_bitrate_kbps)},
      _stream_start {now},
      _current_bitrate_kbps {_max_bitrate_kbps},
      _window_start {now},
      _last_congestion {now},
      _last_decrease {now} {
  }

  bool controller_t::enabled() const {
    return _mode != mode_e::disabled && _max_bitrate_kbps > 0;
  }

  mode_e controller_t::mode() const {
    return _mode;
  }

  int controller_t::max_bitrate_kbps() const {
    return _max_bitrate_kbps;
  }

  int controller_t::min_bitrate_kbps() const {
    return _min_bitrate_kbps;
  }

  int controller_t::current_bitrate_kbps() const {
    std::scoped_lock lock {_mutex};
    return _current_bitrate_kbps;
  }

  void controller_t::on_data_packets_sent(std::uint64_t count) {
    std::scoped_lock lock {_mutex};
    _window_sent += count;
  }

  void controller_t::on_frame_fec_status(const frame_fec_status_t &status) {
    std::scoped_lock lock {_mutex};
    // Moonlight only sends this status when a block needed FEC, so most of the loss it reports was already rebuilt.
    // Keep that apart from the loss the client could not rebuild, which always shows on screen.
    if (status.unrecoverable()) {
      _window_unrecoverable_lost += status.lost_data_packets();
      ++_window_fec_frame_losses;
    } else {
      _window_recovered_lost += status.lost_data_packets();
    }
  }

  void controller_t::on_frame_loss(clock::time_point now) {
    std::scoped_lock lock {_mutex};
    if (now - _stream_start < _profile.startup_grace) {
      // The client asks for IDR frames while its decoder starts, which says nothing about the network
      ++_window_ignored_frame_loss_requests;
      return;
    }

    const bool confirmed = _last_frame_loss_request && now - *_last_frame_loss_request <= _profile.frame_loss_confirm_window;
    if (confirmed) {
      if (!_last_frame_loss_request_counted) {
        // Count the first request of the pair too, now that a second one shows it was a real loss
        ++_window_reported_frame_losses;
      }
      ++_window_reported_frame_losses;
      _last_frame_loss_request_counted = true;
    } else {
      // A single request may come from a decoder reset, so wait for a second one before counting it
      ++_window_ignored_frame_loss_requests;
      _last_frame_loss_request_counted = false;
    }
    _last_frame_loss_request = now;
  }

  std::optional<window_report_t> controller_t::update(clock::time_point now) {
    if (!enabled()) {
      return std::nullopt;
    }

    std::scoped_lock lock {_mutex};
    if (now - _window_start < _profile.window) {
      return std::nullopt;
    }

    const auto ratio = [this](std::uint64_t lost) {
      return _window_sent > 0 ? static_cast<double>(lost) / static_cast<double>(_window_sent) : 0.0;
    };
    const auto lost = _window_recovered_lost + _window_unrecoverable_lost;

    window_report_t report {
      .data_packets_sent = _window_sent,
      .data_packets_lost = lost,
      .loss_ratio = ratio(lost),
      .recovered_packets_lost = _window_recovered_lost,
      .recovered_loss_ratio = ratio(_window_recovered_lost),
      .unrecoverable_packets_lost = _window_unrecoverable_lost,
      .unrecoverable_loss_ratio = ratio(_window_unrecoverable_lost),
      // Moonlight reports a dropped frame both as an FEC status and as a reference frame invalidation,
      // so take the larger count instead of adding them up.
      .frame_losses = std::max(_window_fec_frame_losses, _window_reported_frame_losses),
      .ignored_frame_loss_requests = _window_ignored_frame_loss_requests,
      .congested = false,
      .previous_bitrate_kbps = _current_bitrate_kbps,
      .bitrate_kbps = _current_bitrate_kbps,
    };

    const bool loss_congestion = report.data_packets_sent > 0 &&
                                 (report.unrecoverable_loss_ratio >= _profile.loss_threshold || report.recovered_loss_ratio >= _profile.recovered_loss_threshold);
    const bool frame_congestion = report.frame_losses >= _profile.frame_loss_threshold;
    report.congested = loss_congestion || frame_congestion;

    if (report.congested) {
      _last_congestion = now;
      if (!_decreased_once || now - _last_decrease >= _profile.decrease_cooldown) {
        const auto lowered = static_cast<int>(std::lround(_current_bitrate_kbps * _profile.decrease_factor));
        _current_bitrate_kbps = std::clamp(lowered, _min_bitrate_kbps, _max_bitrate_kbps);
        _last_decrease = now;
        _decreased_once = true;
      }
    } else if (_current_bitrate_kbps < _max_bitrate_kbps && now - _last_congestion >= _profile.clean_time_before_increase) {
      const auto step = std::max(1, static_cast<int>(std::lround(_max_bitrate_kbps * _profile.increase_step)));
      _current_bitrate_kbps = std::min(_current_bitrate_kbps + step, _max_bitrate_kbps);
    }

    report.bitrate_kbps = _current_bitrate_kbps;

    _window_start = now;
    _window_sent = 0;
    _window_recovered_lost = 0;
    _window_unrecoverable_lost = 0;
    _window_fec_frame_losses = 0;
    _window_reported_frame_losses = 0;
    _window_ignored_frame_loss_requests = 0;

    return report;
  }

}  // namespace adaptive_bitrate
