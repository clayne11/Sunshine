/**
 * @file src/platform/macos/display_cleanup.h
 * @brief Serialize display restoration with the next launch without holding up the quit response.
 */
#pragma once

// standard includes
#include <chrono>
#include <future>
#include <utility>

namespace platf::macos {
  /**
   * @brief Own the outstanding native display teardown. Callers serialize access with the display mutex.
   */
  class display_cleanup_t {
  public:
    /**
     * @brief Start one restoration for overlapping session, app and RTSP cleanup requests.
     * @param restore Native cleanup operation independent of session state.
     */
    template<class F>
    void request(F restore) {
      if (!pending()) {
        worker_ = std::async(std::launch::async, std::move(restore));
      }
    }

    /**
     * @brief Check whether a previous display is still being restored.
     * @return True until the native cleanup finishes.
     */
    [[nodiscard]] bool pending() const {
      return worker_.valid() && worker_.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
    }

    /** @brief Finish restoration before creating a new display or shutting down the host. */
    void drain() {
      if (worker_.valid()) {
        worker_.get();
      }
    }

  private:
    std::future<void> worker_;  ///< Native cleanup, bounded by the display helper's stop deadline.
  };
}  // namespace platf::macos
