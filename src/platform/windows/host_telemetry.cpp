/**
 * @file src/platform/windows/host_telemetry.cpp
 * @brief Sunshine01 host telemetry probe for Windows: NVML, PDH, IP Helper, WLAN API and power settings.
 *
 * Every source is optional: when a DLL, counter or query is missing the matching columns stay empty
 * and the reason is logged once. NVML, wlanapi.dll and the power-mode call are loaded at run time,
 * so this adds no hard dependency on the NVIDIA driver or on the WLAN service.
 */
// standard includes
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <utility>
#include <vector>

// platform includes
// clang-format off
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <wlanapi.h>
// clang-format on

// local includes
#include "src/host_telemetry.h"
#include "src/latency_log.h"

namespace host_telemetry {
  namespace {
    using clock = std::chrono::steady_clock;

    void log_once(std::set<std::string> &seen, latency_log::level_e level, const std::string &message) {
      if (seen.insert(message).second) {
        latency_log::log_message(level, "Host telemetry: " + message);
      }
    }

    std::string narrow(const wchar_t *text) {
      if (!text || !*text) {
        return {};
      }
      const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
      if (size <= 1) {
        return {};
      }
      std::string out(size - 1, '\0');
      WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
      return out;
    }

    std::string guid_text(const GUID &g) {
      char buffer[40];
      std::snprintf(buffer, sizeof(buffer), "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", (unsigned long) g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
      return buffer;
    }

    std::string json_str(const std::string &text) {
      return "\"" + latency_log::json_escape(text) + "\"";
    }

    std::optional<std::wstring> reg_string(HKEY root, const wchar_t *key, const wchar_t *value) {
      wchar_t buffer[512];
      DWORD size = sizeof(buffer);
      if (RegGetValueW(root, key, value, RRF_RT_REG_SZ, nullptr, buffer, &size) != ERROR_SUCCESS) {
        return std::nullopt;
      }
      return std::wstring {buffer};
    }

    std::optional<DWORD> reg_dword(HKEY root, const wchar_t *key, const wchar_t *value) {
      DWORD data = 0;
      DWORD size = sizeof(data);
      if (RegGetValueW(root, key, value, RRF_RT_REG_DWORD, nullptr, &data, &size) != ERROR_SUCCESS) {
        return std::nullopt;
      }
      return data;
    }

    std::uint64_t filetime_u64(const FILETIME &ft) {
      return ((std::uint64_t) ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    }

    std::string trim(std::string text) {
      while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
        text.pop_back();
      }
      const auto first = text.find_first_not_of(" \t");
      return first == std::string::npos ? std::string {} : text.substr(first);
    }

    // ---------------------------------------------------------------- NVML (loaded at run time)

    /// Minimal NVML declarations, matching nvml.h (all functions return nvmlReturn_t, 0 = success).
    namespace nvml_api {
      using ret_t = int;
      using device_t = struct device_st *;

      struct utilization_t {
        unsigned int gpu;
        unsigned int memory;
      };

      struct memory_t {
        unsigned long long total;
        unsigned long long free;
        unsigned long long used;
      };

      constexpr int CLOCK_GRAPHICS = 0;
      constexpr int CLOCK_MEM = 2;
      constexpr int CLOCK_VIDEO = 3;
      constexpr int TEMPERATURE_GPU = 0;
    }  // namespace nvml_api

    struct nvml_t {
      HMODULE dll = nullptr;
      nvml_api::device_t device = nullptr;

      nvml_api::ret_t (*init)() = nullptr;
      nvml_api::ret_t (*shutdown)() = nullptr;
      nvml_api::ret_t (*get_count)(unsigned int *) = nullptr;
      nvml_api::ret_t (*get_handle)(unsigned int, nvml_api::device_t *) = nullptr;
      nvml_api::ret_t (*get_name)(nvml_api::device_t, char *, unsigned int) = nullptr;
      nvml_api::ret_t (*driver_version)(char *, unsigned int) = nullptr;
      nvml_api::ret_t (*utilization)(nvml_api::device_t, nvml_api::utilization_t *) = nullptr;
      nvml_api::ret_t (*encoder_util)(nvml_api::device_t, unsigned int *, unsigned int *) = nullptr;
      nvml_api::ret_t (*decoder_util)(nvml_api::device_t, unsigned int *, unsigned int *) = nullptr;
      nvml_api::ret_t (*clock)(nvml_api::device_t, int, unsigned int *) = nullptr;
      nvml_api::ret_t (*max_clock)(nvml_api::device_t, int, unsigned int *) = nullptr;
      nvml_api::ret_t (*power)(nvml_api::device_t, unsigned int *) = nullptr;
      nvml_api::ret_t (*power_limit)(nvml_api::device_t, unsigned int *) = nullptr;
      nvml_api::ret_t (*power_default)(nvml_api::device_t, unsigned int *) = nullptr;
      nvml_api::ret_t (*power_constraints)(nvml_api::device_t, unsigned int *, unsigned int *) = nullptr;
      nvml_api::ret_t (*temperature)(nvml_api::device_t, int, unsigned int *) = nullptr;
      nvml_api::ret_t (*throttle)(nvml_api::device_t, unsigned long long *) = nullptr;
      nvml_api::ret_t (*pstate)(nvml_api::device_t, int *) = nullptr;
      nvml_api::ret_t (*memory)(nvml_api::device_t, nvml_api::memory_t *) = nullptr;
      nvml_api::ret_t (*encoder_stats)(nvml_api::device_t, unsigned int *, unsigned int *, unsigned int *) = nullptr;

      template<class F>
      void bind(F &fn, const char *name) {
        fn = reinterpret_cast<F>(reinterpret_cast<void *>(GetProcAddress(dll, name)));
      }

      bool load(std::set<std::string> &seen) {
        dll = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) {
          // Older drivers keep it next to nvidia-smi.
          wchar_t path[MAX_PATH];
          if (ExpandEnvironmentStringsW(L"%ProgramW6432%\\NVIDIA Corporation\\NVSMI\\nvml.dll", path, MAX_PATH)) {
            dll = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
          }
        }
        if (!dll) {
          log_once(seen, latency_log::level_e::info, "nvml.dll not found, GPU columns stay empty (no NVIDIA driver?)");
          return false;
        }
        bind(init, "nvmlInit_v2");
        bind(shutdown, "nvmlShutdown");
        bind(get_count, "nvmlDeviceGetCount_v2");
        bind(get_handle, "nvmlDeviceGetHandleByIndex_v2");
        bind(get_name, "nvmlDeviceGetName");
        bind(driver_version, "nvmlSystemGetDriverVersion");
        bind(utilization, "nvmlDeviceGetUtilizationRates");
        bind(encoder_util, "nvmlDeviceGetEncoderUtilization");
        bind(decoder_util, "nvmlDeviceGetDecoderUtilization");
        bind(clock, "nvmlDeviceGetClockInfo");
        bind(max_clock, "nvmlDeviceGetMaxClockInfo");
        bind(power, "nvmlDeviceGetPowerUsage");
        bind(power_limit, "nvmlDeviceGetEnforcedPowerLimit");
        bind(power_default, "nvmlDeviceGetPowerManagementDefaultLimit");
        bind(power_constraints, "nvmlDeviceGetPowerManagementLimitConstraints");
        bind(temperature, "nvmlDeviceGetTemperature");
        bind(throttle, "nvmlDeviceGetCurrentClocksEventReasons");
        if (!throttle) {
          bind(throttle, "nvmlDeviceGetCurrentClocksThrottleReasons");
        }
        bind(pstate, "nvmlDeviceGetPerformanceState");
        bind(memory, "nvmlDeviceGetMemoryInfo");
        bind(encoder_stats, "nvmlDeviceGetEncoderStats");

        if (!init || !shutdown || !get_count || !get_handle) {
          log_once(seen, latency_log::level_e::warning, "nvml.dll is missing basic exports, GPU columns stay empty");
          FreeLibrary(dll);
          dll = nullptr;
          return false;
        }
        if (const auto rc = init(); rc != 0) {
          log_once(seen, latency_log::level_e::warning, "nvmlInit failed (" + std::to_string(rc) + "), GPU columns stay empty");
          FreeLibrary(dll);
          dll = nullptr;
          return false;
        }
        unsigned int count = 0;
        if (get_count(&count) != 0 || count == 0 || get_handle(0, &device) != 0) {
          log_once(seen, latency_log::level_e::info, "NVML sees no NVIDIA GPU, GPU columns stay empty");
          shutdown();
          FreeLibrary(dll);
          dll = nullptr;
          device = nullptr;
          return false;
        }
        // Laptops have one NVIDIA GPU. With several, the one with an NVENC session is the one that streams.
        if (count > 1 && encoder_stats) {
          for (unsigned int i = 0; i < count; ++i) {
            nvml_api::device_t candidate = nullptr;
            unsigned int sessions = 0, fps = 0, latency = 0;
            if (get_handle(i, &candidate) == 0 && encoder_stats(candidate, &sessions, &fps, &latency) == 0 && sessions > 0) {
              device = candidate;
              break;
            }
          }
        }
        return true;
      }

      void unload() {
        if (dll) {
          shutdown();
          FreeLibrary(dll);
          dll = nullptr;
          device = nullptr;
        }
      }

      void sample(sample_t &s) {
        if (!device) {
          return;
        }
        nvml_api::utilization_t util {};
        if (utilization && utilization(device, &util) == 0) {
          s.gpu_util_pct = util.gpu;
          s.gpu_mem_util_pct = util.memory;
        }
        unsigned int value = 0, period = 0;
        if (encoder_util && encoder_util(device, &value, &period) == 0) {
          s.gpu_enc_util_pct = value;
        }
        if (decoder_util && decoder_util(device, &value, &period) == 0) {
          s.gpu_dec_util_pct = value;
        }
        if (clock) {
          if (clock(device, nvml_api::CLOCK_GRAPHICS, &value) == 0) {
            s.gpu_clock_mhz = value;
          }
          if (clock(device, nvml_api::CLOCK_MEM, &value) == 0) {
            s.gpu_mem_clock_mhz = value;
          }
          if (clock(device, nvml_api::CLOCK_VIDEO, &value) == 0) {
            s.gpu_video_clock_mhz = value;
          }
        }
        if (power && power(device, &value) == 0) {
          s.gpu_power_w = value / 1000.0;
        }
        if (power_limit && power_limit(device, &value) == 0) {
          s.gpu_power_limit_w = value / 1000.0;
        }
        if (temperature && temperature(device, nvml_api::TEMPERATURE_GPU, &value) == 0) {
          s.gpu_temp_c = value;
        }
        int state = 0;
        if (pstate && pstate(device, &state) == 0 && state >= 0 && state <= 15) {
          s.gpu_pstate = state;
        }
        nvml_api::memory_t mem {};
        if (memory && memory(device, &mem) == 0) {
          s.gpu_mem_used_mb = mem.used / (1024.0 * 1024.0);
        }
        unsigned long long reasons = 0;
        if (throttle && throttle(device, &reasons) == 0) {
          s.gpu_throttle_mask = (double) reasons;
          s.gpu_throttle = throttle_reasons_text(reasons);
        }
        unsigned int sessions = 0, fps = 0, latency = 0;
        if (encoder_stats && encoder_stats(device, &sessions, &fps, &latency) == 0) {
          s.nvenc_sessions = sessions;
          s.nvenc_fps = fps;
          s.nvenc_latency_us = latency;
        }
      }

      void describe(static_info_t &info) {
        if (!device) {
          info.emplace_back("gpu_name", "");
          return;
        }
        char text[256] = {};
        if (get_name && get_name(device, text, sizeof(text)) == 0) {
          info.emplace_back("gpu_name", json_str(text));
        }
        if (driver_version && driver_version(text, sizeof(text)) == 0) {
          info.emplace_back("gpu_driver", json_str(text));
        }
        unsigned int value = 0, value2 = 0;
        if (power_default && power_default(device, &value) == 0) {
          info.emplace_back("gpu_power_default_w", std::to_string(value / 1000));
        }
        if (power_constraints && power_constraints(device, &value, &value2) == 0) {
          info.emplace_back("gpu_power_min_w", std::to_string(value / 1000));
          info.emplace_back("gpu_power_max_w", std::to_string(value2 / 1000));
        }
        if (max_clock && max_clock(device, nvml_api::CLOCK_GRAPHICS, &value) == 0) {
          info.emplace_back("gpu_max_clock_mhz", std::to_string(value));
        }
        if (max_clock && max_clock(device, nvml_api::CLOCK_VIDEO, &value) == 0) {
          info.emplace_back("gpu_max_video_clock_mhz", std::to_string(value));
        }
        nvml_api::memory_t mem {};
        if (memory && memory(device, &mem) == 0) {
          info.emplace_back("gpu_memory_mb", std::to_string(mem.total / (1024 * 1024)));
        }
      }
    };

