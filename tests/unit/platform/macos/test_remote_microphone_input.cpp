/**
 * @file tests/unit/platform/macos/test_remote_microphone_input.cpp
 * @brief Exercise the macOS input selection policy without changing a real device.
 */
// test includes
#include "../../../tests_common.h"

// standard includes
#include <cstdint>

// local includes
#include <src/platform/macos/remote_microphone_sink.h>

namespace {
  /** @brief Simulated Core Audio defaults with independently failing writes. */
  struct inputs_t {
    std::uint32_t current {1};  ///< Zero models an unavailable default.
    bool writable {true};  ///< Whether the next selection can succeed.
    int changes {};  ///< Selection attempts, including failed changes.
    platf::remote_microphone::detail::input_override_t route;  ///< State of one forwarding session.

    /** @brief Attempt an input switch. */
    bool set(std::uint32_t id) {
      ++changes;
      if (writable) {
        current = id;
      }
      return writable;
    }

    /** @brief Simulate an activated microphone receiver. */
    bool start(std::uint32_t target = 2) {
      return route.select(target, [this] {
        return current;
      },
                          [this](auto id) {
                            return set(id);
                          });
    }

    /** @brief Simulate receiver teardown on disconnect. */
    bool stop() {
      return route.restore([this] {
        return current;
      },
                           [this](auto id) {
                             return set(id);
                           });
    }
  };
}  // namespace

/** @brief An active stream owns exactly one change and restores the pre-stream default. */
TEST(MacRemoteMicrophoneInput, SwitchesAndRestoresAcrossReconnects) {
  inputs_t inputs;
  ASSERT_TRUE(inputs.start());
  EXPECT_EQ(inputs.current, 2U);
  EXPECT_FALSE(inputs.start(3));
  EXPECT_TRUE(inputs.stop());
  EXPECT_EQ(inputs.current, 1U);
  EXPECT_FALSE(inputs.stop());
  inputs.current = 4;
  ASSERT_TRUE(inputs.start());
  EXPECT_TRUE(inputs.stop());
  EXPECT_EQ(inputs.current, 4U);
  EXPECT_EQ(inputs.changes, 4);
}

/** @brief Teardown leaves a manual replacement or an unavailable default alone. */
TEST(MacRemoteMicrophoneInput, RespectsManualAndMissingInputs) {
  for (const auto replacement : {0U, 3U}) {
    inputs_t inputs;
    ASSERT_TRUE(inputs.start());
    inputs.current = replacement;
    EXPECT_FALSE(inputs.stop());
    EXPECT_EQ(inputs.current, replacement);
    EXPECT_EQ(inputs.changes, 1);
  }
}

/** @brief No changes are made for unavailable, already selected or cancelled routes. */
TEST(MacRemoteMicrophoneInput, DoesNotClaimUnchangedInputs) {
  inputs_t inputs;
  EXPECT_FALSE(inputs.stop());
  EXPECT_FALSE(inputs.start(0));
  EXPECT_FALSE(inputs.start(1));
  inputs.current = 0;
  EXPECT_FALSE(inputs.start());
  EXPECT_FALSE(inputs.stop());
  EXPECT_EQ(inputs.changes, 0);
}

/** @brief A failed selection cannot undo a subsequent manual change. */
TEST(MacRemoteMicrophoneInput, FailedSelectionDoesNotAcquireOwnership) {
  inputs_t inputs;
  inputs.writable = false;
  EXPECT_FALSE(inputs.start());
  inputs.current = 2;
  inputs.writable = true;
  EXPECT_FALSE(inputs.stop());
  EXPECT_EQ(inputs.current, 2U);
  EXPECT_EQ(inputs.changes, 1);
}

/** @brief A missing original input must never cause a different fallback to be selected. */
TEST(MacRemoteMicrophoneInput, FailedRestorationIsNotReplayed) {
  inputs_t inputs;
  ASSERT_TRUE(inputs.start());
  inputs.writable = false;
  EXPECT_FALSE(inputs.stop());
  inputs.writable = true;
  EXPECT_FALSE(inputs.stop());
  EXPECT_EQ(inputs.current, 2U);
  EXPECT_EQ(inputs.changes, 2);
}
