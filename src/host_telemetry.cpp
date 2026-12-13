/**
 * @file src/host_telemetry.cpp
 * @brief Sunshine01 host telemetry: sampler thread, CSV/JSON formatting and change events.
 */
// local includes
#include "host_telemetry.h"

#include "latency_log.h"

// standard includes
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <exception>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

namespace host_telemetry {
  namespace {
    using namespace std::chrono_literals;
    using clock = std::chrono::steady_clock;

    /// A summary line goes to sunshine.log this often.
    constexpr auto SUMMARY_INTERVAL = 30s;
    /// Samples kept for the closing summary (10 hours at one per second).
    constexpr std::size_t MAX_SUMMARY_SAMPLES = 36000;

    /// One CSV column: either a number (with its decimals) or a text field.
    struct column_t {
      const char *name;
      std::optional<double> sample_t::*number;
      std::string sample_t::*text;
      int decimals;
    };

    constexpr column_t num(const char *name, std::optional<double> sample_t::*member, int decimals) {
      return {name, member, nullptr, decimals};
    }

    constexpr column_t txt(const char *name, std::string sample_t::*member) {
      return {name, nullptr, member, 0};
    }

    // The order here is the column order of host_system.csv. Add new columns at the end of a group
    // and bump SCHEMA_VERSION when a column is renamed or removed.
    const column_t columns[] = {
      num("interval_ms", &sample_t::interval_ms, 1),
      num("sample_cost_ms", &sample_t::sample_cost_ms, 2),

      num("gpu_util_pct", &sample_t::gpu_util_pct, 0),
      num("gpu_mem_util_pct", &sample_t::gpu_mem_util_pct, 0),
      num("gpu_enc_util_pct", &sample_t::gpu_enc_util_pct, 0),
      num("gpu_dec_util_pct", &sample_t::gpu_dec_util_pct, 0),
      num("gpu_clock_mhz", &sample_t::gpu_clock_mhz, 0),
      num("gpu_mem_clock_mhz", &sample_t::gpu_mem_clock_mhz, 0),
      num("gpu_video_clock_mhz", &sample_t::gpu_video_clock_mhz, 0),
      num("gpu_power_w", &sample_t::gpu_power_w, 1),
      num("gpu_power_limit_w", &sample_t::gpu_power_limit_w, 1),
      num("gpu_temp_c", &sample_t::gpu_temp_c, 0),
      num("gpu_pstate", &sample_t::gpu_pstate, 0),
      num("gpu_mem_used_mb", &sample_t::gpu_mem_used_mb, 0),
      num("gpu_throttle_mask", &sample_t::gpu_throttle_mask, 0),
      txt("gpu_throttle", &sample_t::gpu_throttle),
      num("nvenc_sessions", &sample_t::nvenc_sessions, 0),
      num("nvenc_fps", &sample_t::nvenc_fps, 0),
      num("nvenc_latency_us", &sample_t::nvenc_latency_us, 0),

      num("cpu_util_pct", &sample_t::cpu_util_pct, 1),
      num("cpu_utility_pct", &sample_t::cpu_utility_pct, 1),
      num("cpu_core_max_pct", &sample_t::cpu_core_max_pct, 0),
      txt("cpu_cores_pct", &sample_t::cpu_cores_pct),
      num("cpu_freq_mhz", &sample_t::cpu_freq_mhz, 0),
      num("cpu_perf_limit_pct", &sample_t::cpu_perf_limit_pct, 0),
      num("cpu_dpc_pct", &sample_t::cpu_dpc_pct, 2),
      num("cpu_interrupt_pct", &sample_t::cpu_interrupt_pct, 2),
      num("cpu_temp_c", &sample_t::cpu_temp_c, 0),
      num("sunshine_cpu_pct", &sample_t::sunshine_cpu_pct, 2),

      num("mem_load_pct", &sample_t::mem_load_pct, 0),
      num("mem_avail_mb", &sample_t::mem_avail_mb, 0),
      num("commit_used_mb", &sample_t::commit_used_mb, 0),
      num("commit_limit_mb", &sample_t::commit_limit_mb, 0),
      num("page_faults_per_s", &sample_t::page_faults_per_s, 0),
      num("hard_faults_per_s", &sample_t::hard_faults_per_s, 0),
      num("sunshine_ws_mb", &sample_t::sunshine_ws_mb, 0),
      num("sunshine_private_mb", &sample_t::sunshine_private_mb, 0),
      num("sunshine_page_faults_per_s", &sample_t::sunshine_page_faults_per_s, 0),

      txt("net_if_type", &sample_t::net_if_type),
      num("net_link_rx_mbps", &sample_t::net_link_rx_mbps, 0),
      num("net_link_tx_mbps", &sample_t::net_link_tx_mbps, 0),
      num("net_rx_mbps", &sample_t::net_rx_mbps, 3),
      num("net_tx_mbps", &sample_t::net_tx_mbps, 3),
      num("net_rx_pps", &sample_t::net_rx_pps, 0),
      num("net_tx_pps", &sample_t::net_tx_pps, 0),
      num("net_rx_errors", &sample_t::net_rx_errors, 0),
      num("net_tx_errors", &sample_t::net_tx_errors, 0),
      num("net_rx_discards", &sample_t::net_rx_discards, 0),
      num("net_tx_discards", &sample_t::net_tx_discards, 0),
      num("net_out_queue", &sample_t::net_out_queue, 0),
      num("udp_in_errors", &sample_t::udp_in_errors, 0),
      num("udp_no_ports", &sample_t::udp_no_ports, 0),

      txt("wifi_state", &sample_t::wifi_state),
      num("wifi_signal_pct", &sample_t::wifi_signal_pct, 0),
      num("wifi_rssi_dbm", &sample_t::wifi_rssi_dbm, 0),
      num("wifi_rx_rate_mbps", &sample_t::wifi_rx_rate_mbps, 0),
      num("wifi_tx_rate_mbps", &sample_t::wifi_tx_rate_mbps, 0),
      txt("wifi_phy", &sample_t::wifi_phy),
      num("wifi_channel", &sample_t::wifi_channel, 0),
      num("wifi_band_ghz", &sample_t::wifi_band_ghz, 1),
      num("wifi_freq_mhz", &sample_t::wifi_freq_mhz, 0),
      num("wifi_ap", &sample_t::wifi_ap, 0),
      num("wifi_streaming_mode", &sample_t::wifi_streaming_mode, 0),
      num("wifi_tx_frames", &sample_t::wifi_tx_frames, 0),
      num("wifi_tx_retries", &sample_t::wifi_tx_retries, 0),
      num("wifi_tx_failed", &sample_t::wifi_tx_failed, 0),
      num("wifi_rx_frames", &sample_t::wifi_rx_frames, 0),
      num("wifi_rx_fcs_errors", &sample_t::wifi_rx_fcs_errors, 0),

      txt("power_source", &sample_t::power_source),
      num("battery_pct", &sample_t::battery_pct, 0),
      txt("power_plan", &sample_t::power_plan),
      txt("power_mode", &sample_t::power_mode),
    };

