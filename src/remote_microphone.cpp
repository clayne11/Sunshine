/**
 * @file src/remote_microphone.cpp
 * @brief Encrypted VoidLink microphone reception and bounded-jitter playout.
 */

#include "remote_microphone.h"

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <sstream>
#include <string_view>
#include <thread>
#include <utility>

// lib includes
#include <boost/asio.hpp>
#include <boost/endian/conversion.hpp>
#include <opus/opus.h>

// local includes
#include "config.h"
#include "logging.h"
#include "network.h"
#include "platform/common.h"
#include "remote_microphone_diagnostics.h"
#include "utility.h"

#ifdef __APPLE__
  #include "platform/macos/remote_microphone_sink.h"
#elif defined(_WIN32)
  #include "platform/windows/remote_microphone_sink.h"
#endif

using namespace std::chrono_literals;
using namespace std::literals;

namespace remote_microphone {
  namespace {
    constexpr std::size_t header_size = 12;
    constexpr std::size_t max_datagram_size = 1400;
    constexpr std::uint8_t packet_type_opus = 0x61;
    constexpr std::uint32_t packet_magic = 0x12345678;
    constexpr std::size_t jitter_frames = 2;
    constexpr std::size_t max_buffered_packets = 4;
    constexpr std::int64_t max_late_packets = 4;
    constexpr std::int64_t max_forward_packets = 8;
    constexpr std::size_t max_consecutive_plc_frames = 2;
    constexpr std::size_t sink_mailbox_frames = 1;
    constexpr auto sink_handoff_grace = 500ms;  ///< Maximum wait for normal sink disposal during reconnect.
    constexpr auto sink_handoff_poll_interval = 5ms;  ///< Poll interval while the previous sink worker exits.
    constexpr auto initial_diagnostics_interval = 10s;  ///< Receiver reporting interval during the first minute.
    constexpr auto steady_diagnostics_interval = 30s;  ///< Receiver reporting interval after the first minute.
    constexpr auto initial_diagnostics_period = 60s;  ///< Duration of more frequent receiver reporting.

    std::mutex owner_mutex;  ///< Serializes single-owner admission and release.
    std::uint32_t owner_session_id {};  ///< Session currently permitted to receive microphone data.

    /**
     * @brief Destroy an Opus decoder.
     */
    struct opus_decoder_deleter_t {
      /**
       * @brief Release the decoder when present.
       * @param decoder Decoder allocated by libopus.
       */
      void operator()(OpusDecoder *decoder) const noexcept {
        if (decoder) {
          opus_decoder_destroy(decoder);
        }
      }
    };

    using opus_decoder_t = std::unique_ptr<OpusDecoder, opus_decoder_deleter_t>;

    /**
     * @brief Return signed wrap-aware distance between two 16-bit sequences.
     * @param newer Candidate sequence.
     * @param older Current maximum sequence.
     * @return Positive for a forward packet and negative for an older packet.
     */
    std::int32_t sequence_distance(std::uint16_t newer, std::uint16_t older) noexcept {
      const auto distance = static_cast<std::uint16_t>(newer - older);
      return distance < 0x8000u ? static_cast<std::int32_t>(distance) : static_cast<std::int32_t>(distance) - 0x10000;
    }

    /**
     * @brief Release the global receiver reservation when owned by a session.
     * @param session_id Session relinquishing microphone ownership.
     */
    void release_owner(std::uint32_t session_id) {
      std::lock_guard lock {owner_mutex};
      if (owner_session_id == session_id) {
        owner_session_id = 0;
      }
    }

    /**
     * @brief Return the process-lifetime gate for Core Audio sink work.
     */
    detail::initializer_gate_t &sink_initializer_gate() {
      static auto *gate = new detail::initializer_gate_t;
      return *gate;
    }

