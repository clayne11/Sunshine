/**
 * @file tests/unit/test_macos_virtual_display_config.cpp
 * @brief Validate virtual-display requests without touching the desktop.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <string>
#include <vector>

// local includes
#include "src/config.h"
#include "src/display_device.h"
#include "src/nvhttp.h"
#include "src/rtsp.h"

TEST(NvHttpDisplayPreparation, OnlyJoinsTheSameRunningAppOnAnActiveVirtualDisplay) {
  EXPECT_TRUE(nvhttp::can_join_running_app(true, true, 7, 7));
  EXPECT_FALSE(nvhttp::can_join_running_app(false, true, 7, 7));
  EXPECT_FALSE(nvhttp::can_join_running_app(true, false, 7, 7));
  EXPECT_FALSE(nvhttp::can_join_running_app(true, true, 7, 8));
  EXPECT_FALSE(nvhttp::can_join_running_app(true, true, 0, 0));
}

#ifdef __APPLE__
TEST(MacOSVirtualDisplayConfig, MissingDisplayRejectsGuestAndRetry) {
  rtsp_stream::launch_session_t session {};
  session.client_cert = "paired";
  session.width = 2420;
  session.height = 1668;
  session.fps = 60;
  EXPECT_FALSE(display_device::can_reuse_virtual_display(session));
  EXPECT_FALSE(display_device::can_retry_virtual_display(session));
}
#endif

TEST(MacOSVirtualDisplayConfig, DisabledFeatureDoesNotCreateDisplay) {
  config::video_t video_config {};
  rtsp_stream::launch_session_t session {};
  // Disabled must remain a no-op even for absent session dimensions.
  EXPECT_TRUE(display_device::create_virtual_display(video_config, session));
}

TEST(MacOSVirtualDisplayConfig, RejectsInvalidModesBeforeChangingDisplays) {
  config::video_t video_config {};
  video_config.virtual_display = true;
  video_config.virtual_display_exclusive = true;
  const int invalid_modes[][3] = {
    {0, 1668, 60},
    {-1, 1668, 60},
    {2420, 0, 60},
    {2420, -1, 60},
    {16385, 1668, 60},
    {2420, 16385, 60},
    {2420, 1668, 0},
    {2420, 1668, -1},
    {2420, 1668, 241}
  };
  for (const auto &mode : invalid_modes) {
    rtsp_stream::launch_session_t session {};
    session.width = mode[0];
    session.height = mode[1];
    session.fps = mode[2];
    EXPECT_FALSE(display_device::create_virtual_display(video_config, session))
      << mode[0] << 'x' << mode[1] << '@' << mode[2];
  }
}

TEST(NvHttpDisplayPreparation, CreatesVirtualDisplayBeforeEncoderProbe) {
  std::vector<std::string> operations;

  EXPECT_TRUE(nvhttp::test_support::prepare_display_and_encoders(true, [&]() {
    operations.emplace_back("configure");
  },
                                                                 [&]() {
                                                                   operations.emplace_back("create");
                                                                   return true;
                                                                 },
                                                                 [&]() {
                                                                   operations.emplace_back("probe");
                                                                   return 0;
                                                                 }));
  EXPECT_EQ(operations, (std::vector<std::string> {"configure", "create", "probe"}));
}

TEST(NvHttpDisplayPreparation, StopsBeforeProbeWhenVirtualDisplayCreationFails) {
  std::vector<std::string> operations;

  EXPECT_FALSE(nvhttp::test_support::prepare_display_and_encoders(true, [&]() {
    operations.emplace_back("configure");
  },
                                                                  [&]() {
                                                                    operations.emplace_back("create");
                                                                    return false;
                                                                  },
                                                                  [&]() {
                                                                    operations.emplace_back("probe");
                                                                    return 0;
                                                                  }));
  EXPECT_EQ(operations, (std::vector<std::string> {"configure", "create"}));
}

TEST(NvHttpDisplayPreparation, PropagatesEncoderProbeFailureAfterVirtualDisplayCreation) {
  std::vector<std::string> operations;

  EXPECT_FALSE(nvhttp::test_support::prepare_display_and_encoders(true, [&]() {
    operations.emplace_back("configure");
  },
                                                                  [&]() {
                                                                    operations.emplace_back("create");
                                                                    return true;
                                                                  },
                                                                  [&]() {
                                                                    operations.emplace_back("probe");
                                                                    return -1;
                                                                  }));
  EXPECT_EQ(operations, (std::vector<std::string> {"configure", "create", "probe"}));
}

TEST(NvHttpDisplayPreparation, LeavesPhysicalDisplayOrderingUnchanged) {
  std::vector<std::string> operations;

  EXPECT_TRUE(nvhttp::test_support::prepare_display_and_encoders(false, [&]() {
    operations.emplace_back("configure");
  },
                                                                 [&]() {
                                                                   operations.emplace_back("create");
                                                                   return false;
                                                                 },
                                                                 [&]() {
                                                                   operations.emplace_back("probe");
                                                                   return 0;
                                                                 }));
  EXPECT_EQ(operations, (std::vector<std::string> {"configure", "probe"}));
}
