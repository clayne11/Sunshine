/**
 * @file src/platform/windows/virtual_display.h
 * @brief Session-owned Windows virtual displays.
 */
#pragma once

#include "src/crypto.h"

#include <memory>
#include <string>

namespace rtsp_stream {
  struct launch_session_t;
}

namespace platf::windows_virtual_display {
  /**
   * @brief An active virtual monitor and its driver resources.
   */
  class display_t {
  public:
    virtual ~display_t() = default;

    /**
     * @brief Resolve the current Windows capture name of the owned monitor.
     * @return The GDI device name, or an empty string if the target is unavailable.
     */
    virtual std::string name() const = 0;
  };

  /**
   * @brief Derive a monitor identity from an authenticated pairing certificate.
   * @param certificate Paired client's certificate.
   * @return Stable identity bytes used for the driver GUID and monitor serial.
   */
  crypto::sha256_t client_identity(std::string_view certificate);

  /** @brief Derive a second stable monitor identity isolated from other modes of this client. */
  crypto::sha256_t mode_identity(const rtsp_stream::launch_session_t &session);

  /** @brief Allow scaling only from a live, independent source after exact mode negotiation fails. */
  constexpr bool can_scale_virtual_source(bool independent, unsigned width, unsigned height, bool final_attempt) {
    return final_attempt && independent && width > 0 && height > 0;
  }

  /**
   * @brief Create and configure a SudoVDA monitor for the client's requested mode.
   * @param session Paired launch with a validated resolution and frame rate.
   * @return The owned virtual display, or nullptr on failure.
   */
  std::unique_ptr<display_t> create(const rtsp_stream::launch_session_t &session);
}  // namespace platf::windows_virtual_display