    // ---------------------------------------------------------------- PDH counters

    struct pdh_t {
      PDH_HQUERY query = nullptr;
      PDH_HCOUNTER cores = nullptr;
      PDH_HCOUNTER utility = nullptr;
      PDH_HCOUNTER performance = nullptr;
      PDH_HCOUNTER perf_limit = nullptr;
      PDH_HCOUNTER nominal_mhz = nullptr;
      PDH_HCOUNTER dpc = nullptr;
      PDH_HCOUNTER interrupt = nullptr;
      PDH_HCOUNTER page_faults = nullptr;
      PDH_HCOUNTER pages_input = nullptr;
      PDH_HCOUNTER thermal = nullptr;

      void add(PDH_HCOUNTER &counter, const wchar_t *path, std::set<std::string> &seen) {
        if (PdhAddEnglishCounterW(query, path, 0, &counter) != ERROR_SUCCESS) {
          counter = nullptr;
          log_once(seen, latency_log::level_e::debug, "performance counter not available: " + narrow(path));
        }
      }

      bool open(std::set<std::string> &seen) {
        if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) {
          log_once(seen, latency_log::level_e::warning, "could not open performance counters, CPU and memory counters stay empty");
          query = nullptr;
          return false;
        }
        add(cores, L"\\Processor Information(*)\\% Processor Time", seen);
        add(utility, L"\\Processor Information(_Total)\\% Processor Utility", seen);
        add(performance, L"\\Processor Information(_Total)\\% Processor Performance", seen);
        add(perf_limit, L"\\Processor Information(_Total)\\% Performance Limit", seen);
        add(nominal_mhz, L"\\Processor Information(_Total)\\Processor Frequency", seen);
        add(dpc, L"\\Processor Information(_Total)\\% DPC Time", seen);
        add(interrupt, L"\\Processor Information(_Total)\\% Interrupt Time", seen);
        add(page_faults, L"\\Memory\\Page Faults/sec", seen);
        add(pages_input, L"\\Memory\\Pages Input/sec", seen);
        add(thermal, L"\\Thermal Zone Information(*)\\Temperature", seen);
        // Rate counters need two readings; this is the first.
        PdhCollectQueryData(query);
        return true;
      }