    std::string number_text(double value, int decimals) {
      if (!std::isfinite(value)) {
        return {};
      }
      if (std::fabs(value) < 0.5 * std::pow(10.0, -decimals)) {
        value = 0.0;  // never print "-0"
      }
      char buffer[48];
      std::snprintf(buffer, sizeof(buffer), "%.*f", decimals, value);
      return buffer;
    }

    /// CSV cell: text with commas, quotes or line breaks is quoted.
    std::string csv_cell(const std::string &text) {
      if (text.find_first_of(",\"\r\n") == std::string::npos) {
        return text;
      }
      std::string out = "\"";
      for (char c : text) {
        if (c == '"') {
          out += '"';
        }
        if (c != '\r' && c != '\n') {
          out += c;
        }
      }
      out += '"';
      return out;
    }

    std::string json_number(const std::optional<double> &value, int decimals) {
      return value ? number_text(*value, decimals) : std::string {"null"};
    }

    std::string json_text(const std::string &text) {
      return "\"" + latency_log::json_escape(text) + "\"";
    }

    struct stats_t {
      double sum = 0;
      double min = 0;
      double max = 0;
      std::size_t count = 0;

      void add(const std::optional<double> &value) {
        if (!value || !std::isfinite(*value)) {
          return;
        }
        if (count == 0) {
          min = max = *value;
        } else {
          min = std::min(min, *value);
          max = std::max(max, *value);
        }
        sum += *value;
        ++count;
      }

