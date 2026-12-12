/**
 * @file src/qpc_math.h
 * @brief Portable math for converting QueryPerformanceCounter tick deltas to time.
 *
 * Kept free of platform headers so it can be unit tested on any OS.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>

namespace qpc_math {
  /**
   * @brief Convert a difference of two performance-counter readings to nanoseconds.
   *
   * QPC ticks run at `frequency` ticks per second, so one tick lasts 1e9 / frequency ns.
   * The old Sunshine code multiplied by the frequency instead of dividing, which turned
   * a 2 ms delta (20000 ticks at 10 MHz) into 200 ns, so every capture timestamp ended
   * up being "now" instead of the moment the frame was presented.
   *
   * @param counter_newer Newer counter reading.
   * @param counter_older Older counter reading.
   * @param frequency Counter frequency in ticks per second. Zero or negative yields zero.
   * @return Elapsed time between the two readings.
   */
  inline std::chrono::nanoseconds ticks_to_duration(std::int64_t counter_newer, std::int64_t counter_older, std::int64_t frequency) {
    if (frequency <= 0) {
      return std::chrono::nanoseconds {0};
    }
    const std::int64_t delta = counter_newer - counter_older;
    // Split into whole seconds and remainder to stay exact and avoid overflow for long deltas.
    const std::int64_t whole_seconds = delta / frequency;
    const std::int64_t remainder = delta % frequency;
    return std::chrono::nanoseconds {whole_seconds * std::nano::den + (remainder * std::nano::den) / frequency};
  }
}  // namespace qpc_math
