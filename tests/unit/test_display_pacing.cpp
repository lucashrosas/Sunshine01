/**
 * @file tests/unit/test_display_pacing.cpp
 * @brief Tests for the display-rate match (capture paced by the client's screen).
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <random>
#include <vector>

// local includes
#include <src/display_pacing.h>

using namespace std::chrono_literals;

namespace {
  using display_pacing::clock;
  using display_pacing::controller_t;
  using display_pacing::report_t;
  using display_pacing::result_e;
  using display_pacing::settings_t;

  report_t make_report(std::uint32_t tick_ns, std::int32_t lead_us, std::uint16_t samples = 30) {
    report_t r {};
    r.magic = display_pacing::REPORT_MAGIC;
    r.version = display_pacing::REPORT_VERSION;
    r.flags = display_pacing::FLAG_RENDER_TIMESTAMPS;
    r.sequence = 1;
    r.display_period_ns = tick_ns;
    r.tick_period_ns = tick_ns;
    r.lead_median_us = lead_us;
    r.lead_spread_us = 500;
    r.samples = samples;
    r.frames_decoded = samples;
    r.frames_rendered = samples;
    return r;
  }

  /**
   * @brief Closed-loop model of host capture, network/decoder and the client screen.
   *
   * The host captures on its own clock, which runs `skew_ppm` faster than the client's. Each frame
   * finishes decoding `latency` (plus Gaussian jitter) after capture. The client screen refreshes
   * every `display_ns` of client time. Every 500 ms the client reports the median lead of the
   * last 20 frames, and the report reaches the host 5 ms later.
   */
  struct simulation_t {
    double display_ns = 16'703'000;
    double skew_ppm = 60;
    double latency_ns = 30'000'000;
    double jitter_ns = 800'000;
    double start_phase_ns = 0;
    int frames_per_refresh = 1;

    std::vector<double> leads_after(double settle_s, double total_s, const settings_t &settings, double stream_fps) {
      controller_t controller {settings, stream_fps};
      std::mt19937 rng {12345};
      std::normal_distribution<double> jitter {0.0, jitter_ns};

      const auto start = clock::time_point {} + 1h;
      const double tick = display_ns / frames_per_refresh;
      double host_t = start_phase_ns;  // host clock, ns since start
      double next_report_client = 500e6;
      std::deque<double> window;
      std::vector<double> result;
      std::uint32_t seq = 0;

      while (host_t < total_s * 1e9) {
        // Interval to the next capture: the host free-runs at its 60 fps guess until the first report.
        auto now = start + std::chrono::nanoseconds {(long long) host_t};
        auto interval = controller.next_interval(now);
        const double step = interval ? (double) interval->count() : 1e9 / 60.0;
        controller.note_tick(true, 0ns);
        host_t += step;

        const double client_capture = host_t / (1.0 + skew_ppm * 1e-6);
        const double decode_end = client_capture + latency_ns + jitter(rng);
        double lead = std::fmod(decode_end, tick);
        lead = tick - lead;  // time to the next refresh (refreshes at multiples of tick)
        window.push_back(lead);
        if (window.size() > 20) {
          window.pop_front();
        }
        if (client_capture / 1e9 >= settle_s) {
          result.push_back(lead);
        }

        if (decode_end >= next_report_client && window.size() >= 10) {
          std::vector<double> sorted {window.begin(), window.end()};
          std::sort(sorted.begin(), sorted.end());
          auto report = make_report((std::uint32_t) std::llround(tick), (std::int32_t) std::llround(sorted[sorted.size() / 2] / 1000.0), (std::uint16_t) sorted.size());
          report.display_period_ns = (std::uint32_t) std::llround(display_ns);
          report.sequence = ++seq;
          const double arrive_host = (decode_end + 5e6) * (1.0 + skew_ppm * 1e-6);
          controller.on_report(report, start + std::chrono::nanoseconds {(long long) arrive_host});
          next_report_client += 500e6;
        }
      }
      return result;
    }
  };

  double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
  }

  double fraction_outside(const std::vector<double> &leads, double lo_ns, double hi_ns) {
    auto n = std::count_if(leads.begin(), leads.end(), [&](double l) {
      return l < lo_ns || l > hi_ns;
    });
    return (double) n / leads.size();
  }
}  // namespace