      double avg() const {
        return count ? sum / (double) count : 0.0;
      }
    };

    stats_t stats_of(const std::vector<sample_t> &samples, std::optional<double> sample_t::*member) {
      stats_t s;
      for (const auto &sample : samples) {
        s.add(sample.*member);
      }
      return s;
    }

    std::string most_common(const std::vector<sample_t> &samples, std::string sample_t::*member) {
      std::map<std::string, int> counts;
      for (const auto &sample : samples) {
        if (!(sample.*member).empty()) {
          ++counts[sample.*member];
        }
      }
      std::string best;
      int best_count = 0;
      for (const auto &[value, count] : counts) {
        if (count > best_count) {
          best = value;
          best_count = count;
        }
      }
      return best;
    }

    struct state_t {
      std::mutex mutex;
      std::condition_variable cv;
      bool running = false;
      bool stop_requested = false;
      std::thread thread;
    };

    state_t &state() {
      static state_t s;
      return s;
    }

    std::atomic<bool> g_active {false};

    void log_line(latency_log::level_e level, const std::string &message) {
      latency_log::log_message(level, message);
    }

    void sampler_loop(options_t options, probe_factory_t factory) {
      auto &s = state();
      const std::string tag = "Host telemetry [" + options.session_id + "]";

      std::unique_ptr<probe_t> probe;
      try {
        probe = factory ? factory(options) : make_platform_probe(options);
      } catch (const std::exception &e) {
        log_line(latency_log::level_e::warning, tag + ": could not start: " + e.what());
      }

      if (!probe) {
        log_line(latency_log::level_e::info, tag + ": not available on this platform, host_system.csv is not written");
        latency_log::record_event("host_telemetry", "\"available\":false");
        std::unique_lock lk {s.mutex};
        s.cv.wait(lk, [&s] {
          return s.stop_requested;
        });
        return;
      }

      static_info_t info;
      info.emplace_back("schema", std::to_string(SCHEMA_VERSION));
      info.emplace_back("session_id", json_text(options.session_id));
      info.emplace_back("interval_ms", std::to_string(options.interval.count()));
      try {
        probe->describe(info);
      } catch (const std::exception &e) {
        log_line(latency_log::level_e::warning, tag + ": reading the fixed facts failed: " + e.what());
      }
      {
        std::ofstream json {options.dir / "host_system.json", std::ios::out | std::ios::trunc};
        json << format_static_info(info);
      }

      std::ofstream csv {options.dir / "host_system.csv", std::ios::out | std::ios::trunc};
      if (!csv) {
        log_line(latency_log::level_e::error, tag + ": could not open " + (options.dir / "host_system.csv").string());
      }
      csv << csv_header() << '\n';
      csv.flush();
      latency_log::record_event("host_telemetry", "\"available\":true,\"interval_ms\":" + std::to_string(options.interval.count()));
      log_line(latency_log::level_e::info, tag + ": sampling every " + std::to_string(options.interval.count()) + " ms into " + (options.dir / "host_system.csv").string());

      std::optional<sample_t> previous;
      std::optional<clock::time_point> previous_time;
      std::vector<sample_t> window;
      std::vector<sample_t> whole;
      std::uint64_t rows = 0;
      bool reported_error = false;
      auto next_tick = clock::now();
      auto next_summary = clock::now() + SUMMARY_INTERVAL;

      while (true) {
        bool stopping;
        {
          std::unique_lock lk {s.mutex};
          s.cv.wait_until(lk, next_tick, [&s] {
            return s.stop_requested;
          });
          stopping = s.stop_requested;
        }

        const auto started = clock::now();
        sample_t sample;
        sample.t_us = latency_log::to_session_us(started);
        if (previous_time) {
          sample.interval_ms = std::chrono::duration<double, std::milli>(started - *previous_time).count();
        }
        try {
          probe->sample(sample);
        } catch (const std::exception &e) {
          if (!reported_error) {
            log_line(latency_log::level_e::warning, tag + ": a sample failed: " + e.what());
            reported_error = true;
          }
        }
        sample.sample_cost_ms = std::chrono::duration<double, std::milli>(clock::now() - started).count();

        csv << format_sample(sample) << '\n';
        csv.flush();
        ++rows;

        if (previous) {
          for (const auto &[type, fields] : change_events(*previous, sample)) {
            latency_log::record_event(type, fields);
          }
        }
        window.push_back(sample);
        previous = std::move(sample);
        previous_time = started;

        const auto now = clock::now();
        if (now >= next_summary || stopping) {
          if (!window.empty()) {
            log_line(latency_log::level_e::info, tag + " last " + std::to_string(window.size()) + " samples: " + summarize(window));
            if (whole.size() < MAX_SUMMARY_SAMPLES) {
              whole.insert(whole.end(), window.begin(), window.end());
            }
            window.clear();
          }
          next_summary = now + SUMMARY_INTERVAL;
        }

        if (stopping) {
          if (!whole.empty()) {
            log_line(latency_log::level_e::info, tag + " whole session: " + summarize(whole));
          }
          log_line(latency_log::level_e::info, tag + " closed: " + std::to_string(rows) + " samples in " + (options.dir / "host_system.csv").string());
          return;
        }

        next_tick += options.interval;
        if (next_tick < now) {
          // Sampling fell behind (slow driver call); start a fresh schedule instead of bursting.
          next_tick = now + options.interval;
        }
      }
    }
  }  // namespace

