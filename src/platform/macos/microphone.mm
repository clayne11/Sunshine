/**
 * @file src/platform/macos/microphone.mm
 * @brief Definitions for microphone capture on macOS.
 */
// standard includes
#include <future>

// platform includes
#include <mach/mach_time.h>

// local includes
#include "src/audio.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/platform/macos/av_audio.h"
#include "src/platform/macos/system_audio_capture.h"

namespace platf {
  using namespace std::literals;

  namespace {
    /**
     * @brief Serialize device setup and disposal away from the joinable stream workers.
     * @return Process-wide queue that bounds concurrent Core Audio calls even during a driver stall.
     */
    dispatch_queue_t tap_queue() {
      static auto queue = dispatch_queue_create("Sunshine.system-audio", DISPATCH_QUEUE_SERIAL);
      return queue;
    }

    /**
     * @brief Wait briefly for tap startup so the capture loop can observe session shutdown.
     */
    class system_tap_t final: public mic_t {
    public:
      /**
       * @brief Schedule a self-contained device factory with no session or controller references.
       * @param open Factory for a system capture source.
       */
      explicit system_tap_t(std::function<std::unique_ptr<mic_t>()> open) {
        std::weak_ptr<tap_result_t> pending = promise_;
        dispatch_async(tap_queue(), ^{
          @autoreleasepool {
            if (auto result = pending.lock()) {
              // Device destruction can block too, including a late result after quit.
              auto device = open();
              result->set_value(std::shared_ptr<mic_t>(device.release(), [](mic_t *tap) {
                dispatch_async(tap_queue(), ^{
                  @autoreleasepool {
                    delete tap;
                  }
                });
              }));
            }
          }
        });
      }

      /**
       * @brief Poll pending setup, then read directly from the active tap.
       * @param samples Destination PCM buffer.
       * @return Timeout while pending, capture error on failure, or the tap's status.
       */
      capture_e sample(std::vector<float> &samples) override {
        if (ready_.valid()) {
          if (ready_.wait_for(50ms) != std::future_status::ready) {
            return capture_e::timeout;
          }
          device_ = ready_.get();
        }
        return device_ ? device_->sample(samples) : capture_e::capture_error;
      }

    private:
      using tap_result_t = std::promise<std::shared_ptr<mic_t>>;  ///< Completion of the queued device open.
      std::shared_ptr<tap_result_t> promise_ = std::make_shared<tap_result_t>();  ///< Expiry cancels queued work.
      std::future<std::shared_ptr<mic_t>> ready_ = promise_->get_future();  ///< Completed device or setup failure.
      std::shared_ptr<mic_t> device_;  ///< Active system tap with asynchronous disposal.
    };
  }  // namespace

  std::unique_ptr<mic_t> open_system_audio_capture(std::function<std::unique_ptr<mic_t>()> open) {
    return std::make_unique<system_tap_t>(std::move(open));
  }

  /**
   * @brief macOS microphone capture device and audio format state.
   */
  struct av_mic_t: public mic_t {
    AVAudio *av_audio_capture {};  ///< AV audio capture.
    double bytes_per_ms = 0;  ///< Ring buffer bytes per millisecond of audio, for reporting lost audio.
    std::chrono::steady_clock::time_point last_drop_report {};  ///< When lost audio was last reported.
    double pending_dropped_ms = 0;  ///< Audio lost since the last report, in milliseconds.

    ~av_mic_t() override {
      [av_audio_capture release];
    }

    /**
     * @brief Deliver a captured audio sample to Sunshine's audio pipeline.
     *
     * @param sample_in Sample in.
     * @return Capture status reported to the streaming pipeline.
     */
    capture_e sample(std::vector<float> &sample_in) override {
      const uint32_t neededBytes = static_cast<uint32_t>(sample_in.size() * sizeof(float));
      uint8_t *dst = reinterpret_cast<uint8_t *>(sample_in.data());

      uint32_t remaining = neededBytes;

      while (remaining > 0) {
        uint32_t avail = 0;
        void *tail = TPCircularBufferTail(&av_audio_capture->audioSampleBuffer, &avail);
        [av_audio_capture recordAudioConsumerAvailableBytes:avail];

        if (avail == 0) {
          // Using 5 second timeout to prevent indefinite hanging
          dispatch_time_t timeout = dispatch_time(DISPATCH_TIME_NOW, 5LL * NSEC_PER_SEC);
          const auto waitStart = mach_absolute_time();
          const bool timedOut = dispatch_semaphore_wait(av_audio_capture->audioSemaphore, timeout) != 0;
          const auto waitTicks = mach_absolute_time() - waitStart;
          [av_audio_capture recordAudioConsumerWait:waitTicks timedOut:timedOut];
          if (timedOut) {
            BOOST_LOG(warning) << "Audio sample timeout - no audio data received within 5 seconds"sv;

            // Fill with silence and return to prevent hanging
            std::fill(sample_in.begin(), sample_in.end(), 0.0f);
            [av_audio_capture reportAudioTelemetryIfDue:NO];
            return capture_e::timeout;
          }
          continue;
        }

        const uint32_t toCopy = (avail < remaining) ? avail : remaining;
        std::memcpy(dst, tail, toCopy);

        TPCircularBufferConsume(&av_audio_capture->audioSampleBuffer, toCopy);

        dst += toCopy;
        remaining -= toCopy;
      }

      [av_audio_capture reportAudioTelemetryIfDue:NO];
      const auto dropped_bytes = [av_audio_capture takeDroppedBytes];
      const double dropped_ms = bytes_per_ms > 0 ? dropped_bytes / bytes_per_ms : 0;
      if (auto report = audio::lost_audio_report(dropped_ms, "capture fell behind and the ring buffer filled"sv, std::chrono::steady_clock::now(), last_drop_report, pending_dropped_ms)) {
        BOOST_LOG(warning) << *report;
      }
      return capture_e::ok;
    }
  };

