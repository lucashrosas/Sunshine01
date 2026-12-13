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
        .frame_requests_in_a_row = 2,
        .frame_request_startup_grace = 3000ms,
        .decrease_factor = 0.85,
        .increase_step = 0.10,
        .min_fraction = 0.50,
        .window = 500ms,
        .decrease_cooldown = 1000ms,
        .clean_time_before_increase = 2000ms,
        .fec_min_percentage = 5,
        .fec_max_percentage = 30,
        .fec_step_up = 5,
        .fec_step_down = 5,
        .fec_clean_time_before_decrease = 2000ms,
        .fec_decrease_interval = 1000ms,
      };
    }

    return profile_t {
      .loss_threshold = 0.03,
      .recovered_loss_threshold = 0.10,
      .frame_loss_threshold = 1,
      .frame_requests_in_a_row = 2,
      .frame_request_startup_grace = 3000ms,
      .decrease_factor = 0.75,
      .increase_step = 0.05,
      .min_fraction = 0.25,
      .window = 500ms,
      .decrease_cooldown = 1000ms,
      .clean_time_before_increase = 4000ms,
      .fec_min_percentage = 10,
      .fec_max_percentage = 50,
      .fec_step_up = 10,
      .fec_step_down = 5,
      .fec_clean_time_before_decrease = 4000ms,
      .fec_decrease_interval = 1000ms,
    };
  }

  int capped_bitrate_kbps(int requested_kbps, int max_bitrate_kbps) {
    return max_bitrate_kbps > 0 ? std::min(requested_kbps, max_bitrate_kbps) : requested_kbps;
  }

  int max_fec_percentage_for_frame(int requested_percentage, std::size_t frame_packets, int max_blocks, int max_shards) {
    for (int percentage = std::max(requested_percentage, 0); percentage >= 0; --percentage) {
      // Same integer math as the video thread: data shards per block, then blocks per frame
      const auto data_shards_per_block = static_cast<std::size_t>((max_shards * 100) / (100 + percentage));
      if (data_shards_per_block == 0) {
        continue;
      }
      const auto blocks = (frame_packets + data_shards_per_block - 1) / data_shards_per_block;
      if (blocks <= static_cast<std::size_t>(max_blocks)) {
        return percentage;
      }
    }
    return 0;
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

  double frame_fec_status_t::parity_needed_percentage() const {
    if (total_data_packets == 0) {
      return 0.0;
    }
    const auto sent = static_cast<std::uint32_t>(total_data_packets) + total_parity_packets;
    const auto received = static_cast<std::uint32_t>(received_data_packets) + received_parity_packets;
    if (received >= sent) {
      return 0.0;
    }
    return 100.0 * static_cast<double>(sent - received) / static_cast<double>(total_data_packets);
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

  controller_t::controller_t(mode_e mode, int max_bitrate_kbps, clock::time_point now, int base_fec_percentage, bool adaptive_fec):
      _mode {mode},
      _profile {profile_for(mode)},
      _max_bitrate_kbps {std::max(max_bitrate_kbps, 0)},
      _min_bitrate_kbps {min_bitrate_for(_profile, _max_bitrate_kbps)},
      _adaptive_fec {adaptive_fec && mode != mode_e::disabled && _max_bitrate_kbps > 0},
      _base_fec_percentage {std::max(base_fec_percentage, 0)},
      // Start where the configuration says, but never above the profile's ceiling
      _fec_percentage {_adaptive_fec ? std::min(_base_fec_percentage, _profile.fec_max_percentage) : _base_fec_percentage},
      _current_bitrate_kbps {_max_bitrate_kbps},
      _started {now},
      _window_start {now},
      _last_congestion {now},
      _last_decrease {now},
      _encoder_bitrate_kbps {_max_bitrate_kbps},
      _last_fec_trouble {now},
      _last_fec_change {now} {
  }

  bool controller_t::adaptive_fec() const {
    return _adaptive_fec;
  }

  int controller_t::current_fec_percentage() const {
    return _fec_percentage.load(std::memory_order_relaxed);
  }

  int controller_t::base_fec_percentage() const {
    return _base_fec_percentage;
  }

  int controller_t::encoder_bitrate_for(int target_kbps, int fec_percentage) const {
    if (!_adaptive_fec || fec_percentage <= _base_fec_percentage) {
      return target_kbps;
    }
    // Keep video plus parity within what the session had at the starting FEC percentage
    const auto budget_kbps = static_cast<int>(std::lround(
      static_cast<double>(_max_bitrate_kbps) * (100.0 + _base_fec_percentage) / (100.0 + fec_percentage)
    ));
    return std::clamp(std::min(target_kbps, budget_kbps), std::min(_min_bitrate_kbps, target_kbps), _max_bitrate_kbps);
  }

  void controller_t::update_fec(window_report_t &report, clock::time_point now) {
    const int fec = _fec_percentage.load(std::memory_order_relaxed);
    report.previous_fec_percentage = fec;
    report.fec_percentage = fec;
    if (!_adaptive_fec) {
      return;
    }

    const double needed = report.worst_block_parity_needed;
    // Trouble: a block FEC couldn't rebuild, or a block that used half of its parity or more
    report.fec_trouble = report.data_packets_unrecovered > 0 || report.fec_frame_losses > 0 || (fec > 0 && needed >= fec * 0.5) || (fec == 0 && needed > 0.0);

    int next = fec;
    if (report.fec_trouble) {
      _last_fec_trouble = now;
      // Step up, or jump to twice what the worst block needed, whichever is higher
      const auto wanted = std::max(fec + _profile.fec_step_up, static_cast<int>(std::ceil(needed * 2.0)));
      next = std::min(wanted, std::max(_profile.fec_max_percentage, fec));
    } else if (needed > fec * 0.25) {
      // Parity is still being used: hold the percentage and restart the clean timer
      _last_fec_trouble = now;
    } else if (fec > _profile.fec_min_percentage && now - _last_fec_trouble >= _profile.fec_clean_time_before_decrease && now - _last_fec_change >= _profile.fec_decrease_interval) {
      next = std::max(fec - _profile.fec_step_down, _profile.fec_min_percentage);
    }

    if (next != fec) {
      _fec_percentage.store(next, std::memory_order_relaxed);
      _last_fec_change = now;
      report.fec_percentage = next;
    }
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
    // Reed-Solomon rebuilds either every missing data packet of a block or none of them
    _window_worst_parity_needed = std::max(_window_worst_parity_needed, status.parity_needed_percentage());
    if (status.unrecoverable()) {
      _window_unrecovered += status.lost_data_packets();
      ++_window_fec_frame_losses;
    } else {
      _window_recovered += status.lost_data_packets();
    }
  }

  void controller_t::on_frame_loss(clock::time_point now) {
    std::scoped_lock lock {_mutex};
    if (now - _started < _profile.frame_request_startup_grace) {
      ++_window_ignored_frame_requests;
      return;
    }
    ++_window_frame_requests;
  }

  std::optional<window_report_t> controller_t::update(clock::time_point now) {
    if (!enabled()) {
      return std::nullopt;
    }

    std::scoped_lock lock {_mutex};
    if (now - _window_start < _profile.window) {
      return std::nullopt;
    }

    const auto ratio = [this](std::uint64_t packets) {
      return _window_sent > 0 ? static_cast<double>(packets) / static_cast<double>(_window_sent) : 0.0;
    };

    // A lone IDR or invalidation request can come from a decoder reset, so it waits one window for
    // another request before counting as a lost frame.
    int counted_requests = 0;
    if (_window_frame_requests > 0 && _window_frame_requests + _carried_frame_requests >= _profile.frame_requests_in_a_row) {
      counted_requests = _window_frame_requests + _carried_frame_requests;
      _carried_frame_requests = 0;
    } else {
      _carried_frame_requests = _window_frame_requests;
    }

    window_report_t report {
      .data_packets_sent = _window_sent,
      .data_packets_lost = _window_recovered + _window_unrecovered,
      .data_packets_recovered = _window_recovered,
      .data_packets_unrecovered = _window_unrecovered,
      .loss_ratio = ratio(_window_recovered + _window_unrecovered),
      .recovered_loss_ratio = ratio(_window_recovered),
      .unrecovered_loss_ratio = ratio(_window_unrecovered),
      .fec_frame_losses = _window_fec_frame_losses,
      .frame_requests = _window_frame_requests,
      .ignored_frame_requests = _window_ignored_frame_requests,
      .counted_frame_requests = counted_requests,
      // Moonlight reports a dropped frame both as an FEC status and as a reference frame invalidation,
      // so take the larger count instead of adding them up.
      .frame_losses = std::max(_window_fec_frame_losses, counted_requests),
      .recovered_loss_congestion = false,
      .unrecovered_loss_congestion = false,
      .frame_loss_congestion = false,
      .congested = false,
      .previous_bitrate_kbps = _current_bitrate_kbps,
      .bitrate_kbps = _current_bitrate_kbps,
      .worst_block_parity_needed = _window_worst_parity_needed,
      .fec_trouble = false,
      .previous_fec_percentage = 0,
      .fec_percentage = 0,
      .previous_encoder_bitrate_kbps = _encoder_bitrate_kbps,
      .encoder_bitrate_kbps = _encoder_bitrate_kbps,
    };

    report.recovered_loss_congestion = _window_sent > 0 && report.recovered_loss_ratio >= _profile.recovered_loss_threshold;
    report.unrecovered_loss_congestion = _window_sent > 0 && report.unrecovered_loss_ratio >= _profile.loss_threshold;
    report.frame_loss_congestion = report.frame_losses >= _profile.frame_loss_threshold;
    report.congested = report.recovered_loss_congestion || report.unrecovered_loss_congestion || report.frame_loss_congestion;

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

    update_fec(report, now);
    _encoder_bitrate_kbps = encoder_bitrate_for(_current_bitrate_kbps, report.fec_percentage);
    report.encoder_bitrate_kbps = _encoder_bitrate_kbps;

    _window_start = now;
    _window_sent = 0;
    _window_recovered = 0;
    _window_unrecovered = 0;
    _window_fec_frame_losses = 0;
    _window_frame_requests = 0;
    _window_ignored_frame_requests = 0;
    _window_worst_parity_needed = 0.0;

    return report;
  }

}  // namespace adaptive_bitrate
