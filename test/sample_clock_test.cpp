#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <deque>
#include <random>
#include <utility>

#include "sample_clock.hpp"

namespace {

constexpr int SAMPLE_RATE_HZ = 44100;
constexpr int NUM_CHANNELS = 1;
constexpr int64_t NS_PER_SECOND = 1'000'000'000;
constexpr int64_t START_NS = 1'796'000'000 * NS_PER_SECOND;
// 35 ms, a typical callback buffer.
constexpr uint64_t FRAMES_PER_CALLBACK = 1543;

// A capture device whose clock runs `slow_ppm` parts per million slower than
// the system clock (negative for faster), delivering audio in callbacks whose
// wake-up time jitters by up to +/-2 ms.
class SimulatedDevice {
   public:
    explicit SimulatedDevice(double slow_ppm) : ns_per_sample_(1e9 / (SAMPLE_RATE_HZ * NUM_CHANNELS) / (1.0 - slow_ppm / 1e6)) {}

    // First sample of the next callback's buffer.
    uint64_t sample() const {
        return callbacks_ * FRAMES_PER_CALLBACK * NUM_CHANNELS;
    }

    // When that sample was really captured.
    int64_t true_time_ns() const {
        return START_NS + clock_step_ns_ + static_cast<int64_t>(static_cast<double>(sample()) * ns_per_sample_);
    }

    double elapsed_seconds() const {
        return static_cast<double>(sample()) * ns_per_sample_ / 1e9;
    }

    // Runs one callback, reporting it to the clock the way the audio callback does.
    void run_callback(audio::SampleClock& clock) {
        const int64_t jitter_ns = callbacks_ == 0 ? 0 : jitter_(rng_);
        clock.observe(START_NS, sample(), true_time_ns() + jitter_ns);
        ++callbacks_;
    }

    void step_system_clock(int64_t step_ns) {
        clock_step_ns_ += step_ns;
    }

   private:
    const double ns_per_sample_;
    uint64_t callbacks_ = 0;
    int64_t clock_step_ns_ = 0;
    std::mt19937 rng_{42};
    std::uniform_int_distribution<int64_t> jitter_{-2'000'000, 2'000'000};
};

}  // namespace

TEST(SampleClock, UsesNominalRateBeforeAnyObservation) {
    const audio::SampleClock clock(SAMPLE_RATE_HZ, NUM_CHANNELS);

    EXPECT_EQ(clock.time_of(START_NS, 0), START_NS);
    EXPECT_EQ(clock.time_of(START_NS, SAMPLE_RATE_HZ), START_NS + NS_PER_SECOND);
    EXPECT_EQ(clock.sample_at(START_NS, START_NS + NS_PER_SECOND / 2), SAMPLE_RATE_HZ / 2);
    EXPECT_EQ(clock.sample_at(START_NS, START_NS - NS_PER_SECOND), 0);
}

TEST(SampleClock, NominalTimeDoesNotOverflowOnALongStream) {
    const audio::SampleClock clock(SAMPLE_RATE_HZ, NUM_CHANNELS);
    const int64_t ten_days_seconds = 10 * 24 * 60 * 60;

    EXPECT_EQ(clock.time_of(START_NS, static_cast<uint64_t>(ten_days_seconds) * SAMPLE_RATE_HZ), START_NS + ten_days_seconds * NS_PER_SECOND);
}

class SampleClockDrift : public ::testing::TestWithParam<double> {};

// Counting samples at the nominal rate is off by 11.7 seconds after a day on a
// device that is 135 ppm slow. The clock has to stay within a few milliseconds.
TEST_P(SampleClockDrift, TimestampsFollowTheSystemClockForADay) {
    audio::SampleClock clock(SAMPLE_RATE_HZ, NUM_CHANNELS);
    SimulatedDevice device(GetParam());

    int64_t worst_error_ns = 0;
    while (device.elapsed_seconds() < 24 * 60 * 60) {
        device.run_callback(clock);
        // The clock starts on the nominal rate and needs a few adjustments to settle.
        if (device.elapsed_seconds() > 60) {
            const int64_t error_ns = std::llabs(clock.time_of(START_NS, device.sample()) - device.true_time_ns());
            worst_error_ns = std::max(worst_error_ns, error_ns);
        }
    }

    // The steady-state error is the drift accumulated over one discipline
    // interval (10 ms at 1000 ppm) plus the callback jitter.
    EXPECT_LT(worst_error_ns, 20'000'000);
}

INSTANTIATE_TEST_SUITE_P(DevicePpm, SampleClockDrift, ::testing::Values(0.0, 135.0, -135.0, 1000.0, -1000.0));

TEST(SampleClock, TimestampsAdvanceSmoothly) {
    audio::SampleClock clock(SAMPLE_RATE_HZ, NUM_CHANNELS);
    SimulatedDevice device(135.0);
    const double nominal_callback_ns = 1e9 * FRAMES_PER_CALLBACK / SAMPLE_RATE_HZ;

    int64_t previous_ns = clock.time_of(START_NS, device.sample());
    while (device.elapsed_seconds() < 60 * 60) {
        device.run_callback(clock);
        const int64_t now_ns = clock.time_of(START_NS, device.sample());
        const double advance_ns = static_cast<double>(now_ns - previous_ns);
        ASSERT_GT(advance_ns, nominal_callback_ns * (1.0 - 2 * audio::SampleClock::MAX_SLEW));
        ASSERT_LT(advance_ns, nominal_callback_ns * (1.0 + 2 * audio::SampleClock::MAX_SLEW));
        previous_ns = now_ns;
    }
}

// A client that passes a chunk's end timestamp back as previous_timestamp must
// resume at the sample it stopped on, even if the rate was adjusted in between.
TEST(SampleClock, TimestampKeepsMappingToItsSampleWhileBuffered) {
    audio::SampleClock clock(SAMPLE_RATE_HZ, NUM_CHANNELS);
    SimulatedDevice device(135.0);
    const uint64_t buffered_samples = 30ULL * SAMPLE_RATE_HZ * NUM_CHANNELS;

    std::deque<std::pair<uint64_t, int64_t>> issued;
    while (device.elapsed_seconds() < 30 * 60) {
        device.run_callback(clock);
        issued.emplace_back(device.sample(), clock.time_of(START_NS, device.sample()));

        while (issued.front().first + buffered_samples < device.sample()) {
            issued.pop_front();
        }
        const auto [sample, time_ns] = issued.front();
        ASSERT_EQ(clock.time_of(START_NS, sample), time_ns);
        const uint64_t round_trip = clock.sample_at(START_NS, time_ns);
        ASSERT_TRUE(round_trip == sample || round_trip + 1 == sample) << "sample " << sample << " mapped back to " << round_trip;
    }
}

// A computer without a battery-backed clock boots with the wrong time and is
// corrected once it reaches a time server, often after audio capture started.
TEST(SampleClock, FollowsAStepOfTheSystemClock) {
    audio::SampleClock clock(SAMPLE_RATE_HZ, NUM_CHANNELS);
    SimulatedDevice device(135.0);

    while (device.elapsed_seconds() < 60) {
        device.run_callback(clock);
    }
    device.step_system_clock(60 * 60 * NS_PER_SECOND);
    while (device.elapsed_seconds() < 120) {
        device.run_callback(clock);
    }

    EXPECT_LT(std::llabs(clock.time_of(START_NS, device.sample()) - device.true_time_ns()), 20'000'000);
}
