/**
 * @file tests/unit/test_latency_log.cpp
 * @brief Tests for the Sunshine01 latency log and the QPC conversion fix.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

// local includes
#include <src/latency_log.h>
#include <src/qpc_math.h>

using namespace std::chrono_literals;

namespace {
  std::vector<std::string> split_csv(const std::string &line) {
    std::vector<std::string> cells;
    std::string cell;
    for (char c : line) {
      if (c == ',') {
        cells.push_back(cell);
        cell.clear();
      } else {
        cell += c;
      }
    }
    cells.push_back(cell);
    return cells;
  }

  std::filesystem::path fresh_dir(const std::string &name) {
    auto dir = std::filesystem::temp_directory_path() / ("sunshine01_" + name);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
  }
}  // namespace

TEST(QpcMathTest, ConvertsTicksToNanosecondsWithTenMegahertzCounter) {
  // 20000 ticks at 10 MHz = 2 ms. The old formula returned 200 ns.
  EXPECT_EQ(qpc_math::ticks_to_duration(120000, 100000, 10'000'000), std::chrono::nanoseconds {2'000'000});
}

TEST(QpcMathTest, HandlesOddFrequenciesAndLongDeltas) {
  // 3 s plus 1 tick at 3,579,545 Hz (old ACPI PM timer frequency).
  const std::int64_t freq = 3'579'545;
  const auto d = qpc_math::ticks_to_duration(3 * freq + 1, 0, freq);
  EXPECT_EQ(d.count(), 3'000'000'000LL + 279LL);  // 1e9 / 3579545 = 279.36 ns, truncated

  // One day at 10 MHz must not overflow.
  const std::int64_t day = 86'400LL * 10'000'000LL;
  EXPECT_EQ(qpc_math::ticks_to_duration(day, 0, 10'000'000), std::chrono::nanoseconds {86'400'000'000'000LL});
}

TEST(QpcMathTest, NegativeDeltaAndBadFrequency) {
  EXPECT_EQ(qpc_math::ticks_to_duration(100000, 120000, 10'000'000), std::chrono::nanoseconds {-2'000'000});
  EXPECT_EQ(qpc_math::ticks_to_duration(5, 0, 0), std::chrono::nanoseconds {0});
}

TEST(LatencyLogTest, FormatsFrameRowWithStageDurations) {
  const auto t0 = latency_log::clock::now();
  latency_log::frame_row_t row;
  row.frame = 42;
  row.type = 'I';
  row.bytes = 12345;
  row.data_packets = 10;
  row.total_packets = 12;
  row.fec_percentage = 20;
  row.fec_blocks = 1;
  row.latency_field_100us = 57;
  row.present = t0 + 1000us;
  row.capture = t0 + 3000us;
  row.dequeue = t0 + 3500us;
  row.convert_end = t0 + 4000us;
  row.encode_start = t0 + 4100us;
  row.encode_end = t0 + 6100us;
  row.send_start = t0 + 6300us;
  row.send_end = t0 + 7300us;

  const auto header = split_csv(latency_log::csv_header());
  const auto cells = split_csv(latency_log::format_frame_row(row, t0));
  ASSERT_EQ(header.size(), cells.size());

  auto cell = [&](const std::string &name) {
    for (std::size_t i = 0; i < header.size(); ++i) {
      if (header[i] == name) {
        return cells[i];
      }
    }
    return std::string {"<missing>"};
  };
  EXPECT_EQ(cell("frame"), "42");
  EXPECT_EQ(cell("type"), "I");
  EXPECT_EQ(cell("host_latency_field_ms"), "5.7");
  EXPECT_EQ(cell("t_present_us"), "1000");
  EXPECT_EQ(cell("t_send_end_us"), "7300");
  EXPECT_EQ(cell("present_to_capture_ms"), "2.000");
  EXPECT_EQ(cell("encode_ms"), "2.000");
  EXPECT_EQ(cell("send_ms"), "1.000");
  EXPECT_EQ(cell("present_to_send_end_ms"), "6.300");
  EXPECT_EQ(cell("capture_to_send_end_ms"), "4.300");
}

TEST(LatencyLogTest, MissingStagesStayEmpty) {
  const auto t0 = latency_log::clock::now();
  latency_log::frame_row_t row;
  row.frame = 1;
  row.capture = t0;
  row.send_end = t0 + 2ms;
  const auto header = split_csv(latency_log::csv_header());
  const auto cells = split_csv(latency_log::format_frame_row(row, t0));
  ASSERT_EQ(header.size(), cells.size());
  EXPECT_EQ(cells[8], "");  // t_present_us
  EXPECT_EQ(cells.back(), "2.000");  // capture_to_send_end_ms
}

TEST(LatencyLogTest, EscapesJsonAndFormatsEvents) {
  EXPECT_EQ(latency_log::json_escape("a\"b\\c\n"), "a\\\"b\\\\c\\n");
  EXPECT_EQ(latency_log::format_event(15, "idr_request", ""), "{\"t_us\":15,\"type\":\"idr_request\"}");
  EXPECT_EQ(latency_log::format_event(-3, "rfi_request", "\"first\":1"), "{\"t_us\":-3,\"type\":\"rfi_request\",\"first\":1}");
}

TEST(LatencyLogTest, PercentileUsesNearestRank) {
  std::vector<double> values {5, 1, 4, 2, 3};
  EXPECT_DOUBLE_EQ(latency_log::percentile(values, 50), 3);
  EXPECT_DOUBLE_EQ(latency_log::percentile(values, 100), 5);
  EXPECT_DOUBLE_EQ(latency_log::percentile(values, 0), 1);
  std::vector<double> empty;
  EXPECT_DOUBLE_EQ(latency_log::percentile(empty, 95), 0);
}

TEST(LatencyLogTest, SummaryIgnoresImpossibleValues) {
  const auto t0 = latency_log::clock::now();
  std::vector<latency_log::frame_row_t> rows(3);
  for (int i = 0; i < 3; ++i) {
    rows[i].capture = t0;
    rows[i].send_end = t0 + std::chrono::milliseconds(i + 1);
  }
  rows[2].present = t0 - 5s;  // stale present on a static screen: must not count
  const auto summary = latency_log::summarize(rows);
  EXPECT_NE(summary.find("total"), std::string::npos);
  EXPECT_EQ(summary.find("present->capture"), std::string::npos);
}

TEST(LatencyLogTest, DescribesInputPackets) {
  // Gamepad packet (MULTI_CONTROLLER_MAGIC_GEN5, 34 bytes): buttonFlags at offset 16, tailA (0x009C) at 28, buttonFlags2 at 30.
  std::vector<std::uint8_t> pad(34, 0);
  pad[4] = 0x0C;
  pad[16] = 0x00;
  pad[17] = 0x10;  // A button = 0x1000
  pad[28] = 0x9C;  // tailA must not leak into the code
  pad[30] = 0x01;
  const auto info = latency_log::describe_input(pad.data(), pad.size());
  EXPECT_STREQ(info.kind, "pad");
  EXPECT_EQ(info.code, 0x00011000u);
  EXPECT_EQ(info.hash, latency_log::fnv1a(pad.data(), pad.size()));

  std::vector<std::uint8_t> key(14, 0);
  key[4] = 0x03;
  key[9] = 0x41;
  const auto key_info = latency_log::describe_input(key.data(), key.size());
  EXPECT_STREQ(key_info.kind, "key_down");
  EXPECT_EQ(key_info.code, 0x41u);

  EXPECT_STREQ(latency_log::describe_input(key.data(), 4).kind, "other");
  // FNV-1a reference value for "a".
  const std::uint8_t a = 'a';
  EXPECT_EQ(latency_log::fnv1a(&a, 1), 0xe40c292cu);
}

TEST(LatencyLogTest, PrunesOldestSessionFolders) {
  const auto dir = fresh_dir("prune");
  for (const char *name : {"20261201-100000_a", "20261202-100000_b", "20261203-100000_c", "20261204-100000_d"}) {
    std::filesystem::create_directories(dir / name);
  }
  EXPECT_EQ(latency_log::prune_sessions(dir, 2), 2);
  EXPECT_FALSE(std::filesystem::exists(dir / "20261201-100000_a"));
  EXPECT_FALSE(std::filesystem::exists(dir / "20261202-100000_b"));
  EXPECT_TRUE(std::filesystem::exists(dir / "20261204-100000_d"));
  EXPECT_EQ(latency_log::prune_sessions(dir, 2), 0);
  std::filesystem::remove_all(dir);
}

TEST(LatencyLogTest, SessionWritesFilesAndSummary) {
  const auto dir = fresh_dir("session");
  std::vector<std::string> messages;
  latency_log::set_log_sink([&messages](latency_log::level_e, const std::string &message) {
    messages.push_back(message);
  });

  latency_log::session_info_t info;
  info.width = 1920;
  info.height = 1080;
  info.framerate = 60;
  info.codec = "hevc";
  ASSERT_TRUE(latency_log::start_session(dir, info, 5));
  EXPECT_TRUE(latency_log::active());
  EXPECT_EQ(latency_log::session_id().size(), 8u);
  EXPECT_FALSE(latency_log::start_session(dir, info, 5));  // only one at a time

  const auto now = latency_log::clock::now();
  for (int i = 0; i < 5; ++i) {
    latency_log::frame_row_t row;
    row.frame = i;
    row.capture = now;
    row.send_end = now + 3ms;
    latency_log::record_frame(row);
  }
  std::vector<std::uint8_t> key(14, 0);
  key[4] = 0x03;
  latency_log::record_input_received(key.data(), key.size());
  latency_log::record_event("idr_request");
  latency_log::end_session();
  EXPECT_FALSE(latency_log::active());
  latency_log::set_log_sink({});

  std::filesystem::path folder;
  for (const auto &entry : std::filesystem::directory_iterator {dir / "latency_logs"}) {
    folder = entry.path();
  }
  ASSERT_FALSE(folder.empty());
  EXPECT_TRUE(std::filesystem::exists(folder / "session.json"));
  {
    // t0_qpc_us lets QPC-based tools (tools/latency/flash-test) join this clock; -1 off Windows.
    std::ifstream meta {folder / "session.json"};
    const std::string text {std::istreambuf_iterator<char>(meta), std::istreambuf_iterator<char>()};
    EXPECT_NE(text.find("\"t0_qpc_us\": "), std::string::npos);
  }

  std::ifstream frames {folder / "host_frames.csv"};
  std::string line;
  int frame_lines = 0;
  while (std::getline(frames, line)) {
    ++frame_lines;
  }
  EXPECT_EQ(frame_lines, 6);  // header + 5 frames

  std::ifstream events {folder / "host_events.jsonl"};
  std::string all;
  while (std::getline(events, line)) {
    all += line + "\n";
  }
  EXPECT_NE(all.find("\"type\":\"session_start\""), std::string::npos);
  EXPECT_NE(all.find("\"type\":\"input_recv\""), std::string::npos);
  EXPECT_NE(all.find("\"type\":\"idr_request\""), std::string::npos);
  EXPECT_NE(all.find("\"type\":\"session_end\""), std::string::npos);

  bool saw_summary = false;
  for (const auto &m : messages) {
    if (m.find("whole session") != std::string::npos && m.find("total p50 3.00") != std::string::npos) {
      saw_summary = true;
    }
  }
  EXPECT_TRUE(saw_summary);
  std::filesystem::remove_all(dir);
}
