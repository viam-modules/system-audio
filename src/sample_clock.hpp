#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <mutex>

namespace audio {

// SampleClock maps positions in a capture stream to wall-clock time.
//
// Counting samples at the nominal sample rate is only correct if the capture
// device's clock agrees with the system clock. Real devices are off by tens to
// hundreds of parts per million, which is seconds per day, so a stream's
// timestamps drift steadily away from the time the audio was captured.
//
// The clock starts on the nominal mapping from the stream's start time. Each
// observation of "this sample was captured at this wall-clock time" then
// adjusts the rate used for later samples so the error is absorbed gradually:
// timestamps stay continuous and never run backwards, and a timestamp already
// given out for a sample keeps mapping back to that sample. If the error is
// too large to absorb (the system clock was set), the clock jumps to it.
class SampleClock {
   public:
    // Minimum spacing between rate adjustments, and the time over which each
    // adjustment aims to remove the error it measured.
    static constexpr double DISCIPLINE_INTERVAL_SECONDS = 10.0;
    // Largest rate adjustment. It has to exceed any real device's drift or the
    // clock could never catch up.
    static constexpr double MAX_SLEW = 0.005;
    // Errors beyond this are treated as a change to the system clock.
    static constexpr int64_t STEP_THRESHOLD_NS = 500'000'000;
    // Adjustments remembered so that samples still held in the audio buffer
    // keep the timestamps they were first given. Adjustments are at least
    // DISCIPLINE_INTERVAL_SECONDS apart, so this spans well over the 30 seconds
    // the buffer holds.
    static constexpr size_t MAX_SEGMENTS = 8;

    SampleClock(int sample_rate_hz, int num_channels) : sample_rate_hz_(sample_rate_hz), num_channels_(num_channels) {}

    // Records that `sample` was captured at wall-clock time `wall_ns`.
    // `stream_start_ns` is the wall-clock time of sample 0.
    void observe(int64_t stream_start_ns, uint64_t sample, int64_t wall_ns) {
        const std::lock_guard<std::mutex> lock(mu_);
        const uint64_t last_adjusted_sample = segments_.empty() ? 0 : segments_.back().sample;
        const double interval_samples = DISCIPLINE_INTERVAL_SECONDS * samples_per_second();
        if (sample < last_adjusted_sample || static_cast<double>(sample - last_adjusted_sample) < interval_samples) {
            return;
        }

        const int64_t predicted_ns = time_of_locked(stream_start_ns, sample);
        const int64_t error_ns = wall_ns - predicted_ns;
        const double nominal_ns_per_sample = 1e9 / samples_per_second();

        Segment next{sample, predicted_ns, nominal_ns_per_sample};
        if (std::llabs(error_ns) > STEP_THRESHOLD_NS) {
            next.time_ns = wall_ns;
        } else {
            const double slew = std::clamp(static_cast<double>(error_ns) / (DISCIPLINE_INTERVAL_SECONDS * 1e9), -MAX_SLEW, MAX_SLEW);
            next.ns_per_sample = nominal_ns_per_sample * (1.0 + slew);
        }

        segments_.push_back(next);
        if (segments_.size() > MAX_SEGMENTS) {
            segments_.pop_front();
            nominal_start_forgotten_ = true;
        }
    }

    // Wall-clock time, in nanoseconds since the epoch, at which `sample` was captured.
    int64_t time_of(int64_t stream_start_ns, uint64_t sample) const {
        const std::lock_guard<std::mutex> lock(mu_);
        return time_of_locked(stream_start_ns, sample);
    }

    // The sample being captured at wall-clock time `time_ns`. Times before the
    // stream started map to sample 0.
    uint64_t sample_at(int64_t stream_start_ns, int64_t time_ns) const {
        const std::lock_guard<std::mutex> lock(mu_);
        const Segment* segment = nullptr;
        for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
            if (it->time_ns <= time_ns) {
                segment = &*it;
                break;
            }
        }
        if (segment == nullptr) {
            if (!nominal_start_forgotten_) {
                if (time_ns <= stream_start_ns) {
                    return 0;
                }
                const double elapsed_seconds = static_cast<double>(time_ns - stream_start_ns) / 1e9;
                return static_cast<uint64_t>(elapsed_seconds * samples_per_second());
            }
            segment = &segments_.front();
        }
        const double offset_samples = std::floor(static_cast<double>(time_ns - segment->time_ns) / segment->ns_per_sample);
        const double sample = static_cast<double>(segment->sample) + offset_samples;
        return sample <= 0 ? 0 : static_cast<uint64_t>(sample);
    }

   private:
    // From `sample` onwards (until the next segment), time advances from
    // `time_ns` at `ns_per_sample`. Samples before the first segment are on the
    // nominal rate from the stream's start.
    struct Segment {
        uint64_t sample;
        int64_t time_ns;
        double ns_per_sample;
    };

    double samples_per_second() const {
        return static_cast<double>(sample_rate_hz_) * num_channels_;
    }

    int64_t time_of_locked(int64_t stream_start_ns, uint64_t sample) const {
        const Segment* segment = nullptr;
        for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
            if (it->sample <= sample) {
                segment = &*it;
                break;
            }
        }
        if (segment == nullptr) {
            if (!nominal_start_forgotten_) {
                // Whole seconds and the remainder are converted separately so the
                // multiplication can't overflow on a long-running stream.
                const uint64_t frame = sample / num_channels_;
                const uint64_t rate = static_cast<uint64_t>(sample_rate_hz_);
                const uint64_t elapsed_ns = (frame / rate) * 1'000'000'000ULL + ((frame % rate) * 1'000'000'000ULL) / rate;
                return stream_start_ns + static_cast<int64_t>(elapsed_ns);
            }
            // Older than every remembered segment: extrapolate from the oldest.
            segment = &segments_.front();
        }
        const double offset_samples = static_cast<double>(sample) - static_cast<double>(segment->sample);
        return segment->time_ns + static_cast<int64_t>(std::floor(offset_samples * segment->ns_per_sample));
    }

    const int sample_rate_hz_;
    const int num_channels_;
    mutable std::mutex mu_;
    std::deque<Segment> segments_;
    // Set once the oldest segment has been dropped, after which samples before
    // the remembered ones can no longer be placed on the nominal start.
    bool nominal_start_forgotten_ = false;
};

}  // namespace audio
