/**
 * @file tests/unit/test_adaptive_bitrate.cpp
 * @brief Tests for the adaptive video bitrate controller.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <string>
#include <string_view>

// local includes
#include <src/adaptive_bitrate.h>

using namespace std::chrono_literals;

namespace {
  using adaptive_bitrate::clock;
  using adaptive_bitrate::controller_t;
  using adaptive_bitrate::frame_fec_status_t;
  using adaptive_bitrate::mode_e;

  /**
   * @brief Build a frame FEC status with the given packet counts.
   *
   * @param total_data Data packets sent for the block.
   * @param received_data Data packets received for the block.
   * @param total_parity Parity packets sent for the block.
   * @param received_parity Parity packets received for the block.
   * @return Status with the remaining fields set to zero.
   */
  frame_fec_status_t make_status(std::uint16_t total_data, std::uint16_t received_data, std::uint16_t total_parity, std::uint16_t received_parity) {
    return frame_fec_status_t {
      .frame_index = 1,
      .highest_received_sequence_number = 0,
      .next_contiguous_sequence_number = 0,
      .missing_packets_before_highest_received = 0,
      .total_data_packets = total_data,
      .total_parity_packets = total_parity,
      .received_data_packets = received_data,
      .received_parity_packets = received_parity,
      .fec_percentage = 20,
      .multi_fec_block_index = 0,
      .multi_fec_block_count = 1,
    };
  }

  /**
   * @brief Run one clean window: send packets, report nothing lost, and evaluate.
   *
   * @param controller Controller under test.
   * @param now Current fake time, advanced by one window.
   * @return Report of the evaluated window.
   */
  std::optional<adaptive_bitrate::window_report_t> clean_window(controller_t &controller, clock::time_point &now) {
    controller.on_data_packets_sent(1000);
    now += 500ms;
    return controller.update(now);
  }

  /**
   * @brief Run one congested window with the given number of lost data packets.
   *
   * @param controller Controller under test.
   * @param now Current fake time, advanced by one window.
   * @param lost Data packets reported lost out of 1000 sent.
   * @return Report of the evaluated window.
   */
  std::optional<adaptive_bitrate::window_report_t> lossy_window(controller_t &controller, clock::time_point &now, std::uint16_t lost) {
    controller.on_data_packets_sent(1000);
    controller.on_frame_fec_status(make_status(1000, static_cast<std::uint16_t>(1000 - lost), 200, 200));
    now += 500ms;
    return controller.update(now);
  }

  /**
   * @brief Run one window where FEC couldn't rebuild a block.
   *
   * @param controller Controller under test.
   * @param now Current time, advanced by one window.
   * @param lost Data packets lost out of 1000, in one block whose parity also got lost.
   * @return Report of the window.
   */
  std::optional<adaptive_bitrate::window_report_t> unrecovered_window(controller_t &controller, clock::time_point &now, std::uint16_t lost) {
    controller.on_data_packets_sent(1000);
    controller.on_frame_fec_status(make_status(1000, static_cast<std::uint16_t>(1000 - lost), 200, 0));
    now += 500ms;
    return controller.update(now);
  }

  /**
   * @brief Run clean windows until the startup grace for IDR and invalidation requests is over.
   *
   * @param controller Controller under test.
   * @param now Current time, advanced past the grace.
   */
  void skip_startup_grace(controller_t &controller, clock::time_point &now) {
    const auto grace = adaptive_bitrate::profile_for(controller.mode()).frame_request_startup_grace;
    const auto end = now + grace;
    while (now < end) {
      clean_window(controller, now);
    }
  }
}  // namespace

TEST(AdaptiveBitrateModeTests, ParsesKnownModes) {
  EXPECT_EQ(adaptive_bitrate::mode_from_view("wifi"), mode_e::wifi);
  EXPECT_EQ(adaptive_bitrate::mode_from_view("wired"), mode_e::wired);
  EXPECT_EQ(adaptive_bitrate::mode_from_view("disabled"), mode_e::disabled);
}

TEST(AdaptiveBitrateModeTests, UnknownModeIsDisabled) {
  EXPECT_EQ(adaptive_bitrate::mode_from_view(""), mode_e::disabled);
  EXPECT_EQ(adaptive_bitrate::mode_from_view("WiFi"), mode_e::disabled);
}

