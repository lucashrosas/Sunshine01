/**
 * @file src/latency_log.cpp
 * @brief Sunshine01 per-frame latency timeline and session event log.
 */
// local includes
#include "latency_log.h"

// standard includes
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>

#ifdef _WIN32
  // platform includes (only for QueryPerformanceCounter, see qpc_now_us)
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#endif

namespace latency_log {
  namespace {
    using namespace std::chrono_literals;

    /// Every this often the writer flushes files and writes the rolling summary to sunshine.log.
    constexpr auto FLUSH_INTERVAL = 250ms;
    constexpr auto SUMMARY_INTERVAL = 10s;

    const time_point process_start = clock::now();

    /**
     * @brief QueryPerformanceCounter in microseconds, or -1 where there is no QPC.
     *
     * Written into session.json as t0_qpc_us so programs that log QPC time (for example
     * tools/latency/flash-test) can be put on this session's clock without assuming how
     * steady_clock is implemented.
     */
    std::int64_t qpc_now_us() {
#ifdef _WIN32
      LARGE_INTEGER freq;
      LARGE_INTEGER now;
      if (!QueryPerformanceFrequency(&freq) || !QueryPerformanceCounter(&now) || freq.QuadPart <= 0) {
        return -1;
      }
      return (now.QuadPart / freq.QuadPart) * 1000000 + ((now.QuadPart % freq.QuadPart) * 1000000) / freq.QuadPart;
#else
      return -1;
#endif
    }

    struct state_t {
      std::mutex mutex;
      std::condition_variable cv;
      bool running = false;
      bool stop_requested = false;
      std::string id;
      std::filesystem::path dir;
      time_point t0 {};
      std::deque<frame_row_t> pending_frames;
      std::deque<std::string> pending_events;
      std::thread writer;
      log_sink_t sink;
      // Totals for the closing summary (touched only by the writer thread).
      std::uint64_t frames_written = 0;
      std::uint64_t events_written = 0;
    };

    state_t &state() {
      static state_t s;
      return s;
    }

    std::atomic<bool> g_active {false};
    std::atomic<std::int64_t> g_t0_ns {0};

    void emit(level_e level, const std::string &message) {
      auto &s = state();
      log_sink_t sink;
      {
        std::lock_guard lg {s.mutex};
        sink = s.sink;
      }
      if (sink) {
        sink(level, message);
      }
    }

    std::string optional_us(const std::optional<time_point> &tp, time_point t0) {
      if (!tp) {
        return {};
      }
      return std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(*tp - t0).count());
    }

    std::optional<double> span_ms(const std::optional<time_point> &from, const std::optional<time_point> &to) {
      if (!from || !to) {
        return std::nullopt;
      }
      return std::chrono::duration<double, std::milli>(*to - *from).count();
    }

    std::string optional_ms(const std::optional<double> &ms) {
      if (!ms) {
        return {};
      }
      char buffer[32];
      std::snprintf(buffer, sizeof(buffer), "%.3f", *ms);
      return buffer;
    }

    std::string make_session_id() {
      std::random_device rd;
      std::mt19937_64 gen {rd()};
      std::uniform_int_distribution<std::uint32_t> dist;
      char buffer[16];
      std::snprintf(buffer, sizeof(buffer), "%08x", dist(gen));
      return buffer;
    }

    std::string local_timestamp(const char *format) {
      const std::time_t now = std::time(nullptr);
      std::tm tm_local {};
#ifdef _WIN32
      localtime_s(&tm_local, &now);
#else
      localtime_r(&now, &tm_local);
#endif
      char buffer[64];
      std::strftime(buffer, sizeof(buffer), format, &tm_local);
      return buffer;
    }