    /**
     * @brief Merge a diagnostics delta into one aggregate.
     * @param destination Aggregate to update.
     * @param delta Counters and measurements to add.
     */
    void merge_diagnostics(detail::microphone_diagnostics_snapshot_t &destination, const detail::microphone_diagnostics_snapshot_t &delta) noexcept {
      destination.received += delta.received;
      destination.accepted += delta.accepted;
      destination.rejected += delta.rejected;
      destination.opus_mono += delta.opus_mono;
      destination.opus_stereo += delta.opus_stereo;
      destination.packet_frames += delta.packet_frames;
      destination.plc_frames += delta.plc_frames;
      destination.synthetic_zero_frames += delta.synthetic_zero_frames;
      destination.reanchors += delta.reanchors;
      destination.jitter_overflows += delta.jitter_overflows;
      destination.late_or_replayed += delta.late_or_replayed;
      destination.skipped_frames += delta.skipped_frames;
      destination.sink_drops += delta.sink_drops;
      destination.pcm_samples += delta.pcm_samples;
      destination.pcm_zero_samples += delta.pcm_zero_samples;
      destination.pcm_clipped_samples += delta.pcm_clipped_samples;
      destination.pcm_peak = std::max(destination.pcm_peak, delta.pcm_peak);
      destination.pcm_square_sum += delta.pcm_square_sum;
      destination.max_schedule_gap = std::max(destination.max_schedule_gap, delta.max_schedule_gap);
      destination.max_arrival_gap = std::max(destination.max_arrival_gap, delta.max_arrival_gap);
      destination.max_client_timestamp_delta_ms = std::max(destination.max_client_timestamp_delta_ms, delta.max_client_timestamp_delta_ms);
    }

    /**
     * @brief Log aggregate receiver diagnostics without packet or audio contents.
     * @param scope Reporting scope label.
     * @param duration Time represented by the aggregate.
     * @param value Aggregate diagnostic values.
     */
    void log_receive_diagnostics(std::string_view scope, std::chrono::steady_clock::duration duration, const detail::microphone_diagnostics_snapshot_t &value) {
      std::ostringstream message;
      message << std::fixed << std::setprecision(4)
              << "Remote microphone receive diagnostics (" << scope << ", "
              << std::chrono::duration_cast<std::chrono::milliseconds>(duration).count() << " ms): received=" << value.received
              << ", accepted=" << value.accepted << ", rejected=" << value.rejected
              << ", opus_mono=" << value.opus_mono << ", opus_stereo=" << value.opus_stereo
              << ", packet_frames=" << value.packet_frames << ", plc_frames=" << value.plc_frames
              << ", synthetic_zero_frames=" << value.synthetic_zero_frames << ", reanchors=" << value.reanchors
              << ", jitter_overflows=" << value.jitter_overflows << ", late_or_replayed=" << value.late_or_replayed
              << ", skipped_frames=" << value.skipped_frames << ", sink_drops=" << value.sink_drops
              << ", packet_pcm_peak_int16=" << value.pcm_peak << ", packet_pcm_rms_int16=" << value.pcm_rms()
              << ", packet_pcm_zero_fraction=" << value.pcm_zero_fraction()
              << ", packet_pcm_clipped_fraction=" << value.pcm_clipped_fraction()
              << ", max_schedule_gap_ms=" << std::chrono::duration<double, std::milli> {value.max_schedule_gap}.count()
              << ", max_arrival_gap_ms=" << value.max_arrival_gap.count()
              << ", max_client_timestamp_delta_ms=" << value.max_client_timestamp_delta_ms;
      BOOST_LOG(info) << message.str();
    }
  }  // namespace

  double detail::microphone_diagnostics_snapshot_t::pcm_rms() const noexcept {
    return pcm_samples == 0 ? 0.0 : std::sqrt(static_cast<double>(pcm_square_sum / static_cast<long double>(pcm_samples)));
  }

  double detail::microphone_diagnostics_snapshot_t::pcm_zero_fraction() const noexcept {
    return pcm_samples == 0 ? 0.0 : static_cast<double>(pcm_zero_samples) / static_cast<double>(pcm_samples);
  }

  double detail::microphone_diagnostics_snapshot_t::pcm_clipped_fraction() const noexcept {
    return pcm_samples == 0 ? 0.0 : static_cast<double>(pcm_clipped_samples) / static_cast<double>(pcm_samples);
  }

  void detail::microphone_diagnostics_t::record_received() noexcept {
    ++interval_.received;
    ++totals_.received;
  }

  void detail::microphone_diagnostics_t::record_rejected(bool late_or_replayed) noexcept {
    ++interval_.rejected;
    ++totals_.rejected;
    if (late_or_replayed) {
      ++interval_.late_or_replayed;
      ++totals_.late_or_replayed;
    }
  }