TEST(AdaptiveBitrateModeTests, ModeRoundTripsThroughString) {
  for (auto mode : {mode_e::disabled, mode_e::wifi, mode_e::wired}) {
    EXPECT_EQ(adaptive_bitrate::mode_from_view(adaptive_bitrate::to_string(mode)), mode);
  }
}

TEST(AdaptiveBitrateProfileTests, WiredToleratesMoreLossThanWifi) {
  const auto wifi = adaptive_bitrate::profile_for(mode_e::wifi);
  const auto wired = adaptive_bitrate::profile_for(mode_e::wired);
  EXPECT_LT(wifi.loss_threshold, wired.loss_threshold);
  EXPECT_LT(wifi.recovered_loss_threshold, wired.recovered_loss_threshold);
  EXPECT_LT(wifi.frame_loss_threshold, wired.frame_loss_threshold);
  EXPECT_LT(wifi.min_fraction, wired.min_fraction);
  EXPECT_LT(wifi.decrease_factor, wired.decrease_factor);
}

TEST(AdaptiveBitrateProfileTests, RecoveredLossNeedsMoreThanUnrecoveredLoss) {
  for (const auto mode : {mode_e::wifi, mode_e::wired}) {
    const auto profile = adaptive_bitrate::profile_for(mode);
    EXPECT_GT(profile.recovered_loss_threshold, profile.loss_threshold) << adaptive_bitrate::to_string(mode);
    EXPECT_EQ(profile.frame_requests_in_a_row, 2) << adaptive_bitrate::to_string(mode);
    EXPECT_GT(profile.frame_request_startup_grace, 0ms) << adaptive_bitrate::to_string(mode);
  }
}

TEST(AdaptiveBitrateCapTests, MaxBitrateCapsRequestedBitrate) {
  EXPECT_EQ(adaptive_bitrate::capped_bitrate_kbps(30000, 20000), 20000);
  EXPECT_EQ(adaptive_bitrate::capped_bitrate_kbps(15000, 20000), 15000);
}

TEST(AdaptiveBitrateCapTests, ZeroOrNegativeMaxBitrateMeansNoCap) {
  EXPECT_EQ(adaptive_bitrate::capped_bitrate_kbps(30000, 0), 30000);
  EXPECT_EQ(adaptive_bitrate::capped_bitrate_kbps(30000, -1), 30000);
}

TEST(AdaptiveBitrateProfileTests, DisabledUsesWifiProfile) {
  const auto disabled = adaptive_bitrate::profile_for(mode_e::disabled);
  const auto wifi = adaptive_bitrate::profile_for(mode_e::wifi);
  EXPECT_EQ(disabled.loss_threshold, wifi.loss_threshold);
  EXPECT_EQ(disabled.recovered_loss_threshold, wifi.recovered_loss_threshold);
  EXPECT_EQ(disabled.window, wifi.window);
}

TEST(AdaptiveBitrateFecStatusTests, ParsesBigEndianPayload) {
  const std::array<unsigned char, adaptive_bitrate::FRAME_FEC_STATUS_SIZE> payload {
    0x00,
    0x00,
    0x01,
    0x02,  // frame index 258
    0x00,
    0x10,  // highest received sequence number 16
    0x00,
    0x0F,  // next contiguous sequence number 15
    0x00,
    0x01,  // missing before highest 1
    0x00,
    0x28,  // total data 40
    0x00,
    0x0A,  // total parity 10
    0x00,
    0x25,  // received data 37
    0x00,
    0x05,  // received parity 5
    20,  // fec percentage
    1,  // block index
    2,  // block count
  };

  auto status = adaptive_bitrate::parse_frame_fec_status(std::string_view {reinterpret_cast<const char *>(payload.data()), payload.size()});
  ASSERT_TRUE(status);
  EXPECT_EQ(status->frame_index, 258u);
  EXPECT_EQ(status->highest_received_sequence_number, 16);
  EXPECT_EQ(status->next_contiguous_sequence_number, 15);
  EXPECT_EQ(status->missing_packets_before_highest_received, 1);
  EXPECT_EQ(status->total_data_packets, 40);
  EXPECT_EQ(status->total_parity_packets, 10);
  EXPECT_EQ(status->received_data_packets, 37);
  EXPECT_EQ(status->received_parity_packets, 5);
  EXPECT_EQ(status->fec_percentage, 20);
  EXPECT_EQ(status->multi_fec_block_index, 1);
  EXPECT_EQ(status->multi_fec_block_count, 2);
  EXPECT_EQ(status->lost_data_packets(), 3u);
  EXPECT_FALSE(status->unrecoverable());
}

