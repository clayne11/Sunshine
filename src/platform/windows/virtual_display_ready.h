/**
 * @file src/platform/windows/virtual_display_ready.h
 * @brief Synchronize Windows virtual monitor changes with encoder probing.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>

namespace platf::windows_virtual_display {
  /**
   * @brief Wait for the owned output to appear as active in the encoder's device list.
   * @param resolve Resolve the owned source again after each topology change.
   * @param enumerate Read the display list including active mode information.
   * @param pause Wait between polls without holding any display locks.
   * @return True only when the active device matches the current virtual source.
   */
  template<class Resolve, class Enumerate, class Pause>
  bool wait_until_active(Resolve resolve, Enumerate enumerate, Pause pause) {
    using namespace std::chrono_literals;
    // No fixed delay on the fast path. Bound the total sleep to 1.575 seconds.
    for (const auto delay : {0ms, 25ms, 50ms, 100ms, 200ms, 300ms, 300ms, 300ms, 300ms}) {
      if (delay.count()) {
        pause(delay);
      }
      const auto &devices = enumerate();
      const auto source = resolve();
      if (!source) {
        return false;
      }
      if (!source->empty() && std::ranges::any_of(devices, [&source](const auto &device) {
            return device.m_info && device.m_display_name == *source;
          })) {
        return true;
      }
    }
    return false;
  }
}  // namespace platf::windows_virtual_display
