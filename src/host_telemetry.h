/**
 * @file src/host_telemetry.h
 * @brief Sunshine01 host telemetry: the state of the streaming PC sampled during a session.
 *
 * While a latency log session is recording (see latency_log.h) and the config key `host_telemetry`
 * is on, a low-priority thread samples the host about once per second (`host_telemetry_interval`)
 * and writes, in the same session folder:
 *  - `host_system.json` fixed facts read once at the start (GPU, driver, CPU, RAM, network adapter, power plan);
 *  - `host_system.csv`  one row per sample with GPU, NVENC, CPU, memory, network, Wi-Fi and power state.
 * Changes worth seeing on the time line (Wi-Fi access point or channel change, GPU throttling,
 * power source or power mode change) also go to `host_events.jsonl`.
 *
 * `t_us` uses the latency log session clock, so rows line up with host_frames.csv and host_events.jsonl.
 * Rates and deltas (bytes per second, page faults per second, errors) cover the time since the previous row.
 *
 * Privacy: no SSID, BSSID, MAC address, IP address or serial number is written. Access points are
 * numbered 1, 2, ... in the order they are seen during the session; the mapping lives only in memory.
 *
 * The platform code that reads the counters is behind probe_t (Windows: src/platform/windows/host_telemetry.cpp).
 * Everything in this header is portable so it can be unit tested anywhere.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace host_telemetry {
  /// Schema version written in host_system.json.
  constexpr int SCHEMA_VERSION = 1;

  /// One sample of the host. Empty optionals and strings become empty CSV cells.
  struct sample_t {
    std::int64_t t_us = 0;  ///< Latency log session clock when the counters were read.
    std::optional<double> interval_ms;  ///< Time since the previous sample.
    std::optional<double> sample_cost_ms;  ///< How long reading all counters took (overhead of this feature).

    // GPU (NVIDIA, through NVML)
    std::optional<double> gpu_util_pct;  ///< 3D/compute engine busy.
    std::optional<double> gpu_mem_util_pct;  ///< Memory controller busy.
    std::optional<double> gpu_enc_util_pct;  ///< NVENC busy.
    std::optional<double> gpu_dec_util_pct;  ///< NVDEC busy.
    std::optional<double> gpu_clock_mhz;  ///< Graphics clock.
    std::optional<double> gpu_mem_clock_mhz;  ///< Memory clock.
    std::optional<double> gpu_video_clock_mhz;  ///< Video (NVENC/NVDEC) clock.
    std::optional<double> gpu_power_w;  ///< Board power draw.
    std::optional<double> gpu_power_limit_w;  ///< Power limit in force right now (changes with Dynamic Boost).
    std::optional<double> gpu_temp_c;  ///< GPU core temperature.
    std::optional<double> gpu_pstate;  ///< Performance state, 0 (fastest) to 15.
    std::optional<double> gpu_mem_used_mb;  ///< Video memory in use.
    std::optional<double> gpu_throttle_mask;  ///< NVML clocks-event (throttle) reason bits.
    std::string gpu_throttle;  ///< Throttle reasons as text, "none" when the clocks are free.
    std::optional<double> nvenc_sessions;  ///< NVENC sessions open on the GPU.
    std::optional<double> nvenc_fps;  ///< Average encode rate reported by the driver.
    std::optional<double> nvenc_latency_us;  ///< Average encode latency reported by the driver.

    // CPU
    std::optional<double> cpu_util_pct;  ///< Busy time of all logical processors (like Task Manager's "Processes" CPU).
    std::optional<double> cpu_utility_pct;  ///< Frequency-scaled utility (Task Manager's "Performance" CPU), can pass 100.
    std::optional<double> cpu_core_max_pct;  ///< Busiest logical processor.
    std::string cpu_cores_pct;  ///< Busy % of every logical processor, separated by ';'.
    std::optional<double> cpu_freq_mhz;  ///< Effective average frequency (nominal x % Processor Performance).
    std::optional<double> cpu_perf_limit_pct;  ///< % Performance Limit: below 100 means the CPU is being held back (power or heat).
    std::optional<double> cpu_dpc_pct;  ///< Time in deferred procedure calls (drivers, Wi-Fi included).
    std::optional<double> cpu_interrupt_pct;  ///< Time in hardware interrupts.
    std::optional<double> cpu_temp_c;  ///< Hottest ACPI thermal zone (not the core sensor; may be empty).
    std::optional<double> sunshine_cpu_pct;  ///< Sunshine's own CPU use, as % of the whole CPU.

    // Memory
    std::optional<double> mem_load_pct;  ///< Physical memory in use.
    std::optional<double> mem_avail_mb;  ///< Physical memory available.
    std::optional<double> commit_used_mb;  ///< Committed memory.
    std::optional<double> commit_limit_mb;  ///< Commit limit (RAM + page file).
    std::optional<double> page_faults_per_s;  ///< All page faults (soft and hard).
    std::optional<double> hard_faults_per_s;  ///< Pages read from disk (hard faults); these cause stalls.
    std::optional<double> sunshine_ws_mb;  ///< Sunshine working set.
    std::optional<double> sunshine_private_mb;  ///< Sunshine private bytes.
    std::optional<double> sunshine_page_faults_per_s;  ///< Sunshine page faults.

    // Network adapter used to reach the client
    std::string net_if_type;  ///< wifi, ethernet or other.
    std::optional<double> net_link_rx_mbps;  ///< Receive link speed the adapter reports.
    std::optional<double> net_link_tx_mbps;  ///< Transmit link speed the adapter reports.
    std::optional<double> net_rx_mbps;  ///< Received traffic.
    std::optional<double> net_tx_mbps;  ///< Sent traffic (mostly the video stream).
    std::optional<double> net_rx_pps;  ///< Packets received per second.
    std::optional<double> net_tx_pps;  ///< Packets sent per second.
    std::optional<double> net_rx_errors;  ///< Receive errors since the previous sample.
    std::optional<double> net_tx_errors;  ///< Send errors since the previous sample.
    std::optional<double> net_rx_discards;  ///< Received packets dropped by the adapter since the previous sample.
    std::optional<double> net_tx_discards;  ///< Outgoing packets dropped by the adapter since the previous sample.
    std::optional<double> net_out_queue;  ///< Adapter output queue length (often 0 when the driver does not report it).
    std::optional<double> udp_in_errors;  ///< UDP datagrams the PC could not deliver (receive buffer full), since the previous sample.
    std::optional<double> udp_no_ports;  ///< UDP datagrams to a closed port, since the previous sample.

    // Wi-Fi (only when the client is reached through Wi-Fi)
    std::string wifi_state;  ///< connected, disconnected, associating, ...
    std::optional<double> wifi_signal_pct;  ///< Windows signal quality 0-100.
    std::optional<double> wifi_rssi_dbm;  ///< Received signal strength.
    std::optional<double> wifi_rx_rate_mbps;  ///< PHY receive rate.
    std::optional<double> wifi_tx_rate_mbps;  ///< PHY transmit rate.
    std::string wifi_phy;  ///< 802.11 generation: n, ac, ax, be, ...
    std::optional<double> wifi_channel;  ///< Channel number.
    std::optional<double> wifi_band_ghz;  ///< 2.4, 5 or 6.
    std::optional<double> wifi_freq_mhz;  ///< Center frequency of the access point's channel.
    std::optional<double> wifi_ap;  ///< Access point number in this session (1, 2, ...); changes on roaming.
    std::optional<double> wifi_streaming_mode;  ///< 1 when Windows' Wi-Fi media streaming (low latency) mode is on.
    std::optional<double> wifi_tx_frames;  ///< Frames sent since the previous sample (driver counters, may be unsupported).
    std::optional<double> wifi_tx_retries;  ///< Frames that needed a retry.
    std::optional<double> wifi_tx_failed;  ///< Frames that failed after all retries.
    std::optional<double> wifi_rx_frames;  ///< Frames received.
    std::optional<double> wifi_rx_fcs_errors;  ///< Received frames with a bad checksum.

    // Power
    std::string power_source;  ///< ac or battery.
    std::optional<double> battery_pct;  ///< Battery charge.
    std::string power_plan;  ///< balanced, high_performance, power_saver, ultimate_performance or custom:<guid>.
    std::string power_mode;  ///< Windows power mode slider: best_performance, balanced, best_power_efficiency, ...
  };

  /// Fixed facts about the host, written once to host_system.json. Values are already JSON (quoted strings or numbers).
  using static_info_t = std::vector<std::pair<std::string, std::string>>;

  /// What the sampler needs to know about the session.
  struct options_t {
    std::filesystem::path dir;  ///< Latency log session folder.
    std::string session_id;  ///< Latency log session id (for messages).
    std::string client_address;  ///< Client IP, only used to find the network adapter; never written.
    std::chrono::milliseconds interval {1000};  ///< Time between samples.
  };

  /// Reads the counters. Created and used only on the sampler thread.
  class probe_t {
  public:
    virtual ~probe_t() = default;

    /**
     * @brief Add the fixed facts (called once, after construction).
     * @param info Facts to append to.
     */
    virtual void describe(static_info_t &info) = 0;

    /**
     * @brief Fill one sample. Leave fields empty when a source is not available.
     * @param sample Sample to fill (t_us is already set).
     */
    virtual void sample(sample_t &sample) = 0;
  };

  using probe_factory_t = std::function<std::unique_ptr<probe_t>(const options_t &)>;

  /**
   * @brief The probe for this platform. Defined in the platform code; returns nullptr where there is none.
   * @param options Session options.
   * @return Probe or nullptr.
   */
  std::unique_ptr<probe_t> make_platform_probe(const options_t &options);

  /**
   * @brief Start sampling for a latency log session. Does nothing when already running.
   * @param options Session options.
   * @param factory Probe factory; empty means make_platform_probe (tests pass a fake).
   * @return True when the sampler thread started.
   */
  bool start(const options_t &options, probe_factory_t factory = {});

  /**
   * @brief Stop sampling, take one last sample, close the files and write the session summary into sunshine.log.
   */
  void stop();

  /// @return True while sampling.
  bool active();

  // ---- Pure helpers, exposed for unit tests ----

  /// @return CSV header line (without newline).
  std::string csv_header();

  /**
   * @brief Format one sample as a CSV line (without newline).
   * @param sample Sample.
   * @return CSV line with the same columns as csv_header().
   */
  std::string format_sample(const sample_t &sample);

  /**
   * @brief Format the fixed facts as a JSON object.
   * @param info Facts.
   * @return JSON text with a trailing newline.
   */
  std::string format_static_info(const static_info_t &info);

  /**
   * @brief NVML clocks-event (throttle) reasons as text.
   * @param mask NVML reason bits.
   * @return Reasons joined by '|', "none" for 0. Unknown bits appear as hex.
   */
  std::string throttle_reasons_text(std::uint64_t mask);

  /**
   * @brief True when the throttle reasons mean the GPU is being held back (power, heat or hardware), not just idle.
   * @param mask NVML reason bits.
   * @return True when limiting.
   */
  bool throttle_is_limiting(std::uint64_t mask);

  /**
   * @brief Difference of a cumulative counter. A counter that went backwards (reset or wrap) gives no value.
   * @param previous Previous reading.
   * @param current Current reading.
   * @return current - previous, or empty.
   */
  std::optional<double> counter_delta(std::uint64_t previous, std::uint64_t current);

  /**
   * @brief Per-second rate of a cumulative counter.
   * @param previous Previous reading.
   * @param current Current reading.
   * @param seconds Time between the readings.
   * @return Rate, or empty when the counter went backwards or the time is not positive.
   */
  std::optional<double> counter_rate(std::uint64_t previous, std::uint64_t current, double seconds);

  /**
   * @brief Wi-Fi band from the channel center frequency, or from the channel number when the frequency is unknown.
   * @param freq_mhz Center frequency in MHz, 0 when unknown.
   * @param channel Channel number, 0 when unknown.
   * @return 2.4, 5 or 6, empty when neither is known. Without a frequency, channels above 14 count as 5 GHz.
   */
  std::optional<double> wifi_band_ghz(double freq_mhz, int channel);

  /**
   * @brief Name of a DOT11_PHY_TYPE value.
   * @param phy_type Windows DOT11_PHY_TYPE.
   * @return "n", "ac", "ax", "be", "a", "b", "g" or "phy<value>".
   */
  std::string wifi_phy_name(int phy_type);

  /**
   * @brief Name of a Windows power plan GUID.
   * @param guid Lower-case GUID text without braces.
   * @return balanced, high_performance, power_saver, ultimate_performance or custom:<guid>.
   */
  std::string power_plan_name(const std::string &guid);

  /**
   * @brief Name of a Windows power mode (overlay) GUID.
   * @param guid Lower-case GUID text without braces.
   * @return best_performance, better_performance, balanced, best_power_efficiency or other:<guid>.
   */
  std::string power_mode_name(const std::string &guid);

  /**
   * @brief Turn an address as Boost prints it into a plain IPv4 or IPv6 literal ("::ffff:1.2.3.4" -> "1.2.3.4", zone ids removed).
   * @param address Address text.
   * @return Literal.
   */
  std::string normalize_client_address(const std::string &address);

  /// Gives small numbers to opaque keys (for example access points) in the order they are first seen.
  class id_tracker_t {
  public:
    /**
     * @brief Number for a key; the first key gets 1.
     * @param key Opaque key, kept only in memory.
     * @return Number.
     */
    int id_for(const std::string &key);

  private:
    std::map<std::string, int> ids;
  };

  /// One host_events.jsonl entry: event type and JSON members without braces.
  using event_t = std::pair<std::string, std::string>;

  /**
   * @brief Events for what changed between two samples (Wi-Fi roam, channel or connection change,
   *        GPU throttling start/stop, power source/plan/mode change, network adapter change).
   * @param previous Previous sample.
   * @param current Current sample.
   * @return Events, empty when nothing worth noting changed.
   */
  std::vector<event_t> change_events(const sample_t &previous, const sample_t &current);

  /**
   * @brief One-line summary of a set of samples for sunshine.log.
   * @param samples Samples.
   * @return Summary, empty when there are no samples.
   */
  std::string summarize(const std::vector<sample_t> &samples);
}  // namespace host_telemetry