      void close() {
        if (query) {
          PdhCloseQuery(query);
          query = nullptr;
        }
      }

      static std::optional<double> value(PDH_HCOUNTER counter, DWORD format = PDH_FMT_DOUBLE | PDH_FMT_NOCAP100) {
        if (!counter) {
          return std::nullopt;
        }
        PDH_FMT_COUNTERVALUE v {};
        if (PdhGetFormattedCounterValue(counter, format, nullptr, &v) != ERROR_SUCCESS || (v.CStatus != PDH_CSTATUS_VALID_DATA && v.CStatus != PDH_CSTATUS_NEW_DATA)) {
          return std::nullopt;
        }
        return v.doubleValue;
      }

      static std::vector<std::pair<std::wstring, double>> array(PDH_HCOUNTER counter) {
        std::vector<std::pair<std::wstring, double>> out;
        if (!counter) {
          return out;
        }
        DWORD size = 0, count = 0;
        auto rc = PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count, nullptr);
        if (rc != (LONG) PDH_MORE_DATA || size == 0) {
          return out;
        }
        std::vector<std::uint8_t> buffer(size);
        auto items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(buffer.data());
        if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count, items) != ERROR_SUCCESS) {
          return out;
        }
        for (DWORD i = 0; i < count; ++i) {
          if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA) {
            out.emplace_back(items[i].szName ? items[i].szName : L"", items[i].FmtValue.doubleValue);
          }
        }
        return out;
      }

      void sample(sample_t &s) {
        if (!query || PdhCollectQueryData(query) != ERROR_SUCCESS) {
          return;
        }
        // Per logical processor: instances are "<group>,<number>" plus "_Total" lines.
        std::vector<std::pair<std::pair<int, int>, double>> per_core;
        for (const auto &[name, v] : array(cores)) {
          if (name.find(L"_Total") != std::wstring::npos) {
            continue;
          }
          int group = 0, number = 0;
          if (swscanf(name.c_str(), L"%d,%d", &group, &number) == 2) {
            per_core.push_back({{group, number}, std::clamp(v, 0.0, 100.0)});
          }
        }
        std::sort(per_core.begin(), per_core.end());
        if (!per_core.empty()) {
          double highest = 0;
          std::string list;
          for (const auto &[key, v] : per_core) {
            highest = std::max(highest, v);
            if (!list.empty()) {
              list += ';';
            }
            char buffer[16];
            std::snprintf(buffer, sizeof(buffer), "%.0f", v);
            list += buffer;
          }
          s.cpu_core_max_pct = highest;
          s.cpu_cores_pct = list;
        }
        s.cpu_utility_pct = value(utility);
        const auto perf = value(performance);
        const auto nominal = value(nominal_mhz);
        if (perf && nominal && *nominal > 0) {
          s.cpu_freq_mhz = *nominal * *perf / 100.0;
        }
        s.cpu_perf_limit_pct = value(perf_limit);
        s.cpu_dpc_pct = value(dpc);
        s.cpu_interrupt_pct = value(interrupt);
        s.page_faults_per_s = value(page_faults);
        s.hard_faults_per_s = value(pages_input);
        double hottest_k = 0;
        for (const auto &[name, kelvin] : array(thermal)) {
          hottest_k = std::max(hottest_k, kelvin);
        }
        if (hottest_k > 200 && hottest_k < 450) {
          s.cpu_temp_c = hottest_k - 273.15;
        }
      }
    };

    // ---------------------------------------------------------------- WLAN API (loaded at run time)

    struct wlan_t {
      HMODULE dll = nullptr;
      HANDLE handle = nullptr;
      decltype(&WlanOpenHandle) open_handle = nullptr;
      decltype(&WlanCloseHandle) close_handle = nullptr;
      decltype(&WlanFreeMemory) free_memory = nullptr;
      decltype(&WlanQueryInterface) query = nullptr;
      decltype(&WlanGetNetworkBssList) bss_list = nullptr;

      bool stats_supported = true;
      bool have_stats = false;
      std::uint64_t prev_tx_frames = 0, prev_tx_retries = 0, prev_tx_failed = 0, prev_rx_frames = 0, prev_rx_fcs = 0;

      id_tracker_t aps;
      std::string last_ap_key;
      int last_channel = 0;
      std::optional<double> freq_mhz;

      template<class F>
      void bind(F &fn, const char *name) {
        fn = reinterpret_cast<F>(reinterpret_cast<void *>(GetProcAddress(dll, name)));
      }

      bool load(std::set<std::string> &seen) {
        // wlanapi.dll is missing on Windows Server without the WLAN feature, so it is loaded at run time.
        dll = LoadLibraryExW(L"wlanapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) {
          log_once(seen, latency_log::level_e::info, "wlanapi.dll not available, Wi-Fi columns stay empty");
          return false;
        }
        bind(open_handle, "WlanOpenHandle");
        bind(close_handle, "WlanCloseHandle");
        bind(free_memory, "WlanFreeMemory");
        bind(query, "WlanQueryInterface");
        bind(bss_list, "WlanGetNetworkBssList");
        DWORD version = 0;
        if (!open_handle || !close_handle || !free_memory || !query || open_handle(2, nullptr, &version, &handle) != ERROR_SUCCESS) {
          log_once(seen, latency_log::level_e::info, "could not open the WLAN service, Wi-Fi columns stay empty");
          FreeLibrary(dll);
          dll = nullptr;
          handle = nullptr;
          return false;
        }
        return true;
      }

      void unload() {
        if (handle) {
          close_handle(handle, nullptr);
          handle = nullptr;
        }
        if (dll) {
          FreeLibrary(dll);
          dll = nullptr;
        }
      }

      template<class T>
      bool query_value(const GUID &guid, WLAN_INTF_OPCODE opcode, T &out) {
        DWORD size = 0;
        void *data = nullptr;
        if (query(handle, &guid, opcode, nullptr, &size, &data, nullptr) != ERROR_SUCCESS || !data) {
          return false;
        }
        const bool ok = size >= sizeof(T);
        if (ok) {
          std::memcpy(&out, data, sizeof(T));
        }
        free_memory(data);
        return ok;
      }

      static const char *state_name(WLAN_INTERFACE_STATE state) {
        switch (state) {
          case wlan_interface_state_connected:
            return "connected";
          case wlan_interface_state_disconnecting:
            return "disconnecting";
          case wlan_interface_state_disconnected:
            return "disconnected";
          case wlan_interface_state_associating:
            return "associating";
          case wlan_interface_state_discovering:
            return "discovering";
          case wlan_interface_state_authenticating:
            return "authenticating";
          case wlan_interface_state_not_ready:
            return "not_ready";
          default:
            return "other";
        }
      }

      /// Center frequency of the access point we are connected to, from the cached scan list (does not start a scan).
      std::optional<double> lookup_frequency(const GUID &guid, const DOT11_SSID &ssid, const DOT11_MAC_ADDRESS &bssid, bool secured) {
        if (!bss_list) {
          return std::nullopt;
        }
        PWLAN_BSS_LIST list = nullptr;
        DOT11_SSID ssid_copy = ssid;
        if (bss_list(handle, &guid, &ssid_copy, dot11_BSS_type_infrastructure, secured ? TRUE : FALSE, nullptr, &list) != ERROR_SUCCESS || !list) {
          return std::nullopt;
        }
        std::optional<double> freq;
        for (DWORD i = 0; i < list->dwNumberOfItems; ++i) {
          const auto &entry = list->wlanBssEntries[i];
          if (std::memcmp(entry.dot11Bssid, bssid, sizeof(DOT11_MAC_ADDRESS)) == 0 && entry.ulChCenterFrequency > 0) {
            freq = entry.ulChCenterFrequency / 1000.0;  // kHz -> MHz
            break;
          }
        }
        free_memory(list);
        return freq;
      }

      void sample(const GUID &guid, double seconds, sample_t &s, std::set<std::string> &seen) {
        if (!handle) {
          return;
        }
        WLAN_INTERFACE_STATE state {};
        if (query_value(guid, wlan_intf_opcode_interface_state, state)) {
          s.wifi_state = state_name(state);
        }

        DWORD size = 0;
        void *data = nullptr;
        if (query(handle, &guid, wlan_intf_opcode_current_connection, nullptr, &size, &data, nullptr) == ERROR_SUCCESS && data && size >= sizeof(WLAN_CONNECTION_ATTRIBUTES)) {
          const auto *conn = static_cast<const WLAN_CONNECTION_ATTRIBUTES *>(data);
          const auto &assoc = conn->wlanAssociationAttributes;
          s.wifi_signal_pct = assoc.wlanSignalQuality;
          s.wifi_rx_rate_mbps = assoc.ulRxRate / 1000.0;  // kbps -> Mbps
          s.wifi_tx_rate_mbps = assoc.ulTxRate / 1000.0;
          s.wifi_phy = wifi_phy_name((int) assoc.dot11PhyType);

          // The BSSID only identifies the access point in memory; it is never written.
          char key[32];
          std::snprintf(key, sizeof(key), "%02x%02x%02x%02x%02x%02x", assoc.dot11Bssid[0], assoc.dot11Bssid[1], assoc.dot11Bssid[2], assoc.dot11Bssid[3], assoc.dot11Bssid[4], assoc.dot11Bssid[5]);
          s.wifi_ap = aps.id_for(key);

          ULONG channel = 0;
          if (query_value(guid, wlan_intf_opcode_channel_number, channel) && channel > 0) {
            s.wifi_channel = channel;
          }
          if (key != last_ap_key || (int) channel != last_channel) {
            // Roamed or changed channel: read the frequency again (cheap, cached list).
            freq_mhz = lookup_frequency(guid, assoc.dot11Ssid, assoc.dot11Bssid, conn->wlanSecurityAttributes.bSecurityEnabled != FALSE);
            last_ap_key = key;
            last_channel = (int) channel;
          }
          s.wifi_freq_mhz = freq_mhz;
          s.wifi_band_ghz = wifi_band_ghz(freq_mhz.value_or(0), (int) channel);
        }
        if (data) {
          free_memory(data);
        }

        LONG rssi = 0;
        if (query_value(guid, wlan_intf_opcode_rssi, rssi) && rssi < 0) {
          s.wifi_rssi_dbm = rssi;
        }
        BOOL streaming = FALSE;
        if (query_value(guid, wlan_intf_opcode_media_streaming_mode, streaming)) {
          s.wifi_streaming_mode = streaming ? 1 : 0;
        }

        if (stats_supported) {
          size = 0;
          data = nullptr;
          const auto rc = query(handle, &guid, wlan_intf_opcode_statistics, nullptr, &size, &data, nullptr);
          if (rc != ERROR_SUCCESS || !data || size < sizeof(WLAN_STATISTICS)) {
            stats_supported = false;
            log_once(seen, latency_log::level_e::info, "the Wi-Fi driver does not report frame statistics (retries, failures), those columns stay empty");
          } else {
            const auto *stats = static_cast<const WLAN_STATISTICS *>(data);
            std::uint64_t tx_frames = 0, tx_retries = 0, tx_failed = 0, rx_frames = 0, rx_fcs = 0;
            const DWORD phys = std::min<DWORD>(stats->dwNumberOfPhys, (DWORD) ((size - offsetof(WLAN_STATISTICS, PhyCounters)) / sizeof(WLAN_PHY_FRAME_STATISTICS)));
            for (DWORD i = 0; i < phys; ++i) {
              const auto &phy = stats->PhyCounters[i];
              tx_frames += phy.ullTransmittedFrameCount;
              tx_retries += phy.ullRetryCount;
              tx_failed += phy.ullFailedCount;
              rx_frames += phy.ullReceivedFrameCount;
              rx_fcs += phy.ullFCSErrorCount;
            }
            if (have_stats && seconds > 0) {
              s.wifi_tx_frames = counter_delta(prev_tx_frames, tx_frames);
              s.wifi_tx_retries = counter_delta(prev_tx_retries, tx_retries);
              s.wifi_tx_failed = counter_delta(prev_tx_failed, tx_failed);
              s.wifi_rx_frames = counter_delta(prev_rx_frames, rx_frames);
              s.wifi_rx_fcs_errors = counter_delta(prev_rx_fcs, rx_fcs);
            }
            prev_tx_frames = tx_frames;
            prev_tx_retries = tx_retries;
            prev_tx_failed = tx_failed;
            prev_rx_frames = rx_frames;
            prev_rx_fcs = rx_fcs;
            have_stats = true;
          }
          if (data) {
            free_memory(data);
          }
        }
      }
    };

    // ---------------------------------------------------------------- the probe

    class windows_probe_t: public probe_t {
    public:
      explicit windows_probe_t(const options_t &options) {
        // Never compete with capture, encode and send.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

        client_address = normalize_client_address(options.client_address);
        have_nvml = nvml.load(seen);
        have_pdh = pdh.open(seen);
        have_wlan = wlan.load(seen);

        HMODULE powrprof = LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (powrprof) {
          power_get_active_scheme = reinterpret_cast<decltype(power_get_active_scheme)>(reinterpret_cast<void *>(GetProcAddress(powrprof, "PowerGetActiveScheme")));
          power_get_overlay = reinterpret_cast<decltype(power_get_overlay)>(reinterpret_cast<void *>(GetProcAddress(powrprof, "PowerGetEffectiveOverlayScheme")));
          powrprof_dll = powrprof;
        }

        logical_processors = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        pick_interface();
        read_cpu_times(prev_idle, prev_kernel, prev_user, prev_proc);
        previous_time = clock::now();
      }

      ~windows_probe_t() override {
        nvml.unload();
        pdh.close();
        wlan.unload();
        if (powrprof_dll) {
          FreeLibrary(powrprof_dll);
        }
      }

      void describe(static_info_t &info) override {
        std::string sources;
        for (const auto &[name, ok] : {std::pair {"nvml", have_nvml}, {"pdh", have_pdh}, {"wlan", have_wlan}, {"power_mode", power_get_overlay != nullptr}}) {
          if (!sources.empty()) {
            sources += ',';
          }
          sources += std::string {"\""} + name + "\":" + (ok ? "true" : "false");
        }
        info.emplace_back("sources", "{" + sources + "}");

        const wchar_t *nt = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
        if (auto v = reg_string(HKEY_LOCAL_MACHINE, nt, L"ProductName")) {
          info.emplace_back("windows", json_str(narrow(v->c_str())));
        }
        if (auto v = reg_string(HKEY_LOCAL_MACHINE, nt, L"DisplayVersion")) {
          info.emplace_back("windows_version", json_str(narrow(v->c_str())));
        }
        if (auto v = reg_string(HKEY_LOCAL_MACHINE, nt, L"CurrentBuild")) {
          std::string build = narrow(v->c_str());
          if (auto ubr = reg_dword(HKEY_LOCAL_MACHINE, nt, L"UBR")) {
            build += "." + std::to_string(*ubr);
          }
          info.emplace_back("windows_build", json_str(build));
        }

        const wchar_t *cpu = L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0";
        if (auto v = reg_string(HKEY_LOCAL_MACHINE, cpu, L"ProcessorNameString")) {
          info.emplace_back("cpu_name", json_str(trim(narrow(v->c_str()))));
        }
        if (auto v = reg_dword(HKEY_LOCAL_MACHINE, cpu, L"~MHz")) {
          info.emplace_back("cpu_nominal_mhz", std::to_string(*v));
        }
        info.emplace_back("cpu_logical_processors", std::to_string(logical_processors));

        MEMORYSTATUSEX mem {};
        mem.dwLength = sizeof(mem);
        if (GlobalMemoryStatusEx(&mem)) {
          info.emplace_back("ram_mb", std::to_string(mem.ullTotalPhys / (1024 * 1024)));
        }

        // Hardware-accelerated GPU scheduling: 2 = on, 1 = off, missing = Windows default.
        if (auto v = reg_dword(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", L"HwSchMode")) {
          info.emplace_back("gpu_hw_scheduling", *v == 2 ? "\"on\"" : *v == 1 ? "\"off\"" :
                                                                                json_str(std::to_string(*v)));
        } else {
          info.emplace_back("gpu_hw_scheduling", "\"default\"");
        }

        nvml.describe(info);

        const DWORD priority = GetPriorityClass(GetCurrentProcess());
        info.emplace_back("sunshine_priority_class", json_str(priority == HIGH_PRIORITY_CLASS ? "high" : priority == ABOVE_NORMAL_PRIORITY_CLASS ? "above_normal" :
                                                                                                       priority == REALTIME_PRIORITY_CLASS       ? "realtime" :
                                                                                                       priority == NORMAL_PRIORITY_CLASS         ? "normal" :
                                                                                                                                                   "other"));

        // Adapter used to reach the client: kind and model only, never its MAC or addresses.
        if (interface_index) {
          MIB_IF_ROW2 row {};
          row.InterfaceIndex = interface_index;
          if (GetIfEntry2(&row) == NO_ERROR) {
            info.emplace_back("net_adapter", json_str(narrow(row.Description)));
            info.emplace_back("net_if_type", json_str(if_type_name(row.Type)));
            info.emplace_back("net_link_tx_mbps", std::to_string(row.TransmitLinkSpeed / 1000000));
            info.emplace_back("net_link_rx_mbps", std::to_string(row.ReceiveLinkSpeed / 1000000));
          }
        } else {
          info.emplace_back("net_adapter", "");
        }

        sample_t power;
        sample_power(power);
        info.emplace_back("power_source", json_str(power.power_source));
        info.emplace_back("power_plan", json_str(power.power_plan));
        info.emplace_back("power_mode", json_str(power.power_mode));
      }

      void sample(sample_t &s) override {
        const auto now = clock::now();
        const double seconds = std::chrono::duration<double>(now - previous_time).count();
        previous_time = now;

        if (have_nvml) {
          nvml.sample(s);
        }
        if (have_pdh) {
          pdh.sample(s);
        }
        sample_cpu(s);
        sample_memory(s, seconds);

        // The route to the client can change (cable plugged in or pulled); look again every 10 samples.
        if (++samples_since_route_check >= 10) {
          samples_since_route_check = 0;
          const auto old_index = interface_index;
          pick_interface();
          if (interface_index != old_index) {
            have_if_counters = false;
          }
        }
        sample_network(s, seconds);
        if (have_wlan && interface_is_wifi) {
          wlan.sample(interface_guid, seconds, s, seen);
        }
        sample_power(s);
      }

    private:
      static std::string if_type_name(ULONG type) {
        switch (type) {
          case IF_TYPE_IEEE80211:
            return "wifi";
          case IF_TYPE_ETHERNET_CSMACD:
            return "ethernet";
          case IF_TYPE_SOFTWARE_LOOPBACK:
            return "loopback";
          default:
            return "other";
        }
      }

      void pick_interface() {
        interface_index = 0;
        interface_is_wifi = false;
        if (client_address.empty()) {
          return;
        }
        sockaddr_storage storage {};
        int family = AF_UNSPEC;
        auto *v4 = reinterpret_cast<sockaddr_in *>(&storage);
        auto *v6 = reinterpret_cast<sockaddr_in6 *>(&storage);
        if (inet_pton(AF_INET, client_address.c_str(), &v4->sin_addr) == 1) {
          v4->sin_family = AF_INET;
          family = AF_INET;
        } else if (inet_pton(AF_INET6, client_address.c_str(), &v6->sin6_addr) == 1) {
          v6->sin6_family = AF_INET6;
          family = AF_INET6;
        } else {
          log_once(seen, latency_log::level_e::info, "could not read the client address, network columns stay empty");
          return;
        }
        udp_family = family;
        DWORD index = 0;
        if (GetBestInterfaceEx(reinterpret_cast<sockaddr *>(&storage), &index) != NO_ERROR || index == 0) {
          log_once(seen, latency_log::level_e::info, "no route to the client found, network columns stay empty");
          return;
        }
        MIB_IF_ROW2 row {};
        row.InterfaceIndex = index;
        if (GetIfEntry2(&row) != NO_ERROR) {
          return;
        }
        interface_index = index;
        interface_guid = row.InterfaceGuid;
        interface_is_wifi = row.Type == IF_TYPE_IEEE80211;
        interface_type = if_type_name(row.Type);
      }

      void read_cpu_times(std::uint64_t &idle, std::uint64_t &kernel, std::uint64_t &user, std::uint64_t &process) {
        FILETIME fi {}, fk {}, fu {};
        if (GetSystemTimes(&fi, &fk, &fu)) {
          idle = filetime_u64(fi);
          kernel = filetime_u64(fk);
          user = filetime_u64(fu);
        }
        FILETIME created {}, exited {}, pk {}, pu {};
        if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &pk, &pu)) {
          process = filetime_u64(pk) + filetime_u64(pu);
        }
      }

      void sample_cpu(sample_t &s) {
        std::uint64_t idle = 0, kernel = 0, user = 0, process = 0;
        read_cpu_times(idle, kernel, user, process);
        // Kernel time includes idle time.
        const auto total = (kernel - prev_kernel) + (user - prev_user);
        const auto idle_delta = idle - prev_idle;
        if (total > 0 && kernel >= prev_kernel && user >= prev_user && idle >= prev_idle && idle_delta <= total) {
          s.cpu_util_pct = 100.0 * (double) (total - idle_delta) / (double) total;
          if (process >= prev_proc) {
            // System times add up all processors, so this is a share of the whole CPU.
            s.sunshine_cpu_pct = std::min(100.0, 100.0 * (double) (process - prev_proc) / (double) total);
          }
        }
        prev_idle = idle;
        prev_kernel = kernel;
        prev_user = user;
        prev_proc = process;
      }

      void sample_memory(sample_t &s, double seconds) {
        MEMORYSTATUSEX mem {};
        mem.dwLength = sizeof(mem);
        if (GlobalMemoryStatusEx(&mem)) {
          constexpr double mb = 1024.0 * 1024.0;
          s.mem_load_pct = mem.dwMemoryLoad;
          s.mem_avail_mb = mem.ullAvailPhys / mb;
          s.commit_limit_mb = mem.ullTotalPageFile / mb;
          s.commit_used_mb = (mem.ullTotalPageFile - mem.ullAvailPageFile) / mb;
        }
        PROCESS_MEMORY_COUNTERS_EX counters {};
        counters.cb = sizeof(counters);
        if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters), sizeof(counters))) {
          s.sunshine_ws_mb = counters.WorkingSetSize / (1024.0 * 1024.0);
          s.sunshine_private_mb = counters.PrivateUsage / (1024.0 * 1024.0);
          if (have_page_faults) {
            s.sunshine_page_faults_per_s = counter_rate(prev_page_faults, counters.PageFaultCount, seconds);
          }
          prev_page_faults = counters.PageFaultCount;
          have_page_faults = true;
        }
      }

      void sample_network(sample_t &s, double seconds) {
        if (interface_index) {
          MIB_IF_ROW2 row {};
          row.InterfaceIndex = interface_index;
          if (GetIfEntry2(&row) == NO_ERROR) {
            s.net_if_type = interface_type;
            s.net_link_rx_mbps = row.ReceiveLinkSpeed / 1e6;
            s.net_link_tx_mbps = row.TransmitLinkSpeed / 1e6;
            s.net_out_queue = (double) row.OutQLen;
            const std::uint64_t rx_packets = row.InUcastPkts + row.InNUcastPkts;
            const std::uint64_t tx_packets = row.OutUcastPkts + row.OutNUcastPkts;
            if (have_if_counters) {
              if (auto r = counter_rate(prev_if.InOctets, row.InOctets, seconds)) {
                s.net_rx_mbps = *r * 8.0 / 1e6;
              }
              if (auto r = counter_rate(prev_if.OutOctets, row.OutOctets, seconds)) {
                s.net_tx_mbps = *r * 8.0 / 1e6;
              }
              s.net_rx_pps = counter_rate(prev_rx_packets, rx_packets, seconds);
              s.net_tx_pps = counter_rate(prev_tx_packets, tx_packets, seconds);
              s.net_rx_errors = counter_delta(prev_if.InErrors, row.InErrors);
              s.net_tx_errors = counter_delta(prev_if.OutErrors, row.OutErrors);
              s.net_rx_discards = counter_delta(prev_if.InDiscards, row.InDiscards);
              s.net_tx_discards = counter_delta(prev_if.OutDiscards, row.OutDiscards);
            }
            prev_if = row;
            prev_rx_packets = rx_packets;
            prev_tx_packets = tx_packets;
            have_if_counters = true;
          }
        }

        MIB_UDPSTATS udp {};
        if (GetUdpStatisticsEx(&udp, udp_family) == NO_ERROR) {
          if (have_udp) {
            s.udp_in_errors = counter_delta(prev_udp.dwInErrors, udp.dwInErrors);
            s.udp_no_ports = counter_delta(prev_udp.dwNoPorts, udp.dwNoPorts);
          }
          prev_udp = udp;
          have_udp = true;
        }
      }

      void sample_power(sample_t &s) {
        SYSTEM_POWER_STATUS status {};
        if (GetSystemPowerStatus(&status)) {
          if (status.ACLineStatus == 1) {
            s.power_source = "ac";
          } else if (status.ACLineStatus == 0) {
            s.power_source = "battery";
          }
          if (status.BatteryLifePercent <= 100) {
            s.battery_pct = status.BatteryLifePercent;
          }
        }
        if (power_get_active_scheme) {
          GUID *scheme = nullptr;
          if (power_get_active_scheme(nullptr, &scheme) == ERROR_SUCCESS && scheme) {
            s.power_plan = power_plan_name(guid_text(*scheme));
            LocalFree(scheme);
          }
        }
        if (power_get_overlay) {
          GUID overlay {};
          if (power_get_overlay(&overlay) == ERROR_SUCCESS) {
            s.power_mode = power_mode_name(guid_text(overlay));
          }
        }
      }

      std::set<std::string> seen;
      std::string client_address;

      nvml_t nvml;
      pdh_t pdh;
      wlan_t wlan;
      bool have_nvml = false;
      bool have_pdh = false;
      bool have_wlan = false;

      HMODULE powrprof_dll = nullptr;
      DWORD(WINAPI *power_get_active_scheme)
      (HKEY, GUID **) = nullptr;
      DWORD(WINAPI *power_get_overlay)
      (GUID *) = nullptr;

      DWORD logical_processors = 0;
      std::uint64_t prev_idle = 0, prev_kernel = 0, prev_user = 0, prev_proc = 0;
      clock::time_point previous_time;

      bool have_page_faults = false;
      DWORD prev_page_faults = 0;

      NET_IFINDEX interface_index = 0;
      GUID interface_guid {};
      bool interface_is_wifi = false;
      std::string interface_type;
      int samples_since_route_check = 0;
      bool have_if_counters = false;
      MIB_IF_ROW2 prev_if {};
      std::uint64_t prev_rx_packets = 0, prev_tx_packets = 0;
      ULONG udp_family = AF_INET;
      bool have_udp = false;
      MIB_UDPSTATS prev_udp {};
    };
  }  // namespace

  std::unique_ptr<probe_t> make_platform_probe(const options_t &options) {
    return std::make_unique<windows_probe_t>(options);
  }
}  // namespace host_telemetry