TEST(AdaptiveBitrateFecStatusTests, RejectsShortPayload) {
  const std::string payload(adaptive_bitrate::FRAME_FEC_STATUS_SIZE - 1, '\0');
  EXPECT_FALSE(adaptive_bitrate::parse_frame_fec_status(payload));
}

TEST(AdaptiveBitrateFecStatusTests, DetectsUnrecoverableBlock) {
  EXPECT_TRUE(make_status(40, 30, 10, 5).unrecoverable());
  EXPECT_FALSE(make_status(40, 30, 10, 10).unrecoverable());
}

TEST(AdaptiveBitrateFecStatusTests, InconsistentCountsReportNoLoss) {
  EXPECT_EQ(make_status(10, 12, 2, 2).lost_data_packets(), 0u);
}

TEST(AdaptiveBitrateControllerTests, DisabledControllerNeverReports) {
  auto now = clock::now();
  controller_t controller {mode_e::disabled, 20000, now};
  EXPECT_FALSE(controller.enabled());
  EXPECT_FALSE(lossy_window(controller, now, 500));
  EXPECT_EQ(controller.current_bitrate_kbps(), 20000);
}

TEST(AdaptiveBitrateControllerTests, ZeroCeilingIsDisabled) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 0, now};
  EXPECT_FALSE(controller.enabled());
  EXPECT_EQ(controller.min_bitrate_kbps(), 0);
  EXPECT_FALSE(controller.update(now + 1s));
}

TEST(AdaptiveBitrateControllerTests, ReportsAccessors) {
  const auto now = clock::now();
  controller_t controller {mode_e::wired, 20000, now};
  EXPECT_TRUE(controller.enabled());
  EXPECT_EQ(controller.mode(), mode_e::wired);
  EXPECT_EQ(controller.max_bitrate_kbps(), 20000);
  EXPECT_EQ(controller.min_bitrate_kbps(), 10000);
  EXPECT_EQ(controller.current_bitrate_kbps(), 20000);
}

TEST(AdaptiveBitrateControllerTests, WaitsForWindowToFinish) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  EXPECT_FALSE(controller.update(now + 499ms));
  EXPECT_TRUE(controller.update(now + 500ms));
}

TEST(AdaptiveBitrateControllerTests, CleanNetworkKeepsCeiling) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  for (int i = 0; i < 20; ++i) {
    auto report = clean_window(controller, now);
    ASSERT_TRUE(report);
    EXPECT_FALSE(report->congested);
    EXPECT_FALSE(report->changed());
    EXPECT_EQ(report->bitrate_kbps, 20000);
  }
}

TEST(AdaptiveBitrateControllerTests, WifiKeepsBitrateWhenFecRecoversTheLoss) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  auto report = lossy_window(controller, now, 40);
  ASSERT_TRUE(report);
  EXPECT_FALSE(report->congested);
  EXPECT_FALSE(report->changed());
  EXPECT_EQ(report->data_packets_sent, 1000u);
  EXPECT_EQ(report->data_packets_lost, 40u);
  EXPECT_EQ(report->data_packets_recovered, 40u);
  EXPECT_EQ(report->data_packets_unrecovered, 0u);
  EXPECT_DOUBLE_EQ(report->loss_ratio, 0.04);
  EXPECT_DOUBLE_EQ(report->recovered_loss_ratio, 0.04);
  EXPECT_DOUBLE_EQ(report->unrecovered_loss_ratio, 0.0);
  EXPECT_EQ(report->bitrate_kbps, 20000);
}

TEST(AdaptiveBitrateControllerTests, WifiDecreasesOnHeavyRecoveredLoss) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  auto report = lossy_window(controller, now, 100);
  ASSERT_TRUE(report);
  EXPECT_TRUE(report->congested);
  EXPECT_TRUE(report->recovered_loss_congestion);
  EXPECT_FALSE(report->unrecovered_loss_congestion);
  EXPECT_FALSE(report->frame_loss_congestion);
  EXPECT_EQ(report->previous_bitrate_kbps, 20000);
  EXPECT_EQ(report->bitrate_kbps, 15000);
}