  void detail::microphone_diagnostics_t::record_accepted(std::span<const std::uint8_t> opus, std::uint32_t client_timestamp_ms, std::int64_t extended_sequence, std::chrono::steady_clock::time_point arrival) noexcept {
    microphone_diagnostics_snapshot_t delta;
    delta.accepted = 1;
    if (!opus.empty()) {
      ((opus.front() & 0x04u) == 0 ? delta.opus_mono : delta.opus_stereo) = 1;
    }
    if (extended_sequence > last_extended_sequence_) {
      if (last_extended_sequence_ >= 0) {
        delta.max_arrival_gap = std::chrono::duration_cast<std::chrono::milliseconds>(arrival - last_arrival_);
        delta.max_client_timestamp_delta_ms = client_timestamp_ms - last_client_timestamp_ms_;
      }
      last_extended_sequence_ = extended_sequence;
      last_client_timestamp_ms_ = client_timestamp_ms;
      last_arrival_ = arrival;
    }
    merge_diagnostics(interval_, delta);
    merge_diagnostics(totals_, delta);
  }

  void detail::microphone_diagnostics_t::record_frame(microphone_frame_source_e source, std::span<const std::int16_t> pcm) noexcept {
    microphone_diagnostics_snapshot_t delta;
    if (source == microphone_frame_source_e::packet) {
      delta.packet_frames = 1;
      delta.pcm_samples = pcm.size();
      for (const auto sample : pcm) {
        const auto widened = static_cast<std::int32_t>(sample);
        const auto magnitude = static_cast<std::uint32_t>(widened < 0 ? -widened : widened);
        delta.pcm_peak = std::max(delta.pcm_peak, magnitude);
        delta.pcm_zero_samples += sample == 0;
        delta.pcm_clipped_samples += sample == std::numeric_limits<std::int16_t>::min() || sample == std::numeric_limits<std::int16_t>::max();
        const auto floating_sample = static_cast<long double>(sample);
        delta.pcm_square_sum += floating_sample * floating_sample;
      }
    } else if (source == microphone_frame_source_e::plc) {
      delta.plc_frames = 1;
    } else {
      delta.synthetic_zero_frames = 1;
    }
    merge_diagnostics(interval_, delta);
    merge_diagnostics(totals_, delta);
  }

  void detail::microphone_diagnostics_t::record_reanchor() noexcept {
    ++interval_.reanchors;
    ++totals_.reanchors;
    last_extended_sequence_ = -1;
    last_client_timestamp_ms_ = 0;
    last_arrival_ = {};
  }

  void detail::microphone_diagnostics_t::record_jitter_overflow() noexcept {
    ++interval_.jitter_overflows;
    ++totals_.jitter_overflows;
  }

  void detail::microphone_diagnostics_t::record_skipped(std::uint64_t count) noexcept {
    interval_.skipped_frames += count;
    totals_.skipped_frames += count;
  }

  void detail::microphone_diagnostics_t::record_sink_drop() noexcept {
    ++interval_.sink_drops;
    ++totals_.sink_drops;
  }

  void detail::microphone_diagnostics_t::record_schedule_gap(std::chrono::nanoseconds gap) noexcept {
    interval_.max_schedule_gap = std::max(interval_.max_schedule_gap, gap);
    totals_.max_schedule_gap = std::max(totals_.max_schedule_gap, gap);
  }

  detail::microphone_diagnostics_snapshot_t detail::microphone_diagnostics_t::take_interval() noexcept {
    return std::exchange(interval_, {});
  }

  detail::microphone_diagnostics_snapshot_t detail::microphone_diagnostics_t::totals() const noexcept {
    return totals_;
  }

  struct detail::sink_mailbox_t::impl_t {
    mutable std::mutex mutex;  ///< Serializes state and queued audio.
    std::condition_variable changed;  ///< Wakes the sink worker for audio or cancellation.
    sink_state_e state {sink_state_e::pending};  ///< Current initialization lifetime state.
    std::deque<pcm_frame_t> frames;  ///< At most the newest decoded frame.
    std::shared_ptr<void> session_resource;  ///< Resource released even when the sink worker is blocked.
  };

  detail::sink_mailbox_t::sink_mailbox_t():
      impl_ {std::make_unique<impl_t>()} {
  }

  detail::sink_mailbox_t::~sink_mailbox_t() = default;

  bool detail::sink_mailbox_t::activate() {
    std::lock_guard lock {impl_->mutex};
    if (impl_->state != sink_state_e::pending) {
      return false;
    }
    impl_->state = sink_state_e::ready;
    impl_->changed.notify_all();
    return true;
  }

  bool detail::sink_mailbox_t::fail() {
    std::lock_guard lock {impl_->mutex};
    if (impl_->state == sink_state_e::canceled || impl_->state == sink_state_e::failed) {
      return false;
    }
    impl_->state = sink_state_e::failed;
    impl_->frames.clear();
    impl_->session_resource.reset();
    impl_->changed.notify_all();
    return true;
  }