  bool start(const options_t &options, probe_factory_t factory) {
    auto &s = state();
    std::lock_guard lg {s.mutex};
    if (s.running) {
      return false;
    }
    options_t copy = options;
    if (copy.interval < 100ms) {
      copy.interval = 100ms;
    }
    s.stop_requested = false;
    s.running = true;
    g_active = true;
    s.thread = std::thread {sampler_loop, std::move(copy), std::move(factory)};
    return true;
  }

  void stop() {
    auto &s = state();
    std::thread thread;
    {
      std::lock_guard lg {s.mutex};
      if (!s.running) {
        return;
      }
      s.stop_requested = true;
      thread = std::move(s.thread);
    }
    s.cv.notify_all();
    if (thread.joinable()) {
      thread.join();
    }
    std::lock_guard lg {s.mutex};
    s.running = false;
    g_active = false;
  }

  bool active() {
    return g_active.load(std::memory_order_relaxed);
  }

  std::string csv_header() {
    std::string header = "t_us";
    for (const auto &column : columns) {
      header += ',';
      header += column.name;
    }
    return header;
  }

  std::string format_sample(const sample_t &sample) {
    std::string line = std::to_string(sample.t_us);
    for (const auto &column : columns) {
      line += ',';
      if (column.number) {
        const auto &value = sample.*(column.number);
        if (value) {
          line += number_text(*value, column.decimals);
        }
      } else {
        line += csv_cell(sample.*(column.text));
      }
    }
    return line;
  }

  std::string format_static_info(const static_info_t &info) {
    std::string out = "{\n";
    for (std::size_t i = 0; i < info.size(); ++i) {
      out += "  " + json_text(info[i].first) + ": " + (info[i].second.empty() ? std::string {"null"} : info[i].second);
      out += i + 1 < info.size() ? ",\n" : "\n";
    }
    out += "}\n";
    return out;
  }

  std::string throttle_reasons_text(std::uint64_t mask) {
    if (mask == 0) {
      return "none";
    }
    static const std::pair<std::uint64_t, const char *> names[] = {
      {0x1ull, "gpu_idle"},
      {0x2ull, "app_clocks"},
      {0x4ull, "sw_power_cap"},
      {0x8ull, "hw_slowdown"},
      {0x10ull, "sync_boost"},
      {0x20ull, "sw_thermal"},
      {0x40ull, "hw_thermal"},
      {0x80ull, "hw_power_brake"},
      {0x100ull, "display_clocks"},
    };
    std::string text;
    std::uint64_t known = 0;
    for (const auto &[bit, name] : names) {
      known |= bit;
      if (mask & bit) {
        if (!text.empty()) {
          text += '|';
        }
        text += name;
      }
    }
    if (const auto rest = mask & ~known) {
      char buffer[32];
      std::snprintf(buffer, sizeof(buffer), "0x%llx", (unsigned long long) rest);
      if (!text.empty()) {
        text += '|';
      }
      text += buffer;
    }
    return text;
  }

