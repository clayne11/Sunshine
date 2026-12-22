/**
 * @file tests/unit/test_virtual_display_ownership.cpp
 * @brief Test pure virtual-display launch ownership transitions.
 */
// test includes
#include "../tests_common.h"

// local includes
#include "src/display_device.h"
#include "src/rtsp.h"

#ifdef __APPLE__
  // standard includes
  #include <atomic>
  #include <chrono>
  #include <future>

  // local includes
  #include "src/platform/macos/display_cleanup.h"

TEST(VirtualDisplayOwnership, QuitReturnsWhileRestoringAndNextLaunchWaitsForCleanup) {
  using namespace std::chrono_literals;
  platf::macos::display_cleanup_t cleanup;
  std::promise<void> release;
  std::atomic_int calls {0};
  EXPECT_FALSE(cleanup.pending());
  cleanup.drain();
  auto quit = std::async(std::launch::async, [&] {
    cleanup.request([&] {
      ++calls;
      release.get_future().wait();
    });
    cleanup.request([&] {
      ++calls;
    });
    return cleanup.pending();
  });
  const auto status = quit.wait_for(2s);
  if (status != std::future_status::ready) {
    release.set_value();
    FAIL() << "Quit waited for monitor restoration";
  }
  EXPECT_TRUE(quit.get());
  auto next_launch = std::async(std::launch::async, [&] {
    cleanup.drain();
  });
  EXPECT_EQ(next_launch.wait_for(50ms), std::future_status::timeout);
  release.set_value();
  next_launch.get();
  EXPECT_EQ(calls.load(), 1);
  EXPECT_FALSE(cleanup.pending());
  cleanup.request([&] {
    ++calls;
  });
  cleanup.drain();
  EXPECT_EQ(calls.load(), 2);
}
#endif

#ifdef _WIN32
  // standard includes
  #include <cstdlib>
  #include <memory>
  #include <tuple>

  // local includes
  #include "src/config.h"
  #include "src/platform/common.h"
  #include "src/platform/windows/utf_utils.h"
  #include "src/platform/windows/virtual_display.h"
  #include "src/platform/windows/virtual_display_ready.h"
  #include "src/utility.h"
  #include "src/video.h"

  // platform includes
  #include <windows.h>

namespace platf::dxgi {
  /** @brief Initialize Windows capture shaders before the hardware capture test. */
  int init();
}  // namespace platf::dxgi
#endif

TEST(VirtualDisplayOwnership, RejectsInvalidAndCompetingOwners) {
  display_device::virtual_display_ownership_t ownership;

  EXPECT_FALSE(ownership.reserve(0));
  EXPECT_TRUE(ownership.reserve(41));
  EXPECT_TRUE(ownership.reserve(41));
  EXPECT_FALSE(ownership.reserve(42));
}

TEST(VirtualDisplayOwnership, OnlyOwnerCanMarkCreatedAndRelease) {
  display_device::virtual_display_ownership_t ownership;

  ASSERT_TRUE(ownership.reserve(41));
  EXPECT_FALSE(ownership.mark_created(42, "client-a", 2420, 1668, 30));
  EXPECT_FALSE(ownership.is_created_by(41));
  EXPECT_TRUE(ownership.mark_created(41, "client-a", 2420, 1668, 30));
  EXPECT_TRUE(ownership.is_created_by(41));
  EXPECT_TRUE(ownership.matches("client-a", 2420, 1668, 30));
  EXPECT_FALSE(ownership.matches("client-b", 2420, 1668, 30));
  EXPECT_FALSE(ownership.matches("client-a", 1920, 1080, 60));
  EXPECT_FALSE(ownership.is_created_by(42));
  EXPECT_FALSE(ownership.release(42));
  EXPECT_TRUE(ownership.is_created_by(41));
  EXPECT_TRUE(ownership.release(41));
  EXPECT_FALSE(ownership.is_created_by(41));
  EXPECT_TRUE(ownership.reserve(42));
}

TEST(VirtualDisplayOwnership, ForcedResetClearsReservationAndCreatedState) {
  display_device::virtual_display_ownership_t ownership;

  ASSERT_TRUE(ownership.reserve(41));
  ASSERT_TRUE(ownership.mark_created(41, "client-a", 2420, 1668, 30));
  ownership.reset();

  EXPECT_FALSE(ownership.is_created_by(41));
  EXPECT_FALSE(ownership.matches("client-a", 2420, 1668, 30));
  EXPECT_TRUE(ownership.reserve(42));
}

TEST(VirtualDisplayOwnership, PairedGuestSharesActiveDisplayWithoutTakingOwnership) {
  display_device::virtual_display_ownership_t ownership;
  rtsp_stream::launch_session_t guest {};
  guest.id = 42;
  guest.client_cert = "tv";
  guest.width = 2420;
  guest.height = 1668;
  guest.fps = 60;
  ASSERT_TRUE(ownership.reserve(41));
  EXPECT_FALSE(ownership.can_share(guest));
  ASSERT_TRUE(ownership.mark_created(41, "tablet", 2420, 1668, 60));
  EXPECT_TRUE(ownership.can_share(guest));
  guest.width = 1920;
  guest.height = 1080;
  guest.fps = 30;
  EXPECT_TRUE(ownership.can_share(guest));
  EXPECT_FALSE(ownership.release(guest.id));
  EXPECT_TRUE(ownership.matches("tablet", 2420, 1668, 60));
  guest.client_cert.clear();
  EXPECT_FALSE(ownership.can_share(guest));
  ASSERT_TRUE(ownership.release(41));
  guest.client_cert = "tv";
  EXPECT_FALSE(ownership.can_share(guest));
}