  void detail::sink_mailbox_t::cancel() {
    std::lock_guard lock {impl_->mutex};
    impl_->state = sink_state_e::canceled;
    impl_->frames.clear();
    impl_->session_resource.reset();
    impl_->changed.notify_all();
  }

  void detail::sink_mailbox_t::hold_while_ready(std::shared_ptr<void> resource) {
    std::lock_guard lock {impl_->mutex};
    if (impl_->state == sink_state_e::ready) {
      impl_->session_resource = std::move(resource);
    }
  }

  bool detail::sink_mailbox_t::write(std::span<const std::int16_t> samples) {
    if (samples.size() != FRAME_SAMPLES) {
      return false;
    }

    std::lock_guard lock {impl_->mutex};
    if (impl_->state != sink_state_e::ready) {
      return false;
    }
    const bool queued_without_drop = impl_->frames.empty();
    if (impl_->frames.size() == sink_mailbox_frames) {
      impl_->frames.pop_front();
    }
    pcm_frame_t frame;
    std::ranges::copy(samples, frame.begin());
    impl_->frames.emplace_back(std::move(frame));
    impl_->changed.notify_one();
    return queued_without_drop;
  }

  bool detail::sink_mailbox_t::consume_frame(const std::function<void(std::span<const std::int16_t>)> &consumer) {
    if (!consumer) {
      return false;
    }

    std::unique_lock lock {impl_->mutex};
    impl_->changed.wait(lock, [&]() {
      return impl_->state != sink_state_e::ready || !impl_->frames.empty();
    });
    if (impl_->state != sink_state_e::ready) {
      return false;
    }

    auto frame = std::move(impl_->frames.front());
    impl_->frames.pop_front();
    consumer(frame);
    return true;
  }

  detail::sink_state_e detail::sink_mailbox_t::state() const {
    std::lock_guard lock {impl_->mutex};
    return impl_->state;
  }

  struct detail::initializer_gate_t::state_t {
    std::atomic_bool busy {};  ///< Whether the single quarantined worker is occupied.
  };

  detail::initializer_gate_t::initializer_gate_t():
      state_ {std::make_shared<state_t>()} {
  }

  detail::initializer_gate_t::~initializer_gate_t() = default;

  bool detail::initializer_gate_t::try_run(std::function<void()> task) {
    if (!task) {
      return false;
    }

    bool expected = false;
    if (!state_->busy.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
      return false;
    }

    try {
      std::thread {[state = state_, task = std::move(task)]() mutable {
        try {
          task();
        } catch (...) {
        }
        state->busy.store(false, std::memory_order_release);
      }}.detach();
    } catch (...) {
      state_->busy.store(false, std::memory_order_release);
      return false;
    }
    return true;
  }

  bool detail::initializer_gate_t::busy() const noexcept {
    return state_->busy.load(std::memory_order_acquire);
  }

  std::optional<sequence_result_t> sequence_window_t::accept(std::uint16_t sequence, bool reanchor_forward) {
    if (!maximum_sequence_) {
      maximum_sequence_ = sequence;
      maximum_extended_sequence_ = 0;
      admitted_ = {0};
      return sequence_result_t {0, false};
    }

    const auto distance = sequence_distance(sequence, *maximum_sequence_);
    auto extended = maximum_extended_sequence_ + distance;
    if (distance > max_forward_packets) {
      maximum_sequence_ = sequence;
      maximum_extended_sequence_ = 0;
      admitted_ = {0};
      return sequence_result_t {0, true};
    }
    if (extended < maximum_extended_sequence_ - max_late_packets || std::ranges::find(admitted_, extended) != admitted_.end()) {
      return std::nullopt;
    }
    if (reanchor_forward) {
      if (distance <= 0) {
        return std::nullopt;
      }
      maximum_sequence_ = sequence;
      maximum_extended_sequence_ = 0;
      admitted_ = {0};
      return sequence_result_t {0, true};
    }

    admitted_.push_back(extended);
    if (distance > 0) {
      maximum_sequence_ = sequence;
      maximum_extended_sequence_ = extended;
      std::erase_if(admitted_, [&](std::int64_t admitted) {
        return admitted < maximum_extended_sequence_ - max_late_packets;
      });
    }
    return sequence_result_t {extended, false};
  }

