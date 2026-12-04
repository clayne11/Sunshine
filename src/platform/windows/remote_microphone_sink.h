/**
 * @file src/platform/windows/remote_microphone_sink.h
 * @brief Windows WASAPI render sink for the encrypted client microphone receiver.
 */
#pragma once

#include <cstdint>
#include <span>
#include <string>

namespace remote_microphone::detail {
  class sink_mailbox_t;
}

namespace platf::audio {
  namespace detail {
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
   * @param endpoint_id Exact MMDevice render endpoint ID.
   * @param mailbox Session frame mailbox and cancellation state.
   * @param port Bound UDP port, for logging once the sink is ready.
   */
  void run_remote_microphone_sink(const std::string &endpoint_id, remote_microphone::detail::sink_mailbox_t &mailbox, std::uint16_t port);
}  // namespace platf::audio
