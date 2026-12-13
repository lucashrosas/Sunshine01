/**
 * @file src/latency_log.h
 * @brief Sunshine01 per-frame latency timeline and session event log.
 *
 * When enabled (config key `latency_log`), every streaming session gets its own folder next to
 * sunshine.log, under `latency_logs/<YYYYMMDD-HHMMSS>_<session id>/`, with:
 *  - `session.json`      what was negotiated (resolution, fps, codec, bitrate, packet size, FEC) and the clock base;
 *  - `host_frames.csv`   one row per encoded frame with the time of every stage on the host;
 *  - `host_events.jsonl` one JSON object per line for IDR/RFI requests, client loss reports,
 *                        bitrate and FEC changes, encoder problems and clock-sync exchanges.
 *
 * All times are microseconds since the session's t0 (a steady_clock reading taken when the log
 * session starts), so they never jump with wall-clock changes. Moonlight01 writes the same kind of
 * files on the phone and the clock-sync exchange (control message 0x5510) lets
 * tools/latency/join_logs.py put both sides on one time line, joined by the frame number.
 *
 * Writing happens on a background thread; the streaming threads only append to a queue.
 * This file does not depend on Boost so the core can be unit tested anywhere.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace latency_log {
  using clock = std::chrono::steady_clock;
  using time_point = clock::time_point;

  /// Schema version written in session.json and in the first line of every file.
  constexpr int SCHEMA_VERSION = 1;

  /// Control message type of the Sunshine01 clock-sync request/reply (Sunshine protocol extension range).
  constexpr std::uint16_t TIME_SYNC_TYPE = 0x5510;
  /// "S01T" in little endian; guards against foreign messages reusing the type.
  constexpr std::uint32_t TIME_SYNC_MAGIC = 0x54313053;

#pragma pack(push, 1)

  /// Client -> host payload (after the control header).
  struct time_sync_request_t {
    std::uint32_t magic;  ///< TIME_SYNC_MAGIC.
    std::uint32_t sequence;  ///< Client sequence number.
    std::uint64_t client_send_us;  ///< t1: client clock when sent.
  };

  /// Host -> client payload (after the control header).
  struct time_sync_reply_t {
    std::uint32_t magic;  ///< TIME_SYNC_MAGIC.
    std::uint32_t sequence;  ///< Echo of the request sequence.
    std::uint64_t client_send_us;  ///< Echo of t1.
    std::int64_t host_receive_us;  ///< t2: host session clock when the request was handled.
    std::int64_t host_send_us;  ///< t3: host session clock right before the reply was sent.
    char session_id[16];  ///< Host log session id (ASCII, zero padded), empty when logging is off.
  };

#pragma pack(pop)

  /// Session facts written to session.json.
  struct session_info_t {
    std::string client_address;  ///< Client IP (kept only on the host disk).
    int width = 0;  ///< Stream width.
    int height = 0;  ///< Stream height.
    int framerate = 0;  ///< Requested frames per second.
    int bitrate_kbps = 0;  ///< Requested bitrate.
    std::string codec;  ///< h264, hevc or av1.
    int packet_size = 0;  ///< Video packet size negotiated with the client.
    int fec_percentage = 0;  ///< Configured FEC percentage.
    int slices_per_frame = 0;  ///< Slices per frame requested by the client.
    std::string adaptive_bitrate;  ///< Sunshine01 adaptive bitrate mode.
  };

  /// One encoded frame and the time of each host stage. Missing stages stay empty.
  struct frame_row_t {
    std::int64_t frame = 0;  ///< Frame number, the same number Moonlight sees.
    char type = 'P';  ///< 'I' IDR, 'R' first frame after reference invalidation, 'P' normal.
    std::uint64_t bytes = 0;  ///< Encoded payload size.
    std::uint32_t data_packets = 0;  ///< Video data packets sent.
    std::uint32_t total_packets = 0;  ///< Data plus FEC packets sent.
    int fec_percentage = 0;  ///< FEC percentage actually used for this frame.
    int fec_blocks = 0;  ///< FEC blocks used.
    std::uint16_t latency_field_100us = 0;  ///< Value sent to Moonlight as host processing latency (0.1 ms units).
    std::optional<time_point> present;  ///< Windows presented the frame (DXGI/WGC QPC value).
    std::optional<time_point> capture;  ///< Sunshine acquired the frame.
    std::optional<time_point> dequeue;  ///< Encoder thread picked the frame up.
    std::optional<time_point> convert_end;  ///< Color conversion to the encoder format finished.
    std::optional<time_point> encode_start;  ///< Frame submitted to NVENC.
    std::optional<time_point> encode_end;  ///< Bitstream locked and ready.
    std::optional<time_point> send_start;  ///< Packetization started on the broadcast thread.
    std::optional<time_point> send_end;  ///< Last packet of the frame handed to the OS.
  };

  /// Severity for the log sink (mirrors Sunshine levels used here).
  enum class level_e {
    debug,
    info,
    warning,
    error,
  };

  /// Callback used to write human-readable lines into sunshine.log.
  using log_sink_t = std::function<void(level_e, const std::string &)>;

  /**
   * @brief Install the sink for human-readable messages (sunshine.log). Call once at startup.
   * @param sink Callback; may be empty.
   */
  void set_log_sink(log_sink_t sink);

  /**
   * @brief Start a log session. Does nothing (returns false) when disabled or one is already running.
   * @param base_dir Folder that receives `latency_logs/`.
   * @param info Session facts.
   * @param keep_sessions Number of newest session folders to keep (older ones are deleted).
   * @return True when the session is now recording.
   */
  bool start_session(const std::filesystem::path &base_dir, const session_info_t &info, int keep_sessions = 10);

  /**
   * @brief Stop the session, flush everything and write the final summary into sunshine.log.
   */
  void end_session();

  /// @return True while a session is recording.
  bool active();

  /// @return Current session id, empty when not recording.
  std::string session_id();

  /// @return Folder of the current session, empty when not recording.
  std::filesystem::path session_dir();

  /**
   * @brief Write a human-readable line through the installed sink (sunshine.log). Used by host_telemetry.
   * @param level Severity.
   * @param message Text.
   */
  void log_message(level_e level, const std::string &message);

  /**
   * @brief Session clock: microseconds since the session t0. Before any session, since process start.
   * @param tp Time point to convert.
   * @return Microseconds.
   */
  std::int64_t to_session_us(time_point tp);

  /**
   * @brief Queue one frame row. Cheap: copies the row into a queue.
   * @param row Frame timings.
   */
  void record_frame(const frame_row_t &row);

  /**
   * @brief Queue one event line.
   * @param type Event type, for example "idr_request".
   * @param fields_json Extra JSON members without braces, e.g. `"first":1,"last":3`; may be empty.
   */
  void record_event(std::string_view type, const std::string &fields_json = {});

  /// What the latency log keeps about one input packet.
  struct input_info_t {
    const char *kind = "other";  ///< key_down, key_up, mouse_down, mouse_up, mouse_move, scroll, pad, touch, other.
    std::uint32_t hash = 0;  ///< FNV-1a of the whole packet; Moonlight01 hashes the same bytes before sending, so the two sides match exactly.
    std::uint32_t code = 0;  ///< Key code, mouse button or gamepad button flags (buttonFlags | buttonFlags2 << 16).
    std::uint32_t magic = 0;  ///< Packet magic.
  };

  /**
   * @brief Describe an input packet (NV_INPUT_HEADER followed by its body) for the latency log.
   * @param data Packet bytes as received from Moonlight.
   * @param size Packet size.
   * @return Kind, hash and code.
   */
  input_info_t describe_input(const std::uint8_t *data, std::size_t size);

  /**
   * @brief Record that an input packet arrived from the client (control thread).
   * @param data Packet bytes.
   * @param size Packet size.
   */
  void record_input_received(const std::uint8_t *data, std::size_t size);

  /**
   * @brief Record that an input packet was handed to Windows (input task), after batching.
   * @param info describe_input() of the first packet of the batch, taken before batching.
   * @param batched Number of queued packets merged into this one.
   */
  void record_input_injected(const input_info_t &info, int batched);

  // ---- Pure helpers, exposed for unit tests ----

  /**
   * @brief 32-bit FNV-1a hash.
   * @param data Bytes.
   * @param size Byte count.
   * @return Hash.
   */
  std::uint32_t fnv1a(const std::uint8_t *data, std::size_t size);

  /// @return CSV header line (without newline).
  std::string csv_header();

  /**
   * @brief Format one frame as a CSV line (without newline).
   * @param row Frame timings.
   * @param t0 Session t0.
   * @return CSV line.
   */
  std::string format_frame_row(const frame_row_t &row, time_point t0);

  /**
   * @brief Format one event as a JSON line (without newline).
   * @param t_us Session microseconds.
   * @param type Event type.
   * @param fields_json Extra members, may be empty.
   * @return JSON object text.
   */
  std::string format_event(std::int64_t t_us, std::string_view type, const std::string &fields_json);

  /**
   * @brief Escape a string for use inside JSON quotes.
   * @param text Input.
   * @return Escaped text.
   */
  std::string json_escape(std::string_view text);

  /**
   * @brief Percentile of a sample set (nearest rank). Empty input yields 0.
   * @param values Samples, reordered in place.
   * @param percentile 0..100.
   * @return Value at that percentile.
   */
  double percentile(std::vector<double> &values, double percentile);

  /**
   * @brief Delete the oldest session folders so at most `keep` remain.
   * @param logs_dir The `latency_logs` folder.
   * @param keep How many to keep.
   * @return Number of folders removed.
   */
  int prune_sessions(const std::filesystem::path &logs_dir, int keep);

  /**
   * @brief Build the per-stage summary line for a set of frames (used every 10 s and at the end).
   * @param rows Frames in the window.
   * @return Human-readable summary, empty when there are no rows.
   */
  std::string summarize(const std::vector<frame_row_t> &rows);
}  // namespace latency_log