  std::optional<sequence_result_t> detail::admit_for_playout(
    sequence_window_t &window,
    std::uint16_t sequence,
    std::optional<std::int64_t> next_playout_sequence,
    bool packets_empty,
    bool playout_silent
  ) {
    auto result = window.accept(sequence, packets_empty && playout_silent);
    if (!result || (!result->reanchored && next_playout_sequence && result->extended_sequence < *next_playout_sequence)) {
      return std::nullopt;
    }
    return result;
  }

  detail::jitter_trim_result_t detail::trim_jitter_queue(
    jitter_packet_queue_t &packets,
    std::size_t max_packets,
    std::optional<std::int64_t> &next_playout_sequence
  ) {
    jitter_trim_result_t result;
    while (packets.size() > max_packets) {
      result.overflow = true;
      packets.erase(packets.begin());
    }
    if (result.overflow && next_playout_sequence && !packets.empty() && *next_playout_sequence < packets.begin()->first) {
      result.skipped_frames = static_cast<std::uint64_t>(packets.begin()->first - *next_playout_sequence);
      next_playout_sequence = packets.begin()->first;
    }
    return result;
  }

  std::optional<packet_t> decrypt_packet(std::span<const std::uint8_t> datagram, crypto::cipher::cbc_t &cipher, std::uint32_t key_id) {
    if (datagram.size() <= header_size || datagram.size() > max_datagram_size || datagram[0] != 0 || datagram[1] != packet_type_opus) {
      return std::nullopt;
    }

    std::uint16_t sequence_wire;
    std::uint32_t timestamp_wire;
    std::uint32_t ssrc_wire;
    std::memcpy(&sequence_wire, datagram.data() + 2, sizeof(sequence_wire));
    std::memcpy(&timestamp_wire, datagram.data() + 4, sizeof(timestamp_wire));
    std::memcpy(&ssrc_wire, datagram.data() + 8, sizeof(ssrc_wire));
    const auto sequence = boost::endian::little_to_native(sequence_wire);
    const auto timestamp = boost::endian::little_to_native(timestamp_wire);
    const auto ssrc = boost::endian::little_to_native(ssrc_wire);
    const auto ciphertext = datagram.subspan(header_size);
    if (ssrc != packet_magic || ciphertext.empty() || ciphertext.size() % 16 != 0) {
      return std::nullopt;
    }

    crypto::aes_t iv(16);
    const auto iv_prefix = boost::endian::native_to_big(static_cast<std::uint32_t>(key_id + sequence));
    std::memcpy(iv.data(), &iv_prefix, sizeof(iv_prefix));
    std::fill(iv.begin() + static_cast<std::ptrdiff_t>(sizeof(iv_prefix)), iv.end(), 0);

    std::vector<std::uint8_t> plaintext;
    const std::string_view encrypted {reinterpret_cast<const char *>(ciphertext.data()), ciphertext.size()};
    if (cipher.decrypt(encrypted, plaintext, &iv) != 0 || plaintext.empty() || opus_packet_get_nb_samples(plaintext.data(), static_cast<opus_int32>(plaintext.size()), 48000) != static_cast<int>(FRAME_SAMPLES)) {
      return std::nullopt;
    }

    return packet_t {sequence, timestamp, std::move(plaintext)};
  }

  /**
   * @brief Runtime state for one remote microphone receiver and playout worker.
   */
  struct session_t::impl_t {
    session_config_t config;  ///< Authenticated peer, cipher, and output configuration.
    boost::asio::io_context io_context;  ///< Execution context used to construct the UDP socket.
    boost::asio::ip::udp::socket socket {io_context};  ///< Nonblocking microphone datagram socket.
    crypto::cipher::cbc_t cipher;  ///< Reusable AES-CBC decryption context.
    opus_decoder_t decoder;  ///< Mono 48 kHz Opus decoder.
    std::shared_ptr<detail::sink_mailbox_t> sink_mailbox;  ///< Quarantined sink delivery mailbox.
    std::jthread worker;  ///< Cooperative receiver and playout thread.
    sequence_window_t sequence_window;  ///< Replay and sequence-wrap admission state.
    detail::jitter_packet_queue_t packets;  ///< Bounded ordered jitter queue.
    std::optional<std::int64_t> next_playout_sequence;  ///< Sequence expected at the next playout tick.
    std::optional<std::chrono::steady_clock::time_point> next_playout_time;  ///< Absolute next playout deadline.
    std::size_t consecutive_plc_frames {};  ///< Consecutive Opus loss-concealment frames generated.
    bool playout_silent {};  ///< Whether the jitter queue has drained into sustained silence.
    std::uint64_t received_packets {};  ///< UDP datagrams read from the socket.
    std::uint64_t accepted_packets {};  ///< Valid peer packets admitted to the jitter queue.
    std::uint64_t rejected_packets {};  ///< Packets rejected by peer, format, crypto, or replay checks.
    std::uint64_t sink_drops {};  ///< Decoded frames refused by the selected audio sink.
    detail::microphone_diagnostics_t diagnostics;  ///< Aggregate receiver quality diagnostics.