TEST(DisplayPacingTest, ParseReportChecksMagicVersionAndSize) {
  auto r = make_report(16'703'000, 5000);
  std::array<std::uint8_t, sizeof(report_t)> bytes;
  std::memcpy(bytes.data(), &r, sizeof(r));

  auto parsed = display_pacing::parse_report(bytes.data(), bytes.size());
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->tick_period_ns, 16'703'000u);
  EXPECT_EQ(parsed->lead_median_us, 5000);

  EXPECT_FALSE(display_pacing::parse_report(bytes.data(), bytes.size() - 1));
  bytes[0] ^= 0xFF;
  EXPECT_FALSE(display_pacing::parse_report(bytes.data(), bytes.size()));
  bytes[0] ^= 0xFF;
  bytes[4] = 9;  // version
  EXPECT_FALSE(display_pacing::parse_report(bytes.data(), bytes.size()));
}

TEST(DisplayPacingTest, InactiveUntilFirstReport) {
  controller_t c {settings_t {}, 60.0};
  const auto now = clock::time_point {} + 1h;
  EXPECT_FALSE(c.active(now));
  EXPECT_FALSE(c.next_interval(now));
}

TEST(DisplayPacingTest, OnTargetReportCapturesAtClientPeriod) {
  controller_t c {settings_t {}, 60.0};
  const auto now = clock::time_point {} + 1h;
  auto u = c.on_report(make_report(16'703'000, 5000), now);
  EXPECT_EQ(u.result, result_e::accepted);
  EXPECT_EQ(u.error_us, 0);
  auto interval = c.next_interval(now);
  ASSERT_TRUE(interval);
  EXPECT_EQ(interval->count(), 16'703'000);
}