TEST(AdaptiveBitrateControllerTests, WiredToleratesRecoveredLossThatWifiReactsTo) {
  auto now = clock::now();
  controller_t controller {mode_e::wired, 20000, now};
  auto report = lossy_window(controller, now, 100);
  ASSERT_TRUE(report);
  EXPECT_FALSE(report->congested);
  EXPECT_EQ(report->bitrate_kbps, 20000);
}

TEST(AdaptiveBitrateControllerTests, WifiDecreasesOnUnrecoveredLoss) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  auto report = unrecovered_window(controller, now, 40);
  ASSERT_TRUE(report);
  EXPECT_EQ(report->data_packets_unrecovered, 40u);
  EXPECT_EQ(report->data_packets_recovered, 0u);
  EXPECT_TRUE(report->unrecovered_loss_congestion);
  EXPECT_FALSE(report->recovered_loss_congestion);
  EXPECT_EQ(report->fec_frame_losses, 1);
  EXPECT_TRUE(report->congested);
  EXPECT_EQ(report->bitrate_kbps, 15000);
}

TEST(AdaptiveBitrateControllerTests, WiredIgnoresUnrecoveredLossThatWifiReactsTo) {
  auto now = clock::now();
  controller_t controller {mode_e::wired, 20000, now};
  auto report = unrecovered_window(controller, now, 40);
  ASSERT_TRUE(report);
  EXPECT_FALSE(report->unrecovered_loss_congestion);
  EXPECT_FALSE(report->frame_loss_congestion);
  EXPECT_FALSE(report->congested);
  EXPECT_EQ(report->bitrate_kbps, 20000);
}

TEST(AdaptiveBitrateControllerTests, WifiDecreasesOnSingleUnrecoverableFrame) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  controller.on_data_packets_sent(1000);
  controller.on_frame_fec_status(make_status(10, 5, 2, 1));
  now += 500ms;
  auto report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_EQ(report->frame_losses, 1);
  EXPECT_TRUE(report->frame_loss_congestion);
  EXPECT_EQ(report->bitrate_kbps, 15000);
}

TEST(AdaptiveBitrateControllerTests, SingleIdrRequestDoesNotCount) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  skip_startup_grace(controller, now);
  controller.on_data_packets_sent(1000);
  controller.on_frame_loss(now);
  now += 500ms;
  auto report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_EQ(report->frame_requests, 1);
  EXPECT_EQ(report->counted_frame_requests, 0);
  EXPECT_EQ(report->frame_losses, 0);
  EXPECT_FALSE(report->congested);

  // Nothing in the next window either: the lone request is dropped
  report = clean_window(controller, now);
  ASSERT_TRUE(report);
  EXPECT_FALSE(report->congested);
  EXPECT_EQ(report->bitrate_kbps, 20000);
}

TEST(AdaptiveBitrateControllerTests, TwoRequestsInOneWindowCount) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  skip_startup_grace(controller, now);
  controller.on_data_packets_sent(1000);
  controller.on_frame_loss(now);
  controller.on_frame_loss(now);
  now += 500ms;
  auto report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_EQ(report->counted_frame_requests, 2);
  EXPECT_TRUE(report->frame_loss_congestion);
  EXPECT_EQ(report->bitrate_kbps, 15000);
}

TEST(AdaptiveBitrateControllerTests, RequestsInConsecutiveWindowsCount) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  skip_startup_grace(controller, now);
  controller.on_data_packets_sent(1000);
  controller.on_frame_loss(now);
  now += 500ms;
  auto report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_FALSE(report->congested);

  controller.on_data_packets_sent(1000);
  controller.on_frame_loss(now);
  now += 500ms;
  report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_EQ(report->frame_requests, 1);
  EXPECT_EQ(report->counted_frame_requests, 2);
  EXPECT_TRUE(report->frame_loss_congestion);
  EXPECT_EQ(report->bitrate_kbps, 15000);
}

