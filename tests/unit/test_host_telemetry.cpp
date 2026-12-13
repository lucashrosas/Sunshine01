/**
 * @file tests/unit/test_host_telemetry.cpp
 * @brief Tests for the Sunshine01 host telemetry (formatting, change events and the sampler thread).
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// local includes
#include <src/host_telemetry.h>
#include <src/latency_log.h>

using namespace std::chrono_literals;

namespace {
  /// Split a CSV line, honoring double quotes.
  std::vector<std::string> split_csv_quoted(const std::string &line) {
    std::vector<std::string> cells;
    std::string cell;
    bool quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
      const char c = line[i];
      if (quoted) {
        if (c == '"' && i + 1 < line.size() && line[i + 1] == '"') {
          cell += '"';
          ++i;
        } else if (c == '"') {
          quoted = false;
        } else {
          cell += c;
        }
      } else if (c == '"') {
        quoted = true;
      } else if (c == ',') {
        cells.push_back(cell);
        cell.clear();
      } else {
        cell += c;
      }
    }
    cells.push_back(cell);
    return cells;
  }

  std::string cell_of(const std::string &header_line, const std::string &row_line, const std::string &name) {
    const auto header = split_csv_quoted(header_line);
    const auto cells = split_csv_quoted(row_line);
    for (std::size_t i = 0; i < header.size() && i < cells.size(); ++i) {
      if (header[i] == name) {
        return cells[i];
      }
    }
    return "<missing>";
  }

  std::vector<std::string> read_lines(const std::filesystem::path &path) {
    std::vector<std::string> lines;
    std::ifstream in {path};
    std::string line;
    while (std::getline(in, line)) {
      lines.push_back(line);
    }
    return lines;
  }

  std::string read_text(const std::filesystem::path &path) {
    std::ifstream in {path};
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
  }

  std::filesystem::path fresh_dir(const std::string &name) {
    auto dir = std::filesystem::temp_directory_path() / ("sunshine01_telemetry_" + name);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
  }

  bool has_event(const std::vector<host_telemetry::event_t> &events, const std::string &type) {
    for (const auto &[t, fields] : events) {
      if (t == type) {
        return true;
      }
    }
    return false;
  }

  /// Fake probe: a GPU that starts throttling and a Wi-Fi client that roams on the third sample.
  class fake_probe_t: public host_telemetry::probe_t {
  public:
    explicit fake_probe_t(std::atomic<int> *samples):
        samples(samples) {}

    void describe(host_telemetry::static_info_t &info) override {
      info.emplace_back("gpu_name", "\"Fake GPU\"");
      info.emplace_back("ram_mb", "16000");
    }

    void sample(host_telemetry::sample_t &s) override {
      const int n = ++*samples;
      s.gpu_util_pct = 50 + n;
      s.gpu_enc_util_pct = 30;
      s.gpu_power_w = 55.5;
      s.gpu_power_limit_w = 60;
      s.gpu_temp_c = 70;
      s.gpu_throttle_mask = n >= 3 ? 0x4 : 0x0;
      s.gpu_throttle = host_telemetry::throttle_reasons_text((std::uint64_t) *s.gpu_throttle_mask);
      s.cpu_util_pct = 25;
      s.cpu_cores_pct = "10;20;30";
      s.mem_load_pct = 60;
      s.net_if_type = "wifi";
      s.net_tx_mbps = 20.5;
      s.wifi_state = "connected";
      s.wifi_rssi_dbm = n >= 3 ? -70 : -50;
      s.wifi_channel = n >= 3 ? 36 : 52;
      s.wifi_band_ghz = 5.0;
      s.wifi_ap = n >= 3 ? 2 : 1;
      s.power_source = "ac";
      s.power_plan = "balanced";
      s.power_mode = "best_performance";
    }

  private:
    std::atomic<int> *samples;
  };
}  // namespace

TEST(HostTelemetryTest, HeaderAndRowHaveTheSameColumns) {
  host_telemetry::sample_t s;
  s.t_us = 1234567;
  s.gpu_util_pct = 87.4;
  s.gpu_power_w = 58.26;
  s.cpu_cores_pct = "1;2;3";
  s.wifi_band_ghz = 2.4;
  s.power_plan = "custom:1,2";  // a comma must be quoted

  const auto header = host_telemetry::csv_header();
  const auto row = host_telemetry::format_sample(s);
  EXPECT_EQ(split_csv_quoted(header).size(), split_csv_quoted(row).size());
  EXPECT_EQ(header.rfind("t_us,interval_ms,sample_cost_ms,gpu_util_pct", 0), 0u);

  EXPECT_EQ(cell_of(header, row, "t_us"), "1234567");
  EXPECT_EQ(cell_of(header, row, "gpu_util_pct"), "87");
  EXPECT_EQ(cell_of(header, row, "gpu_power_w"), "58.3");
  EXPECT_EQ(cell_of(header, row, "cpu_cores_pct"), "1;2;3");
  EXPECT_EQ(cell_of(header, row, "wifi_band_ghz"), "2.4");
  EXPECT_EQ(cell_of(header, row, "power_plan"), "custom:1,2");
  EXPECT_EQ(cell_of(header, row, "gpu_temp_c"), "");  // not measured stays empty
  EXPECT_EQ(cell_of(header, row, "wifi_rssi_dbm"), "");
}

TEST(HostTelemetryTest, NoPrivateColumns) {
  const auto header = host_telemetry::csv_header();
  for (const char *word : {"ssid", "bssid", "mac", "address", "serial", "ip"}) {
    for (const auto &column : split_csv_quoted(header)) {
      EXPECT_EQ(column.find(word), std::string::npos) << column;
    }
  }
}

TEST(HostTelemetryTest, NegativeZeroIsPrintedAsZero) {
  host_telemetry::sample_t s;
  s.net_rx_mbps = -0.0001;
  const auto header = host_telemetry::csv_header();
  EXPECT_EQ(cell_of(header, host_telemetry::format_sample(s), "net_rx_mbps"), "0.000");
}

TEST(HostTelemetryTest, ThrottleReasons) {
  EXPECT_EQ(host_telemetry::throttle_reasons_text(0), "none");
  EXPECT_EQ(host_telemetry::throttle_reasons_text(0x1), "gpu_idle");
  EXPECT_EQ(host_telemetry::throttle_reasons_text(0x4 | 0x40), "sw_power_cap|hw_thermal");
  EXPECT_EQ(host_telemetry::throttle_reasons_text(0x8 | 0x1000), "hw_slowdown|0x1000");
  EXPECT_FALSE(host_telemetry::throttle_is_limiting(0x0));
  EXPECT_FALSE(host_telemetry::throttle_is_limiting(0x1 | 0x100));
  EXPECT_TRUE(host_telemetry::throttle_is_limiting(0x4));
  EXPECT_TRUE(host_telemetry::throttle_is_limiting(0x20));
  EXPECT_TRUE(host_telemetry::throttle_is_limiting(0x80));
}

TEST(HostTelemetryTest, CounterDeltaAndRate) {
  EXPECT_EQ(host_telemetry::counter_delta(100, 150), 50.0);
  EXPECT_FALSE(host_telemetry::counter_delta(150, 100));  // reset or wrap
  EXPECT_EQ(host_telemetry::counter_rate(0, 1000, 0.5), 2000.0);
  EXPECT_FALSE(host_telemetry::counter_rate(0, 1000, 0.0));
  EXPECT_FALSE(host_telemetry::counter_rate(5, 1, 1.0));
}

TEST(HostTelemetryTest, WifiBandAndPhy) {
  EXPECT_EQ(host_telemetry::wifi_band_ghz(2437, 6), 2.4);
  EXPECT_EQ(host_telemetry::wifi_band_ghz(5260, 52), 5.0);
  EXPECT_EQ(host_telemetry::wifi_band_ghz(5955, 1), 6.0);  // 6 GHz channel 1: the frequency decides
  EXPECT_EQ(host_telemetry::wifi_band_ghz(0, 52), 5.0);
  EXPECT_EQ(host_telemetry::wifi_band_ghz(0, 11), 2.4);
  EXPECT_FALSE(host_telemetry::wifi_band_ghz(0, 0));
  EXPECT_EQ(host_telemetry::wifi_phy_name(7), "n");
  EXPECT_EQ(host_telemetry::wifi_phy_name(8), "ac");
  EXPECT_EQ(host_telemetry::wifi_phy_name(10), "ax");
  EXPECT_EQ(host_telemetry::wifi_phy_name(11), "be");
  EXPECT_EQ(host_telemetry::wifi_phy_name(99), "phy99");
}

TEST(HostTelemetryTest, PowerNames) {
  EXPECT_EQ(host_telemetry::power_plan_name("381b4222-f694-41f0-9685-ff5bb260df2e"), "balanced");
  EXPECT_EQ(host_telemetry::power_plan_name("8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c"), "high_performance");
  EXPECT_EQ(host_telemetry::power_plan_name("12345678-0000-0000-0000-000000000000"), "custom:12345678-0000-0000-0000-000000000000");
  EXPECT_EQ(host_telemetry::power_mode_name("ded574b5-45a0-4f42-8737-46345c09c238"), "best_performance");
  EXPECT_EQ(host_telemetry::power_mode_name("00000000-0000-0000-0000-000000000000"), "balanced");
  EXPECT_EQ(host_telemetry::power_mode_name("961cc777-2547-4f9d-8174-7d86181b8a7a"), "best_power_efficiency");
}

TEST(HostTelemetryTest, NormalizesClientAddress) {
  EXPECT_EQ(host_telemetry::normalize_client_address("192.168.0.20"), "192.168.0.20");
  EXPECT_EQ(host_telemetry::normalize_client_address("::ffff:192.168.0.20"), "192.168.0.20");
  EXPECT_EQ(host_telemetry::normalize_client_address("::FFFF:10.0.0.2"), "10.0.0.2");
  EXPECT_EQ(host_telemetry::normalize_client_address("fe80::1%12"), "fe80::1");
  EXPECT_EQ(host_telemetry::normalize_client_address("[2001:db8::5]"), "2001:db8::5");
}

TEST(HostTelemetryTest, IdTrackerNumbersInOrder) {
  host_telemetry::id_tracker_t ids;
  EXPECT_EQ(ids.id_for("aa"), 1);
  EXPECT_EQ(ids.id_for("bb"), 2);
  EXPECT_EQ(ids.id_for("aa"), 1);
  EXPECT_EQ(ids.id_for("cc"), 3);
}

TEST(HostTelemetryTest, ChangeEvents) {
  host_telemetry::sample_t a;
  a.wifi_ap = 1;
  a.wifi_channel = 52;
  a.wifi_rssi_dbm = -50;
  a.gpu_throttle_mask = 0x1;
  a.power_source = "ac";
  a.power_mode = "best_performance";
  a.cpu_perf_limit_pct = 100;
  a.net_if_type = "wifi";

  EXPECT_TRUE(host_telemetry::change_events(a, a).empty());

  auto b = a;
  b.wifi_ap = 2;
  b.wifi_channel = 36;
  auto events = host_telemetry::change_events(a, b);
  ASSERT_EQ(events.size(), 1u);  // a roam is not also reported as a channel change
  EXPECT_EQ(events[0].first, "wifi_roam");
  EXPECT_NE(events[0].second.find("\"from_ap\":1"), std::string::npos);
  EXPECT_NE(events[0].second.find("\"to_ap\":2"), std::string::npos);

  b = a;
  b.wifi_channel = 36;
  EXPECT_TRUE(has_event(host_telemetry::change_events(a, b), "wifi_channel_change"));

  b = a;
  b.gpu_throttle_mask = 0x4;
  b.gpu_throttle = "sw_power_cap";
  events = host_telemetry::change_events(a, b);
  ASSERT_TRUE(has_event(events, "gpu_throttle"));
  EXPECT_TRUE(host_telemetry::change_events(b, b).empty());  // still throttling for the same reason: no repeat
  EXPECT_TRUE(has_event(host_telemetry::change_events(b, a), "gpu_throttle_end"));

  b = a;
  b.power_source = "battery";
  b.power_mode = "balanced";
  events = host_telemetry::change_events(a, b);
  EXPECT_EQ(events.size(), 2u);
  EXPECT_TRUE(has_event(events, "power_change"));

  b = a;
  b.cpu_perf_limit_pct = 60;
  EXPECT_TRUE(has_event(host_telemetry::change_events(a, b), "cpu_limited"));
  EXPECT_TRUE(has_event(host_telemetry::change_events(b, a), "cpu_limited_end"));

  b = a;
  b.net_if_type = "ethernet";
  EXPECT_TRUE(has_event(host_telemetry::change_events(a, b), "net_adapter_change"));

  b = a;
  b.wifi_ap.reset();  // a sample that could not read the AP is not a roam
  EXPECT_TRUE(host_telemetry::change_events(a, b).empty());
}

TEST(HostTelemetryTest, SummaryMentionsTheMainNumbers) {
  EXPECT_EQ(host_telemetry::summarize({}), "");

  std::vector<host_telemetry::sample_t> samples(4);
  for (int i = 0; i < 4; ++i) {
    auto &s = samples[i];
    s.gpu_util_pct = 80 + i;
    s.gpu_enc_util_pct = 40;
    s.gpu_temp_c = 70 + i;
    s.gpu_power_w = 55;
    s.gpu_power_limit_w = 60;
    s.gpu_throttle_mask = i >= 2 ? 0x4 : 0x0;
    s.gpu_throttle = i >= 2 ? "sw_power_cap" : "none";
    s.cpu_util_pct = 30;
    s.cpu_core_max_pct = 90;
    s.mem_load_pct = 70;
    s.net_if_type = "wifi";
    s.net_tx_mbps = 20;
    s.wifi_rssi_dbm = -50 - i;
    s.wifi_channel = 52;
    s.wifi_band_ghz = 5;
    s.wifi_phy = "ax";
    s.wifi_ap = i == 3 ? 2 : 1;
    s.power_source = "ac";
    s.power_mode = "best_performance";
    s.sample_cost_ms = 3;
  }
  const auto text = host_telemetry::summarize(samples);
  EXPECT_NE(text.find("GPU 82% (max 83%)"), std::string::npos) << text;
  EXPECT_NE(text.find("NVENC 40%"), std::string::npos) << text;
  EXPECT_NE(text.find("73 C max"), std::string::npos) << text;
  EXPECT_NE(text.find("limited in 2 of 4 samples (sw_power_cap)"), std::string::npos) << text;
  EXPECT_NE(text.find("CPU 30%"), std::string::npos) << text;
  EXPECT_NE(text.find("RAM 70%"), std::string::npos) << text;
  EXPECT_NE(text.find("Wi-Fi -52 dBm (min -53)"), std::string::npos) << text;
  EXPECT_NE(text.find("ch 52 5.0 GHz 802.11ax"), std::string::npos) << text;
  EXPECT_NE(text.find("roams 1"), std::string::npos) << text;
  EXPECT_NE(text.find("Power ac best_performance"), std::string::npos) << text;
}

TEST(HostTelemetryTest, StaticInfoIsJson) {
  host_telemetry::static_info_t info {{"schema", "1"}, {"gpu_name", "\"RTX\""}, {"missing", ""}};
  EXPECT_EQ(host_telemetry::format_static_info(info), "{\n  \"schema\": 1,\n  \"gpu_name\": \"RTX\",\n  \"missing\": null\n}\n");
}

TEST(HostTelemetryTest, SamplerWritesFilesAndEvents) {
  const auto base = fresh_dir("sampler");
  latency_log::session_info_t info;
  info.width = 1920;
  info.height = 1080;
  info.framerate = 60;
  info.codec = "hevc";
  ASSERT_TRUE(latency_log::start_session(base, info, 5));
  const auto dir = latency_log::session_dir();
  ASSERT_FALSE(dir.empty());

  std::atomic<int> samples {0};
  host_telemetry::options_t options;
  options.dir = dir;
  options.session_id = latency_log::session_id();
  options.interval = 100ms;
  ASSERT_TRUE(host_telemetry::start(options, [&samples](const host_telemetry::options_t &) {
    return std::make_unique<fake_probe_t>(&samples);
  }));
  EXPECT_FALSE(host_telemetry::start(options));  // only one at a time
  EXPECT_TRUE(host_telemetry::active());

  for (int i = 0; i < 100 && samples.load() < 4; ++i) {
    std::this_thread::sleep_for(20ms);
  }
  host_telemetry::stop();
  EXPECT_FALSE(host_telemetry::active());
  latency_log::end_session();
  ASSERT_GE(samples.load(), 4);

  const auto lines = read_lines(dir / "host_system.csv");
  ASSERT_GE(lines.size(), 5u);  // header + at least 4 samples (the last one is taken at stop)
  EXPECT_EQ(lines[0], host_telemetry::csv_header());
  EXPECT_EQ(cell_of(lines[0], lines[1], "interval_ms"), "");  // nothing before the first sample
  EXPECT_NE(cell_of(lines[0], lines[2], "interval_ms"), "");
  EXPECT_EQ(cell_of(lines[0], lines[1], "cpu_cores_pct"), "10;20;30");
  EXPECT_EQ(cell_of(lines[0], lines[3], "wifi_ap"), "2");

  const auto json = read_text(dir / "host_system.json");
  EXPECT_NE(json.find("\"gpu_name\": \"Fake GPU\""), std::string::npos) << json;
  EXPECT_NE(json.find("\"interval_ms\": 100"), std::string::npos) << json;

  const auto events = read_text(dir / "host_events.jsonl");
  EXPECT_NE(events.find("\"type\":\"host_telemetry\""), std::string::npos) << events;
  EXPECT_NE(events.find("\"type\":\"wifi_roam\""), std::string::npos) << events;
  EXPECT_NE(events.find("\"type\":\"gpu_throttle\""), std::string::npos) << events;
  std::filesystem::remove_all(base);
}

TEST(HostTelemetryTest, MissingProbeDoesNotBlock) {
  const auto dir = fresh_dir("noprobe");
  host_telemetry::options_t options;
  options.dir = dir;
  options.interval = 100ms;
  ASSERT_TRUE(host_telemetry::start(options, [](const host_telemetry::options_t &) {
    return std::unique_ptr<host_telemetry::probe_t> {};
  }));
  const auto started = std::chrono::steady_clock::now();
  host_telemetry::stop();
  EXPECT_LT(std::chrono::steady_clock::now() - started, 2s);
  EXPECT_FALSE(std::filesystem::exists(dir / "host_system.csv"));
  std::filesystem::remove_all(dir);
}