  bool throttle_is_limiting(std::uint64_t mask) {
    // Power cap, hardware slowdown, software/hardware thermal and power brake. Idle, application clocks,
    // sync boost and display clocks are not the GPU being held back under load.
    return (mask & (0x4ull | 0x8ull | 0x20ull | 0x40ull | 0x80ull)) != 0;
  }

  std::optional<double> counter_delta(std::uint64_t previous, std::uint64_t current) {
    if (current < previous) {
      return std::nullopt;
    }
    return (double) (current - previous);
  }

  std::optional<double> counter_rate(std::uint64_t previous, std::uint64_t current, double seconds) {
    if (!(seconds > 0.0)) {
      return std::nullopt;
    }
    auto delta = counter_delta(previous, current);
    if (!delta) {
      return std::nullopt;
    }
    return *delta / seconds;
  }

  std::optional<double> wifi_band_ghz(double freq_mhz, int channel) {
    if (freq_mhz > 0) {
      if (freq_mhz < 3000) {
        return 2.4;
      }
      if (freq_mhz < 5925) {
        return 5.0;
      }
      return 6.0;
    }
    if (channel > 0) {
      return channel <= 14 ? 2.4 : 5.0;
    }
    return std::nullopt;
  }

  std::string wifi_phy_name(int phy_type) {
    switch (phy_type) {
      case 4:
        return "a";
      case 5:
        return "b";
      case 6:
        return "g";
      case 7:
        return "n";
      case 8:
        return "ac";
      case 9:
        return "ad";
      case 10:
        return "ax";
      case 11:
        return "be";
      default:
        return "phy" + std::to_string(phy_type);
    }
  }

  std::string power_plan_name(const std::string &guid) {
    if (guid == "381b4222-f694-41f0-9685-ff5bb260df2e") {
      return "balanced";
    }
    if (guid == "8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c") {
      return "high_performance";
    }
    if (guid == "a1841308-3541-4fab-bc81-f71556f20b4a") {
      return "power_saver";
    }
    if (guid == "e9a42b02-d5df-448d-aa00-03f14749eb61") {
      return "ultimate_performance";
    }
    return "custom:" + guid;
  }

  std::string power_mode_name(const std::string &guid) {
    if (guid == "ded574b5-45a0-4f42-8737-46345c09c238") {
      return "best_performance";
    }
    if (guid == "3af9b8d9-7c97-431d-ad78-34a8bfea439f") {
      return "better_performance";
    }
    if (guid == "00000000-0000-0000-0000-000000000000") {
      return "balanced";
    }
    if (guid == "961cc777-2547-4f9d-8174-7d86181b8a7a") {
      return "best_power_efficiency";
    }
    return "other:" + guid;
  }