TEST(AdaptiveBitrateControllerTests, RequestsDuringStartupGraceAreIgnored) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  controller.on_data_packets_sent(1000);
  controller.on_frame_loss(now);
  controller.on_frame_loss(now + 100ms);
  controller.on_frame_loss(now + 200ms);
  now += 500ms;
  auto report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_EQ(report->ignored_frame_requests, 3);
  EXPECT_EQ(report->frame_requests, 0);
  EXPECT_EQ(report->frame_losses, 0);
  EXPECT_FALSE(report->congested);
  EXPECT_EQ(report->bitrate_kbps, 20000);
}

TEST(AdaptiveBitrateControllerTests, FecAndInvalidationOfSameFrameCountOnce) {
  auto now = clock::now();
  controller_t controller {mode_e::wired, 20000, now};
  skip_startup_grace(controller, now);
  controller.on_data_packets_sent(1000);
  controller.on_frame_fec_status(make_status(10, 5, 2, 1));
  controller.on_frame_loss(now);
  now += 500ms;
  auto report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_EQ(report->fec_frame_losses, 1);
  EXPECT_EQ(report->frame_losses, 1);
  EXPECT_FALSE(report->congested);
}

TEST(AdaptiveBitrateControllerTests, WiredDecreasesOnTwoFrameLosses) {
  auto now = clock::now();
  controller_t controller {mode_e::wired, 20000, now};
  controller.on_data_packets_sent(1000);
  controller.on_frame_fec_status(make_status(10, 5, 2, 1));
  controller.on_frame_fec_status(make_status(10, 5, 2, 1));
  now += 500ms;
  auto report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_EQ(report->frame_losses, 2);
  EXPECT_TRUE(report->congested);
  EXPECT_EQ(report->bitrate_kbps, 17000);
}

TEST(AdaptiveBitrateControllerTests, CooldownSpacesDecreases) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  EXPECT_EQ(lossy_window(controller, now, 100)->bitrate_kbps, 15000);
  // 500 ms after the first decrease: still inside the 1 s cooldown
  EXPECT_EQ(lossy_window(controller, now, 100)->bitrate_kbps, 15000);
  // 1 s after the first decrease: allowed again
  EXPECT_EQ(lossy_window(controller, now, 100)->bitrate_kbps, 11250);
}

TEST(AdaptiveBitrateControllerTests, NeverGoesBelowFloor) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  for (int i = 0; i < 40; ++i) {
    lossy_window(controller, now, 500);
  }
  EXPECT_EQ(controller.current_bitrate_kbps(), controller.min_bitrate_kbps());
  EXPECT_EQ(controller.min_bitrate_kbps(), 5000);
}

TEST(AdaptiveBitrateControllerTests, RecoversAfterCleanPeriod) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  ASSERT_EQ(lossy_window(controller, now, 100)->bitrate_kbps, 15000);

  // The Wi-Fi profile waits 4 s without congestion before the first increase
  for (int i = 0; i < 7; ++i) {
    EXPECT_EQ(clean_window(controller, now)->bitrate_kbps, 15000) << i;
  }
  EXPECT_EQ(clean_window(controller, now)->bitrate_kbps, 16000);

  // Then it adds 5% of the ceiling every window until it reaches the ceiling
  for (int i = 0; i < 10; ++i) {
    clean_window(controller, now);
  }
  EXPECT_EQ(controller.current_bitrate_kbps(), 20000);
}

TEST(AdaptiveBitrateControllerTests, NewCongestionRestartsCleanTimer) {
  auto now = clock::now();
  controller_t controller {mode_e::wired, 20000, now};
  skip_startup_grace(controller, now);
  controller.on_frame_loss(now);
  controller.on_frame_loss(now);
  now += 500ms;
  ASSERT_EQ(controller.update(now)->bitrate_kbps, 17000);

  clean_window(controller, now);
  clean_window(controller, now);
  clean_window(controller, now);
  // New congestion lowers the bitrate again and restarts the clean timer
  controller.on_frame_loss(now);
  controller.on_frame_loss(now);
  now += 500ms;
  auto report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_TRUE(report->congested);
  EXPECT_EQ(report->bitrate_kbps, 14450);

  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(clean_window(controller, now)->bitrate_kbps, 14450) << i;
  }
  EXPECT_EQ(clean_window(controller, now)->bitrate_kbps, 16450);
}