  /**
   * @brief macOS audio control state used to create microphone streams.
   */
  struct macos_audio_control_t: public audio_control_t {
    AVCaptureDevice *audio_capture_device {};  ///< Audio capture device.

  public:
    /**
     * @brief Update the sink value on the backend.
     *
     * @param sink Audio sink name to route or capture.
     * @return Status from updating sink.
     */
    int set_sink(const std::string &sink) override {
      BOOST_LOG(warning) << "audio_control_t::set_sink() unimplemented: "sv << sink;
      return 0;
    }

    /**
     * @brief Create a microphone capture stream for the requested layout.
     *
     * @param mapping Opus channel mapping table for the requested layout.
     * @param channels Number of audio channels in the stream.
     * @param sample_rate Audio sample rate in hertz.
     * @param frame_size Number of samples captured per audio frame.
     * @param continuous_audio Continuous audio.
     * @param host_audio_enabled Whether host playback should remain enabled during capture.
     * @return Microphone capture object for the requested audio layout.
     */
    std::unique_ptr<mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, bool continuous_audio, bool host_audio_enabled) override {
      auto make_mic = [sample_rate, channels, host_audio_enabled] {
        auto mic = std::make_unique<av_mic_t>();
        mic->av_audio_capture = [[AVAudio alloc] init];
        mic->bytes_per_ms = sample_rate * channels * sizeof(float) / 1000.0;
        mic->av_audio_capture.hostAudioEnabled = host_audio_enabled ? YES : NO;
        return mic;
      };

      if (config::audio.sink.empty()) {
        return open_system_audio_capture([make_mic, sample_rate, frame_size, channels]() -> std::unique_ptr<mic_t> {
          auto mic = make_mic();
          BOOST_LOG(info) << "Opening macOS system audio tap: "sv << sample_rate << " Hz, "sv << frame_size << " frames, "sv << channels << " channels"sv;
          if ([mic->av_audio_capture setupSystemTap:sample_rate frameSize:frame_size channels:channels]) {
            BOOST_LOG(error) << "Failed to setup system audio tap."sv;
            return nullptr;
          }
          return mic;
        });
      }

      auto mic = make_mic();
      {
        // Use specified macOS audio sink
        const char *audio_sink = config::audio.sink.c_str();
        BOOST_LOG(info) << "Using configured audio sink "sv << audio_sink << " for capture."sv;

        if (!request_microphone_permission()) {
          return nullptr;
        }

        if ((audio_capture_device = [AVAudio findMicrophone:[NSString stringWithUTF8String:audio_sink]]) == nullptr) {
          BOOST_LOG(error) << "opening microphone '"sv << audio_sink << "' failed. Please set a valid input source in the Sunshine config."sv;
          BOOST_LOG(error) << "Available inputs:"sv;

          for (NSString *name in [AVAudio microphoneNames]) {
            BOOST_LOG(error) << "\t"sv << [name UTF8String];
          }

          return nullptr;
        }

        if ([mic->av_audio_capture setupMicrophone:audio_capture_device sampleRate:sample_rate frameSize:frame_size channels:channels]) {
          BOOST_LOG(error) << "Failed to setup microphone."sv;
          return nullptr;
        }
      }

      return mic;
    }

    bool is_sink_available(const std::string &sink) override {
      BOOST_LOG(warning) << "audio_control_t::is_sink_available() unimplemented: "sv << sink;
      return true;
    }

    /**
     * @brief Query host and virtual sink names available to Sunshine.
     *
     * @return Host and virtual sink names when the backend can report them.
     */
    std::optional<sink_t> sink_info() override {
      sink_t sink;

      return sink;
    }
  };

  std::unique_ptr<audio_control_t> audio_control() {
    return std::make_unique<macos_audio_control_t>();
  }
}  // namespace platf