  std::string normalize_client_address(const std::string &address) {
    std::string text = address;
    if (!text.empty() && text.front() == '[') {
      const auto end = text.find(']');
      text = text.substr(1, end == std::string::npos ? std::string::npos : end - 1);
    }
    if (const auto zone = text.find('%'); zone != std::string::npos) {
      text.erase(zone);
    }
    std::string lower = text;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
      return (char) std::tolower(c);
    });
    const std::string mapped = "::ffff:";
    if (lower.rfind(mapped, 0) == 0 && lower.find('.') != std::string::npos) {
      return text.substr(mapped.size());
    }
    return text;
  }

  int id_tracker_t::id_for(const std::string &key) {
    auto it = ids.find(key);
    if (it != ids.end()) {
      return it->second;
    }
    const int id = (int) ids.size() + 1;
    ids.emplace(key, id);
    return id;
  }

  std::vector<event_t> change_events(const sample_t &previous, const sample_t &current) {
    std::vector<event_t> events;
    auto changed_text = [&](const std::string &a, const std::string &b) {
      return !a.empty() && !b.empty() && a != b;
    };

    if (changed_text(previous.net_if_type, current.net_if_type)) {
      events.emplace_back("net_adapter_change", "\"from\":" + json_text(previous.net_if_type) + ",\"to\":" + json_text(current.net_if_type));
    }

    if (changed_text(previous.wifi_state, current.wifi_state)) {
      events.emplace_back("wifi_state", "\"from\":" + json_text(previous.wifi_state) + ",\"to\":" + json_text(current.wifi_state));
    }

    if (previous.wifi_ap && current.wifi_ap && *previous.wifi_ap != *current.wifi_ap) {
      events.emplace_back(
        "wifi_roam",
        "\"from_ap\":" + json_number(previous.wifi_ap, 0) + ",\"to_ap\":" + json_number(current.wifi_ap, 0) +
          ",\"rssi_before_dbm\":" + json_number(previous.wifi_rssi_dbm, 0) + ",\"rssi_after_dbm\":" + json_number(current.wifi_rssi_dbm, 0) +
          ",\"channel\":" + json_number(current.wifi_channel, 0) + ",\"band_ghz\":" + json_number(current.wifi_band_ghz, 1)
      );
    } else if (previous.wifi_channel && current.wifi_channel && *previous.wifi_channel != *current.wifi_channel) {
      events.emplace_back(
        "wifi_channel_change",
        "\"from\":" + json_number(previous.wifi_channel, 0) + ",\"to\":" + json_number(current.wifi_channel, 0) +
          ",\"band_ghz\":" + json_number(current.wifi_band_ghz, 1)
      );
    }

    if (previous.wifi_streaming_mode && current.wifi_streaming_mode && *previous.wifi_streaming_mode != *current.wifi_streaming_mode) {
      events.emplace_back("wifi_streaming_mode", "\"on\":" + std::string {*current.wifi_streaming_mode != 0 ? "true" : "false"});
    }

    if (previous.gpu_throttle_mask && current.gpu_throttle_mask) {
      const auto before = (std::uint64_t) *previous.gpu_throttle_mask;
      const auto after = (std::uint64_t) *current.gpu_throttle_mask;
      const bool was_limited = throttle_is_limiting(before);
      const bool is_limited = throttle_is_limiting(after);
      const std::string details = ",\"power_w\":" + json_number(current.gpu_power_w, 1) + ",\"power_limit_w\":" +
                                  json_number(current.gpu_power_limit_w, 1) + ",\"temp_c\":" + json_number(current.gpu_temp_c, 0) +
                                  ",\"clock_mhz\":" + json_number(current.gpu_clock_mhz, 0);
      if (is_limited && (!was_limited || before != after)) {
        events.emplace_back("gpu_throttle", "\"reasons\":" + json_text(throttle_reasons_text(after)) + details);
      } else if (was_limited && !is_limited) {
        events.emplace_back("gpu_throttle_end", "\"reasons\":" + json_text(throttle_reasons_text(after)) + details);
      }
    }

    if (previous.gpu_power_limit_w && current.gpu_power_limit_w && std::fabs(*previous.gpu_power_limit_w - *current.gpu_power_limit_w) >= 1.0) {
      events.emplace_back("gpu_power_limit_change", "\"from_w\":" + json_number(previous.gpu_power_limit_w, 1) + ",\"to_w\":" + json_number(current.gpu_power_limit_w, 1));
    }

    if (previous.cpu_perf_limit_pct && current.cpu_perf_limit_pct) {
      constexpr double limited_below = 90.0;
      const bool was_limited = *previous.cpu_perf_limit_pct < limited_below;
      const bool is_limited = *current.cpu_perf_limit_pct < limited_below;
      if (was_limited != is_limited) {
        events.emplace_back(is_limited ? "cpu_limited" : "cpu_limited_end", "\"perf_limit_pct\":" + json_number(current.cpu_perf_limit_pct, 0) + ",\"freq_mhz\":" + json_number(current.cpu_freq_mhz, 0) + ",\"temp_c\":" + json_number(current.cpu_temp_c, 0));
      }
    }

    if (changed_text(previous.power_source, current.power_source)) {
      events.emplace_back("power_change", "\"what\":\"source\",\"from\":" + json_text(previous.power_source) + ",\"to\":" + json_text(current.power_source));
    }
    if (changed_text(previous.power_plan, current.power_plan)) {
      events.emplace_back("power_change", "\"what\":\"plan\",\"from\":" + json_text(previous.power_plan) + ",\"to\":" + json_text(current.power_plan));
    }
    if (changed_text(previous.power_mode, current.power_mode)) {
      events.emplace_back("power_change", "\"what\":\"mode\",\"from\":" + json_text(previous.power_mode) + ",\"to\":" + json_text(current.power_mode));
    }
    return events;
  }

  std::string summarize(const std::vector<sample_t> &samples) {
    if (samples.empty()) {
      return {};
    }
    std::ostringstream out;
    auto pct = [](double v) {
      return number_text(v, 0) + "%";
    };

    bool any = false;
    auto part = [&](const std::string &text) {
      if (text.empty()) {
        return;
      }
      if (any) {
        out << "; ";
      }
      out << text;
      any = true;
    };

    // GPU
    {
      std::ostringstream gpu;
      const auto util = stats_of(samples, &sample_t::gpu_util_pct);
      if (util.count) {
        gpu << "GPU " << pct(util.avg()) << " (max " << pct(util.max) << ")";
        const auto enc = stats_of(samples, &sample_t::gpu_enc_util_pct);
        if (enc.count) {
          gpu << ", NVENC " << pct(enc.avg()) << " (max " << pct(enc.max) << ")";
        }
        const auto temp = stats_of(samples, &sample_t::gpu_temp_c);
        if (temp.count) {
          gpu << ", " << number_text(temp.max, 0) << " C max";
        }
        const auto power = stats_of(samples, &sample_t::gpu_power_w);
        const auto limit = stats_of(samples, &sample_t::gpu_power_limit_w);
        if (power.count) {
          gpu << ", " << number_text(power.avg(), 0) << " W avg / " << number_text(power.max, 0) << " max";
          if (limit.count) {
            gpu << " (limit " << number_text(limit.min, 0) << (limit.max != limit.min ? "-" + number_text(limit.max, 0) : std::string {}) << " W)";
          }
        }
        int limited = 0;
        std::map<std::string, int> reasons;
        for (const auto &s : samples) {
          if (s.gpu_throttle_mask && throttle_is_limiting((std::uint64_t) *s.gpu_throttle_mask)) {
            ++limited;
            ++reasons[s.gpu_throttle];
          }
        }
        if (limited) {
          std::string top;
          int top_count = 0;
          for (const auto &[r, c] : reasons) {
            if (c > top_count) {
              top = r;
              top_count = c;
            }
          }
          gpu << ", limited in " << limited << " of " << samples.size() << " samples (" << top << ")";
        }
      }
      part(gpu.str());
    }

    // CPU
    {
      std::ostringstream cpu;
      const auto util = stats_of(samples, &sample_t::cpu_util_pct);
      if (util.count) {
        cpu << "CPU " << pct(util.avg()) << " (max " << pct(util.max) << ")";
        const auto core = stats_of(samples, &sample_t::cpu_core_max_pct);
        if (core.count) {
          cpu << ", busiest core " << pct(core.avg()) << " avg / " << pct(core.max) << " max";
        }
        const auto freq = stats_of(samples, &sample_t::cpu_freq_mhz);
        if (freq.count) {
          cpu << ", " << number_text(freq.avg(), 0) << " MHz (min " << number_text(freq.min, 0) << ")";
        }
        const auto limit = stats_of(samples, &sample_t::cpu_perf_limit_pct);
        if (limit.count && limit.min < 100.0) {
          cpu << ", perf limit min " << pct(limit.min);
        }
        const auto dpc = stats_of(samples, &sample_t::cpu_dpc_pct);
        if (dpc.count) {
          cpu << ", DPC " << number_text(dpc.avg(), 1) << "% (max " << number_text(dpc.max, 1) << "%)";
        }
        const auto own = stats_of(samples, &sample_t::sunshine_cpu_pct);
        if (own.count) {
          cpu << ", Sunshine " << number_text(own.avg(), 1) << "%";
        }
      }
      part(cpu.str());
    }

    // Memory
    {
      std::ostringstream mem;
      const auto load = stats_of(samples, &sample_t::mem_load_pct);
      if (load.count) {
        mem << "RAM " << pct(load.avg()) << " (max " << pct(load.max) << ")";
        const auto hard = stats_of(samples, &sample_t::hard_faults_per_s);
        if (hard.count) {
          mem << ", hard faults " << number_text(hard.avg(), 0) << "/s (max " << number_text(hard.max, 0) << ")";
        }
      }
      part(mem.str());
    }

    // Network and Wi-Fi
    {
      std::ostringstream net;
      const auto type = most_common(samples, &sample_t::net_if_type);
      const auto tx = stats_of(samples, &sample_t::net_tx_mbps);
      if (!type.empty() || tx.count) {
        net << "Net " << (type.empty() ? std::string {"?"} : type);
        if (tx.count) {
          net << " tx " << number_text(tx.avg(), 1) << " Mbps (max " << number_text(tx.max, 1) << ")";
        }
        double errors = 0;
        for (const auto &s : samples) {
          errors += s.net_tx_errors.value_or(0) + s.net_rx_errors.value_or(0) + s.net_tx_discards.value_or(0) + s.net_rx_discards.value_or(0);
        }
        if (errors > 0) {
          net << ", " << number_text(errors, 0) << " adapter errors/discards";
        }
      }
      const auto rssi = stats_of(samples, &sample_t::wifi_rssi_dbm);
      const auto signal = stats_of(samples, &sample_t::wifi_signal_pct);
      if (rssi.count || signal.count) {
        net << ", Wi-Fi";
        if (rssi.count) {
          net << " " << number_text(rssi.avg(), 0) << " dBm (min " << number_text(rssi.min, 0) << ")";
        } else {
          net << " signal " << pct(signal.avg()) << " (min " << pct(signal.min) << ")";
        }
        const auto rate = stats_of(samples, &sample_t::wifi_tx_rate_mbps);
        if (rate.count) {
          net << ", tx rate " << number_text(rate.avg(), 0) << " Mbps (min " << number_text(rate.min, 0) << ")";
        }
        const auto phy = most_common(samples, &sample_t::wifi_phy);
        const auto band = stats_of(samples, &sample_t::wifi_band_ghz);
        const auto channel = stats_of(samples, &sample_t::wifi_channel);
        if (channel.count) {
          net << ", ch " << number_text(channel.max, 0);
        }
        if (band.count) {
          net << " " << number_text(band.max, 1) << " GHz";
        }
        if (!phy.empty()) {
          net << " 802.11" << phy;
        }
        int roams = 0;
        for (std::size_t i = 1; i < samples.size(); ++i) {
          if (samples[i - 1].wifi_ap && samples[i].wifi_ap && *samples[i - 1].wifi_ap != *samples[i].wifi_ap) {
            ++roams;
          }
        }
        net << ", roams " << roams;
        const auto retries = stats_of(samples, &sample_t::wifi_tx_retries);
        const auto frames = stats_of(samples, &sample_t::wifi_tx_frames);
        if (retries.count && frames.count && frames.sum > 0) {
          net << ", retries " << number_text(100.0 * retries.sum / frames.sum, 1) << "%";
        }
      }
      part(net.str());
    }

    // Power
    {
      std::string power;
      const auto source = most_common(samples, &sample_t::power_source);
      const auto mode = most_common(samples, &sample_t::power_mode);
      const auto plan = most_common(samples, &sample_t::power_plan);
      if (!source.empty() || !mode.empty() || !plan.empty()) {
        power = "Power";
        for (const auto &value : {source, plan, mode}) {
          if (!value.empty()) {
            power += " " + value;
          }
        }
      }
      part(power);
    }

    const auto cost = stats_of(samples, &sample_t::sample_cost_ms);
    if (cost.count) {
      part("sampling cost " + number_text(cost.avg(), 1) + " ms avg / " + number_text(cost.max, 1) + " max");
    }
    return out.str();
  }

#ifndef _WIN32
  std::unique_ptr<probe_t> make_platform_probe(const options_t &) {
    // Only the Windows host is measured for now.
    return nullptr;
  }
#endif
}  // namespace host_telemetry