TEST(AdaptiveBitrateControllerTests, WindowWithoutTrafficIsClean) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  controller.on_frame_fec_status(make_status(10, 9, 2, 2));
  now += 500ms;
  auto report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_EQ(report->data_packets_sent, 0u);
  EXPECT_DOUBLE_EQ(report->loss_ratio, 0.0);
  EXPECT_FALSE(report->congested);
}

TEST(AdaptiveFecTests, FrameLimitKeepsRequestedPercentageForNormalFrames) {
  EXPECT_EQ(adaptive_bitrate::max_fec_percentage_for_frame(20, 100, 4, 255), 20);
  EXPECT_EQ(adaptive_bitrate::max_fec_percentage_for_frame(50, 680, 4, 255), 50);
}

TEST(AdaptiveFecTests, FrameLimitLowersPercentageForLargeFrames) {
  // At 46% a block holds 174 data packets, so 700 packets need 5 blocks; at 45% it holds 175 and 4 blocks fit
  EXPECT_EQ(adaptive_bitrate::max_fec_percentage_for_frame(50, 700, 4, 255), 45);
}

TEST(AdaptiveFecTests, FrameLimitReturnsZeroWhenNothingFits) {
  EXPECT_EQ(adaptive_bitrate::max_fec_percentage_for_frame(20, 1100, 4, 255), 0);
  EXPECT_EQ(adaptive_bitrate::max_fec_percentage_for_frame(-5, 10, 4, 255), 0);
}

TEST(AdaptiveFecTests, ParityNeededCountsMissingDataAndParity) {
  EXPECT_DOUBLE_EQ(make_status(100, 90, 20, 15).parity_needed_percentage(), 15.0);
  EXPECT_DOUBLE_EQ(make_status(100, 100, 20, 20).parity_needed_percentage(), 0.0);
  EXPECT_DOUBLE_EQ(make_status(0, 0, 0, 0).parity_needed_percentage(), 0.0);
}

TEST(AdaptiveFecTests, OffByDefault) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now};
  EXPECT_FALSE(controller.adaptive_fec());
  EXPECT_EQ(controller.current_fec_percentage(), 20);
  auto report = unrecovered_window(controller, now, 40);
  ASSERT_TRUE(report);
  EXPECT_FALSE(report->fec_changed());
  EXPECT_EQ(controller.current_fec_percentage(), 20);
  EXPECT_EQ(report->encoder_bitrate_kbps, report->bitrate_kbps);
}

TEST(AdaptiveFecTests, NeedsAdaptiveBitrateMode) {
  const auto now = clock::now();
  controller_t controller {mode_e::disabled, 20000, now, 20, true};
  EXPECT_FALSE(controller.adaptive_fec());
  EXPECT_EQ(controller.current_fec_percentage(), 20);
}

TEST(AdaptiveFecTests, StartsAtConfiguredPercentageWithinProfile) {
  const auto now = clock::now();
  controller_t wifi {mode_e::wifi, 20000, now, 20, true};
  EXPECT_TRUE(wifi.adaptive_fec());
  EXPECT_EQ(wifi.current_fec_percentage(), 20);
  EXPECT_EQ(wifi.base_fec_percentage(), 20);

  controller_t wired {mode_e::wired, 20000, now, 40, true};
  EXPECT_EQ(wired.current_fec_percentage(), 30);
}

TEST(AdaptiveFecTests, RisesWhenBlockUsesHalfItsParity) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now, 20, true};
  controller.on_data_packets_sent(1000);
  controller.on_frame_fec_status(make_status(100, 88, 20, 20));
  now += 500ms;
  auto report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_DOUBLE_EQ(report->worst_block_parity_needed, 12.0);
  EXPECT_TRUE(report->fec_trouble);
  EXPECT_FALSE(report->congested);
  EXPECT_EQ(report->previous_fec_percentage, 20);
  EXPECT_EQ(report->fec_percentage, 30);
  EXPECT_TRUE(report->fec_changed());
  EXPECT_EQ(controller.current_fec_percentage(), 30);
  // Video makes room for the extra parity: 20000 * 120 / 130
  EXPECT_EQ(report->bitrate_kbps, 20000);
  EXPECT_EQ(report->encoder_bitrate_kbps, 18462);
  EXPECT_TRUE(report->changed());
}

