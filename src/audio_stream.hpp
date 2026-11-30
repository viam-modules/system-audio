#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>
#include <viam/sdk/common/audio.hpp>
#include <viam/sdk/components/audio_in.hpp>
#include "audio_buffer.hpp"
#include "portaudio.h"
#include "sample_clock.hpp"

namespace audio {

namespace vsdk = ::viam::sdk;

constexpr uint64_t NANOSECONDS_PER_SECOND = 1000000000ULL;
constexpr float INT16_TO_FLOAT_SCALE = 1.0f / 32768.0f;  // Scale factor for converting int16 samples to float [-1.0, 1.0]

// InputStreamContext manages a circular buffer of audio for microphone input
// Extends AudioBuffer with timestamp tracking for accurate audio capture metadata
class InputStreamContext : public AudioBuffer {
   public:
    InputStreamContext(const vsdk::audio_info& audio_info, int buffer_duration_seconds = BUFFER_DURATION_SECONDS);

    std::chrono::system_clock::time_point stream_start_time;
    double first_sample_adc_time;
    std::atomic<bool> first_callback_captured;
    std::atomic<uint64_t> input_overflow_count{0};
    std::atomic<uint64_t> input_underflow_count{0};
    std::chrono::nanoseconds calculate_sample_timestamp(uint64_t sample_number) noexcept;
    uint64_t get_sample_number_from_timestamp(int64_t timestamp) noexcept;

    // Records that `sample_number` was captured at wall-clock time `wall_ns`,
    // so timestamps can follow the system clock instead of drifting with the
    // device's. Lock-free: safe to call from the audio callback.
    void record_clock_observation(uint64_t sample_number, int64_t wall_ns) noexcept;

   private:
    int64_t stream_start_ns() const noexcept;
    // Feeds the latest observation from the audio callback to the sample clock.
    void discipline_clock() noexcept;

    SampleClock sample_clock_;
    // The latest observation, written by the audio callback. The sequence
    // number is odd while a write is in progress and changes with every write,
    // which lets a reader detect that it saw half of one.
    std::atomic<uint64_t> observation_sequence_{0};
    std::atomic<uint64_t> observed_sample_{0};
    std::atomic<int64_t> observed_wall_ns_{0};
};

// OutputStreamContext manages a circular buffer of audio for speaker output
// Extends AudioBuffer with playback position tracking
class OutputStreamContext : public AudioBuffer {
   public:
    std::atomic<uint64_t> playback_position;
    std::atomic<uint64_t> output_overflow_count{0};
    std::atomic<uint64_t> output_underflow_count{0};
    OutputStreamContext(const vsdk::audio_info& audio_info, int buffer_duration_seconds = BUFFER_DURATION_SECONDS);
};

}  // namespace audio
