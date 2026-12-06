/**
 * @file src/platform/windows/remote_microphone_sink.h
 * @brief Windows WASAPI render sink for the encrypted client microphone receiver.
 */
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>

namespace remote_microphone::detail {
  class sink_mailbox_t;
}

namespace platf::audio {
  inline constexpr auto remote_microphone_helper_argument = "--vb-cable-default-mic";  ///< Internal desktop-user helper option.

  /**
   * @brief Select the forwarded microphone until the host closes an inherited pipe.
   * @param pipe_argument Decimal Windows pipe handle.
   * @return Zero on success.
   */
  int run_remote_microphone_input_helper(const char *pipe_argument);

  namespace detail {
    using input_roles_t = std::array<std::wstring, 3>;  ///< Windows console, multimedia and communications capture defaults.

    /**
     * @brief Switch available capture defaults and restore roles still owned by the forwarded mic.
     * @param target Capture endpoint ID of the forwarded microphone.
     * @param read_defaults Reads all current capture defaults.
     * @param set_default Changes a single capture default and reports success.
     * @param wait_for_disconnect Waits for the host to release the microphone.
     * @return True when all attempted changes succeed.
     */
    bool with_remote_microphone_default(
      const std::wstring &target,
      const std::function<input_roles_t()> &read_defaults,
      const std::function<bool(std::size_t, const std::wstring &)> &set_default,
      const std::function<void()> &wait_for_disconnect
    );

    /**
     * @brief Duplicate mono microphone samples into interleaved left and right channels.
     *
     * @param mono Source samples.
     * @param stereo Destination with space for two samples per input sample.
     */
    void interleave_microphone_pcm(std::span<const std::int16_t> mono, std::int16_t *stereo);
  }  // namespace detail

  /**
   * @brief Deliver decoded microphone audio to an explicitly selected WASAPI render endpoint.
   *
   * @param endpoint_id Exact MMDevice render endpoint ID or the managed vb_cable route.
   * @param mailbox Session frame mailbox and cancellation state.
   * @param port Bound UDP port, for logging once the sink is ready.
   */
  void run_remote_microphone_sink(const std::string &endpoint_id, remote_microphone::detail::sink_mailbox_t &mailbox, std::uint16_t port);
}  // namespace platf::audio