TEST(VirtualDisplayOwnership, MatchesExactCreatorIdentityAndMode) {
  display_device::virtual_display_ownership_t ownership;

  ASSERT_TRUE(ownership.reserve(41));
  ASSERT_TRUE(ownership.mark_created(41, "client-a", 2420, 1668, 30));

  EXPECT_TRUE(ownership.matches("client-a", 2420, 1668, 30));
  EXPECT_FALSE(ownership.matches("client-b", 2420, 1668, 30));
  EXPECT_FALSE(ownership.matches("client-a", 1920, 1668, 30));
  EXPECT_FALSE(ownership.matches("client-a", 2420, 1080, 30));
  EXPECT_FALSE(ownership.matches("client-a", 2420, 1668, 60));
}

#ifdef _WIN32
TEST(WindowsVirtualDisplay, SeparatesPairedClientIdentities) {
  using platf::windows_virtual_display::client_identity;
  EXPECT_EQ(client_identity("pairing-certificate-a"), client_identity("pairing-certificate-a"));
  EXPECT_NE(client_identity("pairing-certificate-a"), client_identity("pairing-certificate-b"));
}

TEST(WindowsVirtualDisplay, ProbesImmediatelyWhenOwnedSourceIsActive) {
  display_device::EnumeratedDeviceList devices(1);
  devices.front().m_display_name = "virtual";
  devices.front().m_info.emplace();
  EXPECT_TRUE(platf::windows_virtual_display::wait_until_active([] {
    return std::optional<std::string>("virtual");
  },
                                                                [&] {
                                                                  return devices;
                                                                },
                                                                [](auto) {
                                                                  ADD_FAILURE() << "Unexpected wait on a ready display";
                                                                }));
}

TEST(WindowsVirtualDisplay, WaitsForActiveOwnedSourceAcrossTopologyChanges) {
  int polls = 0;
  int pauses = 0;
  EXPECT_TRUE(platf::windows_virtual_display::wait_until_active([&] {
    return std::optional<std::string>(polls < 4 ? "old" : "new");
  },
                                                                [&] {
                                                                  display_device::EnumeratedDeviceList devices;
                                                                  if (++polls > 1) {
                                                                    devices.resize(2);
                                                                    devices[0].m_display_name = "physical";
                                                                    devices[1].m_display_name = "new";
                                                                    if (polls >= 3) {
                                                                      devices[0].m_info.emplace();
                                                                    }
                                                                    if (polls >= 4) {
                                                                      devices[1].m_info.emplace();
                                                                    }
                                                                  }
                                                                  return devices;
                                                                },
                                                                [&](auto) {
                                                                  ++pauses;
                                                                }));
  EXPECT_EQ(polls, 4);
  EXPECT_EQ(pauses, 3);
}

TEST(WindowsVirtualDisplay, BoundsWaitAndNeverSubstitutesPhysicalOutput) {
  std::chrono::milliseconds waited {};
  display_device::EnumeratedDeviceList devices(1);
  devices.front().m_display_name = "physical";
  devices.front().m_info.emplace();
  EXPECT_FALSE(platf::windows_virtual_display::wait_until_active([] {
    return std::optional<std::string>("virtual");
  },
                                                                 [&] {
                                                                   return devices;
                                                                 },
                                                                 [&](auto delay) {
                                                                   waited += delay;
                                                                 }));
  EXPECT_EQ(waited.count(), 1575);
  EXPECT_FALSE(platf::windows_virtual_display::wait_until_active([] {
    return std::optional<std::string> {};
  },
                                                                 [&] {
                                                                   return devices;
                                                                 },
                                                                 [](auto) {
                                                                   ADD_FAILURE() << "Monitor was already released";
                                                                 }));
}

TEST(WindowsVirtualDisplay, RetryIdentityIsStableAndIsolatedByModeAndClient) {
  using namespace platf::windows_virtual_display;
  rtsp_stream::launch_session_t client {};
  client.client_cert = "test-a";
  client.width = 2420;
  client.height = 1668;
  client.fps = 60;
  const auto retry = mode_identity(client);
  EXPECT_NE(retry, client_identity(client.client_cert));
  EXPECT_EQ(retry, mode_identity(client));
  client.fps = 120;
  EXPECT_NE(retry, mode_identity(client));
  client.fps = 60;
  client.width = 1920;
  EXPECT_NE(retry, mode_identity(client));
  client.width = 2420;
  client.client_cert = "test-b";
  EXPECT_NE(retry, mode_identity(client));
}

