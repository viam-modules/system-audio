#include "audio_stream.hpp"
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>

namespace audio {

InputStreamContext::InputStreamContext(const vsdk::audio_info& audio_info, int buffer_duration_seconds)
    : AudioBuffer(audio_info, buffer_duration_seconds),
      stream_start_time(),
      first_sample_adc_time(0.0),
      first_callback_captured(false),
      sample_clock_(audio_info.sample_rate_hz, audio_info.num_channels) {}

std::chrono::nanoseconds InputStreamContext::calculate_sample_timestamp(uint64_t sample_number) noexcept {
    discipline_clock();
    return std::chrono::nanoseconds(sample_clock_.time_of(stream_start_ns(), sample_number));
}

uint64_t InputStreamContext::get_sample_number_from_timestamp(int64_t timestamp) noexcept {
    discipline_clock();
    return sample_clock_.sample_at(stream_start_ns(), timestamp);
}

void InputStreamContext::record_clock_observation(uint64_t sample_number, int64_t wall_ns) noexcept {
    observation_sequence_.fetch_add(1);
    observed_sample_.store(sample_number);
    observed_wall_ns_.store(wall_ns);
    observation_sequence_.fetch_add(1);
}

int64_t InputStreamContext::stream_start_ns() const noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(stream_start_time.time_since_epoch()).count();
}

void InputStreamContext::discipline_clock() noexcept {
    // The callback finishes a write in nanoseconds, so a torn read clears on
    // the next attempt; the bound only guards against spinning forever.
    for (int attempt = 0; attempt < 100; ++attempt) {
        const uint64_t before = observation_sequence_.load();
        if (before == 0) {
            return;
        }
        if (before % 2 != 0) {
            continue;
        }
        const uint64_t sample = observed_sample_.load();
        const int64_t wall_ns = observed_wall_ns_.load();
        if (observation_sequence_.load() == before) {
            sample_clock_.observe(stream_start_ns(), sample, wall_ns);
            return;
        }
    }
}

OutputStreamContext::OutputStreamContext(const vsdk::audio_info& audio_info, int buffer_duration_seconds)
    : AudioBuffer(audio_info, buffer_duration_seconds), playback_position(0) {}

}  // namespace audio