TEST(DisplayPacingTest, EarlyFramesDelayTheNextCapturesInSmallSteps) {
  settings_t s;
  controller_t c {s, 60.0};
  const auto now = clock::time_point {} + 1h;
  // Lead 9 ms against a 5 ms target: frames are ready 4 ms too early, so capture later.
  auto u = c.on_report(make_report(16'700'000, 9000), now);
  EXPECT_EQ(u.error_us, 4000);
  EXPECT_EQ(u.shift_ns, 2'000'000);  // phase gain 0.5

  long long total = 0;
  for (int i = 0; i < 8; ++i) {
    auto interval = c.next_interval(now);
    ASSERT_TRUE(interval);
    EXPECT_LE(interval->count() - 16'700'000, 250'000);
    total += interval->count() - 16'700'000;
  }
  EXPECT_EQ(total, 2'000'000);
  EXPECT_EQ(c.next_interval(now)->count(), 16'700'000);
}

TEST(DisplayPacingTest, ErrorWrapsToTheShorterWay) {
  controller_t c {settings_t {}, 60.0};
  const auto now = clock::time_point {} + 1h;
  // Lead 1 ms against 5 ms target is 4 ms late, not 12.7 ms early.
  auto u = c.on_report(make_report(16'700'000, 1000), now);
  EXPECT_EQ(u.error_us, -4000);
  // Lead 16.5 ms is 11.5 ms early, which wraps to 5.2 ms late.
  u = c.on_report(make_report(16'700'000, 16500), now + 500ms);
  EXPECT_EQ(u.error_us, -5200);
}

TEST(DisplayPacingTest, RejectsBadReports) {
  controller_t c {settings_t {}, 60.0};
  const auto now = clock::time_point {} + 1h;
  EXPECT_EQ(c.on_report(make_report(1'000'000, 5000), now).result, result_e::bad_period);
  EXPECT_EQ(c.on_report(make_report(8'333'333, 5000), now).result, result_e::rate_mismatch);
  EXPECT_EQ(c.on_report(make_report(16'700'000, 5000, 3), now).result, result_e::few_samples);
  EXPECT_FALSE(c.active(now));
}

TEST(DisplayPacingTest, StopsWhenReportsStop) {
  controller_t c {settings_t {}, 60.0};
  const auto now = clock::time_point {} + 1h;
  c.on_report(make_report(16'700'000, 5000), now);
  EXPECT_TRUE(c.next_interval(now + 1s));
  EXPECT_FALSE(c.next_interval(now + 3s));
}

TEST(DisplayPacingTest, LocksAfterThreeGoodReportsAndUnlocksOnABadOne) {
  controller_t c {settings_t {}, 60.0};
  auto now = clock::time_point {} + 1h;
  EXPECT_FALSE(c.on_report(make_report(16'700'000, 5200), now).locked);
  EXPECT_FALSE(c.on_report(make_report(16'700'000, 4900), now += 500ms).locked);
  auto u = c.on_report(make_report(16'700'000, 5100), now += 500ms);
  EXPECT_TRUE(u.locked);
  EXPECT_TRUE(u.lock_changed);
  u = c.on_report(make_report(16'700'000, 8000), now += 500ms);
  EXPECT_FALSE(u.locked);
  EXPECT_TRUE(u.lock_changed);
}

TEST(DisplayPacingTest, CountersResetWithEachReport) {
  controller_t c {settings_t {}, 60.0};
  const auto now = clock::time_point {} + 1h;
  c.note_tick(true, 0ns);
  c.note_tick(false, 2ms);
  auto u = c.on_report(make_report(16'700'000, 5000), now);
  EXPECT_EQ(u.ticks, 2u);
  EXPECT_EQ(u.new_frames, 1u);
  EXPECT_EQ(u.late_ticks, 1u);
  u = c.on_report(make_report(16'700'000, 5000), now + 500ms);
  EXPECT_EQ(u.ticks, 0u);
}

TEST(DisplayPacingTest, EventFieldsNameEveryValue) {
  auto r = make_report(16'703'000, 5100);
  display_pacing::update_t u;
  u.error_us = 100;
  u.locked = true;
  auto fields = display_pacing::event_fields(r, u);
  EXPECT_NE(fields.find("\"tick_period_ns\":16703000"), std::string::npos);
  EXPECT_NE(fields.find("\"error_us\":100"), std::string::npos);
  EXPECT_NE(fields.find("\"locked\":true"), std::string::npos);
  EXPECT_NE(fields.find("\"result\":\"accepted\""), std::string::npos);
}

// Control case for the simulation: without corrections, some starting phases keep frames on the edge.
TEST(DisplayPacingTest, SimulationWithoutCorrectionsLeavesSomePhasesOnTheEdge) {
  settings_t off;
  off.phase_gain = 0;
  off.frequency_gain = 0;
  double worst = 0;
  for (int start_phase_ms = 0; start_phase_ms < 17; ++start_phase_ms) {
    simulation_t sim;
    sim.start_phase_ns = start_phase_ms * 1e6;
    auto leads = sim.leads_after(6.0, 30.0, off, 60.0);
    worst = std::max(worst, fraction_outside(leads, 1.5e6, sim.display_ns - 3.0e6));
  }
  EXPECT_GT(worst, 0.3);
}

// The A50 case from test 2: 59.87 Hz screen, frames that land near the refresh edge get dropped.
TEST(DisplayPacingTest, LocksOntoA59_87HzScreenFromAnyStartingPhase) {
  for (int start_phase_ms = 0; start_phase_ms < 17; ++start_phase_ms) {
    simulation_t sim;
    sim.start_phase_ns = start_phase_ms * 1e6;
    auto leads = sim.leads_after(6.0, 60.0, settings_t {}, 60.0);
    ASSERT_FALSE(leads.empty());
    EXPECT_NEAR(median(leads), 5.0e6, 0.5e6) << "start phase " << start_phase_ms << " ms";
    // In test 2, frames finishing less than ~1.5 ms before or ~3 ms after a refresh were dropped
    // 20-50% of the time. After lock, (almost) none should land there.
    EXPECT_LT(fraction_outside(leads, 1.5e6, sim.display_ns - 3.0e6), 0.002) << "start phase " << start_phase_ms << " ms";
  }
}

TEST(DisplayPacingTest, HoldsLockWithLargeClockSkewAndJitter) {
  simulation_t sim;
  sim.skew_ppm = -300;
  sim.jitter_ns = 1'200'000;
  auto leads = sim.leads_after(10.0, 120.0, settings_t {}, 60.0);
  EXPECT_NEAR(median(leads), 5.0e6, 0.5e6);
  EXPECT_LT(fraction_outside(leads, 1.0e6, sim.display_ns - 3.0e6), 0.01);
}

TEST(DisplayPacingTest, PacesTwoFramesPerRefreshFor120FpsOnA60HzScreen) {
  simulation_t sim;
  sim.frames_per_refresh = 2;
  auto leads = sim.leads_after(6.0, 60.0, settings_t {}, 120.0);
  EXPECT_NEAR(median(leads), 5.0e6, 0.5e6);
}