    void writer_loop() {
      auto &s = state();
      std::ofstream frames_file {s.dir / "host_frames.csv", std::ios::out | std::ios::trunc};
      std::ofstream events_file {s.dir / "host_events.jsonl", std::ios::out | std::ios::trunc};
      if (!frames_file || !events_file) {
        emit(level_e::error, "Latency log: could not open files in " + s.dir.string() + ", per-frame logging is off for this session");
      }
      frames_file << csv_header() << '\n';

      std::vector<frame_row_t> window;
      std::vector<frame_row_t> all_for_summary;
      auto next_summary = clock::now() + SUMMARY_INTERVAL;

      std::unique_lock lk {s.mutex};
      while (true) {
        s.cv.wait_for(lk, FLUSH_INTERVAL, [&s] {
          return s.stop_requested;
        });
        std::deque<frame_row_t> frames;
        std::deque<std::string> events;
        frames.swap(s.pending_frames);
        events.swap(s.pending_events);
        const bool stopping = s.stop_requested;
        const auto t0 = s.t0;
        lk.unlock();

        for (const auto &row : frames) {
          frames_file << format_frame_row(row, t0) << '\n';
          window.push_back(row);
        }
        for (const auto &line : events) {
          events_file << line << '\n';
        }
        s.frames_written += frames.size();
        s.events_written += events.size();
        frames_file.flush();
        events_file.flush();

        if (clock::now() >= next_summary || stopping) {
          if (!window.empty()) {
            emit(level_e::info, "Latency log [" + s.id + "] last " + std::to_string(window.size()) + " frames: " + summarize(window));
            // Keep a bounded sample for the closing summary.
            if (all_for_summary.size() < 200000) {
              all_for_summary.insert(all_for_summary.end(), window.begin(), window.end());
            }
            window.clear();
          }
          next_summary = clock::now() + SUMMARY_INTERVAL;
        }

        if (stopping) {
          if (!all_for_summary.empty()) {
            emit(level_e::info, "Latency log [" + s.id + "] whole session: " + summarize(all_for_summary));
          }
          emit(level_e::info, "Latency log [" + s.id + "] closed: " + std::to_string(s.frames_written) + " frames, " + std::to_string(s.events_written) + " events in " + s.dir.string());
          return;
        }
        lk.lock();
      }
    }
  }  // namespace

  void set_log_sink(log_sink_t sink) {
    auto &s = state();
    std::lock_guard lg {s.mutex};
    s.sink = std::move(sink);
  }

  bool start_session(const std::filesystem::path &base_dir, const session_info_t &info, int keep_sessions) {
    auto &s = state();
    {
      std::lock_guard lg {s.mutex};
      if (s.running) {
        // Only one recorded session at a time keeps the files easy to read.
        return false;
      }
    }

    const auto logs_dir = base_dir / "latency_logs";
    const auto id = make_session_id();
    const auto folder = logs_dir / (local_timestamp("%Y%m%d-%H%M%S") + "_" + id);
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    if (ec) {
      emit(level_e::error, "Latency log: could not create " + folder.string() + ": " + ec.message());
      return false;
    }

    const auto t0 = clock::now();
    const auto t0_qpc_us = qpc_now_us();
    {
      std::ofstream meta {folder / "session.json"};
      meta << "{\n"
           << "  \"schema\": " << SCHEMA_VERSION << ",\n"
           << "  \"side\": \"host\",\n"
           << "  \"session_id\": \"" << id << "\",\n"
           << "  \"started_local\": \"" << local_timestamp("%Y-%m-%dT%H:%M:%S") << "\",\n"
           << "  \"clock\": \"steady_clock microseconds since t0\",\n"
           << "  \"t0_since_process_start_us\": " << std::chrono::duration_cast<std::chrono::microseconds>(t0 - process_start).count() << ",\n"
           << "  \"t0_qpc_us\": " << t0_qpc_us << ",\n"
           << "  \"client_address\": \"" << json_escape(info.client_address) << "\",\n"
           << "  \"width\": " << info.width << ",\n"
           << "  \"height\": " << info.height << ",\n"
           << "  \"framerate\": " << info.framerate << ",\n"
           << "  \"bitrate_kbps\": " << info.bitrate_kbps << ",\n"
           << "  \"codec\": \"" << json_escape(info.codec) << "\",\n"
           << "  \"packet_size\": " << info.packet_size << ",\n"
           << "  \"fec_percentage\": " << info.fec_percentage << ",\n"
           << "  \"slices_per_frame\": " << info.slices_per_frame << ",\n"
           << "  \"adaptive_bitrate\": \"" << json_escape(info.adaptive_bitrate) << "\"\n"
           << "}\n";
    }

    {
      std::lock_guard lg {s.mutex};
      s.id = id;
      s.dir = folder;
      s.t0 = t0;
      s.stop_requested = false;
      s.running = true;
      s.frames_written = 0;
      s.events_written = 0;
      s.pending_frames.clear();
      s.pending_events.clear();
    }
    g_t0_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t0.time_since_epoch()).count();
    g_active = true;
    s.writer = std::thread {writer_loop};

    const int removed = prune_sessions(logs_dir, keep_sessions);
    emit(level_e::info, "Latency log [" + id + "] recording " + std::to_string(info.width) + "x" + std::to_string(info.height) + "@" + std::to_string(info.framerate) + " " + info.codec + " to " + folder.string() + (removed ? " (removed " + std::to_string(removed) + " old session folders)" : ""));
    record_event("session_start", "\"width\":" + std::to_string(info.width) + ",\"height\":" + std::to_string(info.height) + ",\"framerate\":" + std::to_string(info.framerate) + ",\"bitrate_kbps\":" + std::to_string(info.bitrate_kbps) + ",\"codec\":\"" + json_escape(info.codec) + "\",\"packet_size\":" + std::to_string(info.packet_size) + ",\"fec_percentage\":" + std::to_string(info.fec_percentage));
    return true;
  }

  void end_session() {
    auto &s = state();
    {
      std::lock_guard lg {s.mutex};
      if (!s.running) {
        return;
      }
    }
    record_event("session_end");
    g_active = false;
    {
      std::lock_guard lg {s.mutex};
      s.stop_requested = true;
    }
    s.cv.notify_all();
    if (s.writer.joinable()) {
      s.writer.join();
    }
    std::lock_guard lg {s.mutex};
    s.running = false;
    s.id.clear();
  }

  bool active() {
    return g_active.load(std::memory_order_relaxed);
  }

  std::string session_id() {
    auto &s = state();
    std::lock_guard lg {s.mutex};
    return s.running ? s.id : std::string {};
  }

  std::filesystem::path session_dir() {
    auto &s = state();
    std::lock_guard lg {s.mutex};
    return s.running ? s.dir : std::filesystem::path {};
  }

  void log_message(level_e level, const std::string &message) {
    emit(level, message);
  }

  std::int64_t to_session_us(time_point tp) {
    const auto t0 = g_active ? time_point {std::chrono::nanoseconds {g_t0_ns.load()}} : process_start;
    return std::chrono::duration_cast<std::chrono::microseconds>(tp - t0).count();
  }

  void record_frame(const frame_row_t &row) {
    if (!active()) {
      return;
    }
    auto &s = state();
    std::lock_guard lg {s.mutex};
    if (s.running && !s.stop_requested) {
      s.pending_frames.push_back(row);
    }
  }

  void record_event(std::string_view type, const std::string &fields_json) {
    if (!active()) {
      return;
    }
    auto line = format_event(to_session_us(clock::now()), type, fields_json);
    auto &s = state();
    std::lock_guard lg {s.mutex};
    if (s.running && !s.stop_requested) {
      s.pending_events.push_back(std::move(line));
    }
  }

  std::uint32_t fnv1a(const std::uint8_t *data, std::size_t size) {
    std::uint32_t hash = 2166136261u;
    for (std::size_t i = 0; i < size; ++i) {
      hash ^= data[i];
      hash *= 16777619u;
    }
    return hash;
  }

  input_info_t describe_input(const std::uint8_t *data, std::size_t size) {
    input_info_t info;
    if (!data || size < 8) {
      return info;
    }
    auto le16 = [&](std::size_t offset) -> std::uint32_t {
      return offset + 1 < size ? (std::uint32_t) data[offset] | ((std::uint32_t) data[offset + 1] << 8) : 0;
    };
    info.magic = (std::uint32_t) data[4] | ((std::uint32_t) data[5] << 8) | ((std::uint32_t) data[6] << 16) | ((std::uint32_t) data[7] << 24);
    info.hash = fnv1a(data, size);
    // Offsets follow moonlight-common-c Input.h (packed structs, 8-byte header).
    switch (info.magic) {
      case 0x00000003:
        info.kind = "key_down";
        info.code = le16(9);
        break;
      case 0x00000004:
        info.kind = "key_up";
        info.code = le16(9);
        break;
      case 0x00000008:
        info.kind = "mouse_down";
        info.code = size > 8 ? data[8] : 0;
        break;
      case 0x00000009:
        info.kind = "mouse_up";
        info.code = size > 8 ? data[8] : 0;
        break;
      case 0x00000005:
      case 0x00000007:
        info.kind = "mouse_move";
        break;
      case 0x0000000A:
      case 0x55000001:
        info.kind = "scroll";
        break;
      case 0x0000000C:
        info.kind = "pad";
        // buttonFlags at 16, buttonFlags2 at 30 (28 is tailA, a constant 0x009C).
        info.code = le16(16) | (le16(30) << 16);
        break;
      case 0x55000002:
        info.kind = "touch";
        info.code = size > 8 ? data[8] : 0;
        break;
      default:
        break;
    }
    return info;
  }

  void record_input_received(const std::uint8_t *data, std::size_t size) {
    if (!active()) {
      return;
    }
    const auto info = describe_input(data, size);
    char fields[160];
    std::snprintf(fields, sizeof(fields), "\"kind\":\"%s\",\"hash\":\"%08x\",\"code\":%u,\"magic\":\"%08x\"", info.kind, info.hash, info.code, info.magic);
    record_event("input_recv", fields);
  }

  void record_input_injected(const input_info_t &info, int batched) {
    if (!active()) {
      return;
    }
    char fields[160];
    std::snprintf(fields, sizeof(fields), "\"kind\":\"%s\",\"hash\":\"%08x\",\"code\":%u,\"batched\":%d", info.kind, info.hash, info.code, batched);
    record_event("input_inject", fields);
  }

  std::string csv_header() {
    return "frame,type,bytes,data_packets,total_packets,fec_pct,fec_blocks,host_latency_field_ms,"
           "t_present_us,t_capture_us,t_dequeue_us,t_convert_end_us,t_encode_start_us,t_encode_end_us,t_send_start_us,t_send_end_us,"
           "present_to_capture_ms,capture_to_dequeue_ms,convert_ms,convert_to_encode_ms,encode_ms,encode_to_send_ms,send_ms,"
           "present_to_send_end_ms,capture_to_send_end_ms";
  }

  std::string format_frame_row(const frame_row_t &row, time_point t0) {
    std::ostringstream out;
    char latency[16];
    std::snprintf(latency, sizeof(latency), "%.1f", row.latency_field_100us / 10.0);
    out << row.frame << ',' << row.type << ',' << row.bytes << ',' << row.data_packets << ',' << row.total_packets << ','
        << row.fec_percentage << ',' << row.fec_blocks << ',' << latency << ','
        << optional_us(row.present, t0) << ',' << optional_us(row.capture, t0) << ',' << optional_us(row.dequeue, t0) << ','
        << optional_us(row.convert_end, t0) << ',' << optional_us(row.encode_start, t0) << ',' << optional_us(row.encode_end, t0) << ','
        << optional_us(row.send_start, t0) << ',' << optional_us(row.send_end, t0) << ','
        << optional_ms(span_ms(row.present, row.capture)) << ',' << optional_ms(span_ms(row.capture, row.dequeue)) << ','
        << optional_ms(span_ms(row.dequeue, row.convert_end)) << ',' << optional_ms(span_ms(row.convert_end, row.encode_start)) << ','
        << optional_ms(span_ms(row.encode_start, row.encode_end)) << ',' << optional_ms(span_ms(row.encode_end, row.send_start)) << ','
        << optional_ms(span_ms(row.send_start, row.send_end)) << ','
        << optional_ms(span_ms(row.present, row.send_end)) << ',' << optional_ms(span_ms(row.capture, row.send_end));
    return out.str();
  }

  std::string format_event(std::int64_t t_us, std::string_view type, const std::string &fields_json) {
    std::string line = "{\"t_us\":" + std::to_string(t_us) + ",\"type\":\"" + json_escape(type) + "\"";
    if (!fields_json.empty()) {
      line += ',';
      line += fields_json;
    }
    line += '}';
    return line;
  }

  std::string json_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
      switch (c) {
        case '"':
          out += "\\\"";
          break;
        case '\\':
          out += "\\\\";
          break;
        case '\n':
          out += "\\n";
          break;
        case '\r':
          out += "\\r";
          break;
        case '\t':
          out += "\\t";
          break;
        default:
          if (static_cast<unsigned char>(c) < 0x20) {
            char buffer[8];
            std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned char>(c));
            out += buffer;
          } else {
            out += c;
          }
      }
    }
    return out;
  }

  double percentile(std::vector<double> &values, double percentile) {
    if (values.empty()) {
      return 0.0;
    }
    std::sort(values.begin(), values.end());
    const double clamped = std::clamp(percentile, 0.0, 100.0);
    auto rank = static_cast<std::size_t>(std::ceil(clamped / 100.0 * values.size()));
    rank = std::clamp<std::size_t>(rank, 1, values.size());
    return values[rank - 1];
  }

  int prune_sessions(const std::filesystem::path &logs_dir, int keep) {
    std::error_code ec;
    if (keep < 1 || !std::filesystem::is_directory(logs_dir, ec)) {
      return 0;
    }
    std::vector<std::filesystem::path> folders;
    for (const auto &entry : std::filesystem::directory_iterator {logs_dir, ec}) {
      if (entry.is_directory(ec)) {
        folders.push_back(entry.path());
      }
    }
    if (folders.size() <= static_cast<std::size_t>(keep)) {
      return 0;
    }
    // Folder names start with YYYYMMDD-HHMMSS, so name order is age order.
    std::sort(folders.begin(), folders.end());
    int removed = 0;
    for (std::size_t i = 0; i + keep < folders.size(); ++i) {
      if (std::filesystem::remove_all(folders[i], ec) > 0 && !ec) {
        ++removed;
      }
    }
    return removed;
  }

  std::string summarize(const std::vector<frame_row_t> &rows) {
    if (rows.empty()) {
      return {};
    }

    struct stage_t {
      const char *name;
      std::vector<double> values;
    };

    stage_t stages[] = {
      {"present->capture", {}},
      {"capture->encoder", {}},
      {"convert", {}},
      {"encode", {}},
      {"encode->send", {}},
      {"send", {}},
      {"total", {}},
    };
    for (const auto &row : rows) {
      const std::optional<double> spans[] = {
        span_ms(row.present, row.capture),
        span_ms(row.capture, row.dequeue),
        span_ms(row.dequeue, row.convert_end),
        span_ms(row.encode_start, row.encode_end),
        span_ms(row.encode_end, row.send_start),
        span_ms(row.send_start, row.send_end),
        row.present ? span_ms(row.present, row.send_end) : span_ms(row.capture, row.send_end),
      };
      for (std::size_t i = 0; i < std::size(spans); ++i) {
        // Ignore impossible values (clock glitches, stale present times on static screens).
        if (spans[i] && *spans[i] >= 0.0 && *spans[i] < 1000.0) {
          stages[i].values.push_back(*spans[i]);
        }
      }
    }
    std::ostringstream out;
    out << std::fixed << std::setprecision(2);
    bool first = true;
    for (auto &stage : stages) {
      if (stage.values.empty()) {
        continue;
      }
      if (!first) {
        out << " | ";
      }
      first = false;
      double max_value = *std::max_element(stage.values.begin(), stage.values.end());
      out << stage.name << " p50 " << percentile(stage.values, 50) << " p95 " << percentile(stage.values, 95) << " max " << max_value << " ms";
    }
    return out.str();
  }
}  // namespace latency_log