    /**
     * @brief Construct initialized receiver state.
     * @param session_config Authenticated session attributes.
     * @param session_cipher AES-CBC context for client packets.
     * @param opus_decoder Opus decoder for mono 48 kHz frames.
     * @param mailbox Shared delivery state owned by the quarantined sink worker.
     */
    impl_t(session_config_t session_config, crypto::cipher::cbc_t session_cipher, opus_decoder_t opus_decoder, std::shared_ptr<detail::sink_mailbox_t> mailbox):
        config {std::move(session_config)},
        cipher {std::move(session_cipher)},
        decoder {std::move(opus_decoder)},
        sink_mailbox {std::move(mailbox)} {
    }

    /**
     * @brief Receive, validate, decode, and play packets until stopped.
     * @param stop_token Cooperative stop request from the owning session.
     */
    void run(std::stop_token stop_token) {
      platf::set_thread_name("mic-recv");
      std::array<std::uint8_t, 2048> receive_buffer;
      boost::asio::ip::udp::endpoint source;
      std::array<std::int16_t, FRAME_SAMPLES> pcm;
      const auto session_started = std::chrono::steady_clock::now();
      auto last_checkpoint = session_started;
      auto last_diagnostics_report = session_started;
      auto next_diagnostics_report = session_started + initial_diagnostics_interval;

      while (!stop_token.stop_requested()) {
        if (sink_mailbox->state() == detail::sink_state_e::failed) {
          break;
        }
        bool receive_failed = false;
        for (int attempt = 0; attempt < 16; ++attempt) {
          boost::system::error_code ec;
          const auto bytes = socket.receive_from(boost::asio::buffer(receive_buffer), source, 0, ec);
          if (ec == boost::asio::error::would_block || ec == boost::asio::error::try_again) {
            break;
          }
          if (ec) {
            if (ec == boost::asio::error::message_size) {
              ++rejected_packets;
              diagnostics.record_rejected();
              continue;
            }
            if (ec != boost::asio::error::operation_aborted || !stop_token.stop_requested()) {
              BOOST_LOG(warning) << "Remote microphone receive failed: "sv << ec.message();
            }
            receive_failed = true;
            break;
          }

          ++received_packets;
          diagnostics.record_received();
          if (net::normalize_address(source.address()) != net::normalize_address(config.client_address)) {
            ++rejected_packets;
            diagnostics.record_rejected();
            continue;
          }
          auto packet = decrypt_packet(std::span {receive_buffer.data(), bytes}, cipher, config.key_id);
          if (!packet) {
            ++rejected_packets;
            diagnostics.record_rejected();
            continue;
          }
          auto sequence = detail::admit_for_playout(sequence_window, packet->sequence, next_playout_sequence, packets.empty(), playout_silent);
          if (!sequence) {
            ++rejected_packets;
            diagnostics.record_rejected(true);
            continue;
          }
          if (sequence->reanchored) {
            diagnostics.record_reanchor();
            packets.clear();
            next_playout_sequence.reset();
            next_playout_time.reset();
            consecutive_plc_frames = 0;
            playout_silent = false;
            (void) opus_decoder_ctl(decoder.get(), OPUS_RESET_STATE);
          }
          diagnostics.record_accepted(packet->opus_payload, packet->timestamp_ms, sequence->extended_sequence, std::chrono::steady_clock::now());
          packets.emplace(sequence->extended_sequence, std::move(packet->opus_payload));
          const auto trim_result = detail::trim_jitter_queue(packets, max_buffered_packets, next_playout_sequence);
          if (trim_result.overflow) {
            diagnostics.record_jitter_overflow();
          }
          if (trim_result.skipped_frames != 0) {
            diagnostics.record_skipped(trim_result.skipped_frames);
            consecutive_plc_frames = 0;
            (void) opus_decoder_ctl(decoder.get(), OPUS_RESET_STATE);
          }
          if (!next_playout_sequence) {
            next_playout_sequence = sequence->extended_sequence;
            next_playout_time = std::chrono::steady_clock::now() + 20ms * jitter_frames;
          }
          ++accepted_packets;
        }

        const auto now = std::chrono::steady_clock::now();
        diagnostics.record_schedule_gap(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last_checkpoint));
        last_checkpoint = now;
        if (next_playout_time && now >= *next_playout_time) {
          const auto packet = packets.find(*next_playout_sequence);
          int decoded_samples;
          auto frame_source = detail::microphone_frame_source_e::packet;
          if (packet != packets.end()) {
            decoded_samples = opus_decode(decoder.get(), packet->second.data(), static_cast<opus_int32>(packet->second.size()), pcm.data(), static_cast<int>(pcm.size()), 0);
            packets.erase(packet);
            consecutive_plc_frames = 0;
            playout_silent = false;
          } else if (consecutive_plc_frames < max_consecutive_plc_frames) {
            frame_source = detail::microphone_frame_source_e::plc;
            decoded_samples = opus_decode(decoder.get(), nullptr, 0, pcm.data(), static_cast<int>(pcm.size()), 0);
            ++consecutive_plc_frames;
          } else {
            frame_source = detail::microphone_frame_source_e::synthetic_zero;
            pcm.fill(0);
            decoded_samples = static_cast<int>(pcm.size());
            playout_silent = true;
          }

          if (decoded_samples == static_cast<int>(pcm.size())) {
            diagnostics.record_frame(frame_source, pcm);
            if (!sink_mailbox->write(pcm)) {
              ++sink_drops;
              diagnostics.record_sink_drop();
            }
          } else {
            ++rejected_packets;
            diagnostics.record_rejected();
          }
          ++*next_playout_sequence;
          *next_playout_time += 20ms;
          if (now >= *next_playout_time) {
            const auto skipped_frames = static_cast<std::int64_t>((now - *next_playout_time) / 20ms) + 1;
            diagnostics.record_skipped(static_cast<std::uint64_t>(skipped_frames));
            *next_playout_sequence += skipped_frames;
            *next_playout_time += 20ms * skipped_frames;
            std::erase_if(packets, [&](const auto &entry) {
              return entry.first < *next_playout_sequence;
            });
            consecutive_plc_frames = 0;
            playout_silent = true;
            (void) opus_decoder_ctl(decoder.get(), OPUS_RESET_STATE);
          }
        }

        if (now >= next_diagnostics_report) {
          log_receive_diagnostics("interval", now - last_diagnostics_report, diagnostics.take_interval());
          last_diagnostics_report = now;
          next_diagnostics_report = now + (now - session_started < initial_diagnostics_period ? initial_diagnostics_interval : steady_diagnostics_interval);
        }

        if (receive_failed) {
          break;
        }

        std::this_thread::sleep_for(1ms);
      }

