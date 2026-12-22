/**
 * @file src/platform/macos/system_audio_capture.h
 * @brief Keep blocking Core Audio device operations independent of stream shutdown.
 */
#pragma once

// standard includes
#include <functional>
#include <memory>

// local includes
#include "src/platform/common.h"

namespace platf {
  /**
   * @brief Open a system tap without tying its lifetime to a session worker.
   * @param open Factory owning all of its arguments, including the requested audio format.
   * @return Capture source that reports timeouts while the device is opening.
   */
  std::unique_ptr<mic_t> open_system_audio_capture(std::function<std::unique_ptr<mic_t>()> open);
}  // namespace platf