TEST(WindowsVirtualDisplay, OnlyScalesAnIndependentLiveDisplayOnFinalAttempt) {
  using platf::windows_virtual_display::can_scale_virtual_source;
  EXPECT_FALSE(can_scale_virtual_source(true, 1920, 1080, false));
  EXPECT_FALSE(can_scale_virtual_source(false, 1920, 1080, true));
  EXPECT_FALSE(can_scale_virtual_source(true, 0, 1080, true));
  EXPECT_FALSE(can_scale_virtual_source(true, 1920, 0, true));
  EXPECT_TRUE(can_scale_virtual_source(true, 1920, 1080, true));
}

TEST(WindowsVirtualDisplay, RejectsInvalidModeAndUnpairedLaunch) {
  config::video_t video {};
  video.virtual_display = true;
  rtsp_stream::launch_session_t session {};
  session.id = 41;
  EXPECT_FALSE(display_device::create_virtual_display(video, session));
  session.width = 1920;
  session.height = 1080;
  session.fps = 60;
  EXPECT_FALSE(display_device::create_virtual_display(video, session));
  EXPECT_FALSE(display_device::can_reuse_virtual_display(session));
  EXPECT_FALSE(display_device::virtual_display_capture_name());
}

TEST(WindowsVirtualDisplay, CreatesAndRecreatesClientModesWithInstalledDriver) {
  if (std::getenv("SUNSHINE_TEST_SUDOVDA") == nullptr) {
    GTEST_SKIP() << "Requires an idle Windows host with SudoVDA installed.";
  }
  ASSERT_EQ(platf::dxgi::init(), 0);
  config::video_t video {};
  video.virtual_display = true;
  auto cleanup = util::fail_guard([] {
    display_device::destroy_virtual_display();
  });
  // Reuse the same monitor at a new resolution, then at a new refresh rate.
  for (const auto &[width, height, fps] : {std::tuple {2266, 1488, 60}, std::tuple {1920, 1080, 120}, std::tuple {2420, 1668, 60}, std::tuple {2420, 1668, 60}, std::tuple {1920, 1080, 60}}) {
    rtsp_stream::launch_session_t client {};
    client.id = width;
    client.client_cert = "mode-switch-test";
    // Optionally reproduce a Windows display configuration cached for a real paired monitor.
    if (const auto *certificate = std::getenv("SUNSHINE_TEST_SUDOVDA_CERT"); certificate && width == 2420) {
      client.client_cert = certificate;
    }
    client.width = width;
    client.height = height;
    client.fps = fps;

    ASSERT_TRUE(display_device::reserve_virtual_display(video, client.id));
    ASSERT_TRUE(display_device::create_virtual_display(video, client));
    ASSERT_TRUE(display_device::can_reuse_virtual_display(client));
    ASSERT_TRUE(display_device::virtual_display_capture_name());

    const auto guest_launch = std::make_shared<rtsp_stream::launch_session_t>();
    auto &guest = *guest_launch;
    guest.id = client.id + 1;
    guest.client_cert = "other-paired-client";
    guest.width = 1280;
    guest.height = 720;
    guest.fps = 30;
    const auto shared_capture = display_device::virtual_display_capture_name();
    EXPECT_TRUE(display_device::can_reuse_virtual_display(guest));
    EXPECT_FALSE(display_device::reserve_virtual_display(video, guest.id));
    EXPECT_FALSE(display_device::destroy_virtual_display(guest.id));
    EXPECT_EQ(display_device::virtual_display_capture_name(), shared_capture);
    {
      auto clear_guest = util::fail_guard([&guest] {
        rtsp_stream::launch_session_clear(guest.id);
      });
      ASSERT_TRUE(rtsp_stream::launch_session_raise(guest_launch));
      EXPECT_TRUE(rtsp_stream::pending_launch_can_reuse_virtual_display());
    }
    guest.client_cert.clear();
    EXPECT_FALSE(display_device::can_reuse_virtual_display(guest));
    const auto source = utf_utils::from_utf8(*display_device::virtual_display_capture_name());
    DEVMODEW mode {};
    mode.dmSize = sizeof(mode);
    ASSERT_TRUE(EnumDisplaySettingsW(source.c_str(), ENUM_CURRENT_SETTINGS, &mode));
    EXPECT_EQ(mode.dmPelsWidth, client.width);
    EXPECT_EQ(mode.dmPelsHeight, client.height);
    EXPECT_TRUE(mode.dmDisplayFrequency == fps || mode.dmDisplayFrequency + 1 == fps);
    video::config_t capture_config {};
    capture_config.width = width;
    capture_config.height = height;
    capture_config.framerate = fps;
    auto capture = platf::display(platf::mem_type_e::dxgi, display_device::map_output_name(""), capture_config);
    ASSERT_TRUE(capture);
    EXPECT_EQ(capture->width, width);
    EXPECT_EQ(capture->height, height);
    capture.reset();
    EXPECT_TRUE(display_device::destroy_virtual_display(client.id));
    EXPECT_FALSE(display_device::virtual_display_capture_name());
  }
}
#endif