      const auto session_ended = std::chrono::steady_clock::now();
      log_receive_diagnostics("session", session_ended - session_started, diagnostics.totals());
      BOOST_LOG(info) << "Remote microphone stopped: received="sv << received_packets
                      << ", accepted="sv << accepted_packets
                      << ", rejected="sv << rejected_packets
                      << ", sink_drops="sv << sink_drops;
    }
  };

  session_t::session_t(std::unique_ptr<impl_t> impl):
      impl_ {std::move(impl)} {
    impl_->worker = std::jthread {[state = impl_.get()](std::stop_token stop_token) {
      state->run(stop_token);
    }};
  }

  session_t::~session_t() {
    if (!impl_) {
      return;
    }
    const auto session_id = impl_->config.session_id;
    impl_->sink_mailbox->cancel();
    impl_->worker.request_stop();
    impl_->worker.join();
    impl_.reset();
    release_owner(session_id);
  }

  std::unique_ptr<session_t> detail::start_for_testing(session_config_t session_config, initializer_gate_t &gate, sink_worker_t sink_worker, std::uint16_t port) {
    if (session_config.session_id == 0 || session_config.sink_uid.empty() || !session_config.encryption_negotiated || session_config.key.size() != 16 || !sink_worker) {
      return nullptr;
    }

    const auto session_id = session_config.session_id;
    {
      std::lock_guard owner_lock {owner_mutex};
      if (owner_session_id != 0) {
        BOOST_LOG(warning) << "Remote microphone is already owned by another streaming session"sv;
        return nullptr;
      }
      owner_session_id = session_id;
    }
    auto owner_guard = util::fail_guard([session_id]() {
      release_owner(session_id);
    });

    int opus_error;
    opus_decoder_t decoder {opus_decoder_create(48000, 1, &opus_error)};
    if (!decoder || opus_error != OPUS_OK) {
      BOOST_LOG(error) << "Failed to create remote microphone Opus decoder: "sv << opus_strerror(opus_error);
      return nullptr;
    }

    crypto::cipher::cbc_t cipher {session_config.key, true};
    auto sink_mailbox = std::make_shared<detail::sink_mailbox_t>();
    auto impl = std::make_unique<session_t::impl_t>(std::move(session_config), std::move(cipher), std::move(decoder), sink_mailbox);

    const auto address_family = port == 0 ? net::IPV4 : net::af_from_enum_string(config::sunshine.address_family);
    const auto protocol = address_family == net::IPV4 ? boost::asio::ip::udp::v4() : boost::asio::ip::udp::v6();
    boost::system::error_code ec;
    impl->socket.open(protocol, ec);
    if (!ec && protocol == boost::asio::ip::udp::v6()) {
      impl->socket.set_option(boost::asio::ip::v6_only(false), ec);
    }
    if (!ec) {
      const auto bind_address = boost::asio::ip::make_address(port == 0 ? "127.0.0.1" : net::get_bind_address(address_family), ec);
      if (!ec) {
        impl->socket.bind(boost::asio::ip::udp::endpoint {bind_address, port}, ec);
      }
    }
    if (!ec) {
      impl->socket.non_blocking(true, ec);
    }
    if (ec) {
      BOOST_LOG(error) << "Failed to prepare remote microphone UDP socket: "sv << ec.message();
      return nullptr;
    }

    auto session = std::unique_ptr<session_t> {new session_t {std::move(impl)}};
    owner_guard.disable();

    const auto handoff_deadline = std::chrono::steady_clock::now() + sink_handoff_grace;
    while (gate.busy()) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= handoff_deadline) {
        break;
      }
      std::this_thread::sleep_until(std::min(handoff_deadline, now + sink_handoff_poll_interval));
    }
    if (!gate.try_run([sink_worker = std::move(sink_worker), sink_mailbox]() mutable {
          sink_worker(std::move(sink_mailbox));
        })) {
      BOOST_LOG(warning) << "Remote microphone sink initialization is already pending"sv;
      return nullptr;
    }

    return session;
  }

  std::unique_ptr<session_t> start(session_config_t session_config) {
#if !defined(__APPLE__) && !defined(_WIN32)
    return nullptr;
#else
    const auto port = net::map_port(STREAM_PORT);
    const auto sink_uid = session_config.sink_uid;
    return detail::start_for_testing(
      std::move(session_config),
      sink_initializer_gate(),
      [port, sink_uid](std::shared_ptr<detail::sink_mailbox_t> sink_mailbox) {
        try {
  #ifdef _WIN32
          platf::audio::run_remote_microphone_sink(sink_uid, *sink_mailbox, port);
  #else
          if (!platf::remote_microphone::available(sink_uid)) {
            if (sink_mailbox->fail()) {
              BOOST_LOG(error) << "Configured remote microphone output device is unavailable"sv;
            }
            return;
          }

          auto sink = platf::remote_microphone::make_sink(sink_uid);
          if (!sink) {
            if (sink_mailbox->fail()) {
              BOOST_LOG(error) << "Failed to open configured remote microphone output device"sv;
            }
            return;
          }
          if (!sink_mailbox->activate()) {
            return;
          }

          sink->select_default_input();
          BOOST_LOG(info) << "Encrypted remote microphone enabled on UDP port "sv << port;
          std::uint64_t sink_writes {};
          std::uint64_t sink_drops {};
          while (sink_mailbox->consume_frame([&sink, &sink_writes, &sink_drops](std::span<const std::int16_t> frame) {
            if (sink->write(frame)) {
              ++sink_writes;
            } else {
              ++sink_drops;
            }
          })) {
            sink->report_telemetry();
          }
          BOOST_LOG(info) << "Remote microphone sink stopped: writes="sv << sink_writes << ", drops="sv << sink_drops;
  #endif
        } catch (...) {
          if (sink_mailbox->fail()) {
            BOOST_LOG(error) << "Remote microphone sink initialization failed unexpectedly"sv;
          }
        }
      },
      port
    );
#endif
  }
}  // namespace remote_microphone