TEST(AdaptiveFecTests, JumpsToTwiceWhatTheWorstBlockNeeded) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now, 20, true};
  controller.on_data_packets_sent(1000);
  controller.on_frame_fec_status(make_status(100, 80, 20, 20));
  now += 500ms;
  auto report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_EQ(report->fec_percentage, 40);
}

TEST(AdaptiveFecTests, StopsAtProfileMaximum) {
  auto now = clock::now();
  controller_t wifi {mode_e::wifi, 20000, now, 20, true};
  controller_t wired {mode_e::wired, 20000, now, 20, true};
  auto wifi_now = now;
  auto wired_now = now;
  for (int i = 0; i < 10; ++i) {
    unrecovered_window(wifi, wifi_now, 40);
    unrecovered_window(wired, wired_now, 40);
  }
  EXPECT_EQ(wifi.current_fec_percentage(), 50);
  EXPECT_EQ(wired.current_fec_percentage(), 30);
}

TEST(AdaptiveFecTests, HoldsWhileParityIsStillUsed) {
  auto now = clock::now();
  controller_t controller {mode_e::wired, 20000, now, 20, true};
  for (int i = 0; i < 12; ++i) {
    controller.on_data_packets_sent(1000);
    // 6% needed: more than a quarter of 20%, less than half
    controller.on_frame_fec_status(make_status(100, 94, 20, 20));
    now += 500ms;
    auto report = controller.update(now);
    ASSERT_TRUE(report);
    EXPECT_FALSE(report->fec_trouble);
    EXPECT_EQ(report->fec_percentage, 20) << i;
  }
}

TEST(AdaptiveFecTests, LowersToMinimumOnCleanNetwork) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now, 20, true};
  controller.on_data_packets_sent(1000);
  controller.on_frame_fec_status(make_status(100, 88, 20, 20));
  now += 500ms;
  ASSERT_EQ(controller.update(now)->fec_percentage, 30);

  // The Wi-Fi profile waits 4 s without trouble before the first decrease
  for (int i = 0; i < 7; ++i) {
    EXPECT_EQ(clean_window(controller, now)->fec_percentage, 30) << i;
  }
  auto report = clean_window(controller, now);
  EXPECT_EQ(report->fec_percentage, 25);
  EXPECT_EQ(report->encoder_bitrate_kbps, 19200);

  // Then 5 points per second, down to 10%
  EXPECT_EQ(clean_window(controller, now)->fec_percentage, 25);
  report = clean_window(controller, now);
  EXPECT_EQ(report->fec_percentage, 20);
  EXPECT_EQ(report->encoder_bitrate_kbps, 20000);
  for (int i = 0; i < 20; ++i) {
    report = clean_window(controller, now);
  }
  EXPECT_EQ(report->fec_percentage, 10);
  // Less FEC than the start saves bandwidth; the video bitrate stays at the ceiling
  EXPECT_EQ(report->encoder_bitrate_kbps, 20000);
}

TEST(AdaptiveFecTests, RisesFromZeroOnAnyLoss) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now, 0, true};
  controller.on_data_packets_sent(1000);
  controller.on_frame_fec_status(make_status(100, 95, 0, 0));
  now += 500ms;
  auto report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_TRUE(report->fec_trouble);
  EXPECT_EQ(report->fec_percentage, 10);
  // The lost frame also lowers the target to 15000, which is below the FEC budget of 20000 * 100 / 110
  EXPECT_EQ(report->bitrate_kbps, 15000);
  EXPECT_EQ(report->encoder_bitrate_kbps, 15000);
}

TEST(AdaptiveFecTests, EncoderBitrateUsesLowerOfTargetAndFecBudget) {
  auto now = clock::now();
  controller_t controller {mode_e::wifi, 20000, now, 20, true};
  // Heavy recovered loss lowers the target to 15000 and raises FEC to 30%
  controller.on_data_packets_sent(1000);
  controller.on_frame_fec_status(make_status(1000, 880, 200, 200));
  now += 500ms;
  auto report = controller.update(now);
  ASSERT_TRUE(report);
  EXPECT_TRUE(report->congested);
  EXPECT_EQ(report->bitrate_kbps, 15000);
  EXPECT_EQ(report->fec_percentage, 30);
  EXPECT_EQ(report->encoder_bitrate_kbps, 15000);
}
