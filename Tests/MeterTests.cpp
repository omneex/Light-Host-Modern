#include "AudioMeters.h"
#include "MeterScale.h"
#include "ProcessMetrics.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

TEST_CASE("CpuUsageSampler enforces 1 Hz cadence and handles unavailable counters", "[meter][unit]")
{
    using namespace lightHostModern;

    CpuUsageSampler cpu;
    REQUIRE_FALSE(cpu.sample(0, 1000, 4).has_value());
    REQUIRE(cpu.sample(10000000, 2000, 4) == 25.0);
    REQUIRE(cpu.sample(20000000, 2500, 4) == 25.0);
    REQUIRE(cpu.sample(20000000, 3000, 4) == 25.0);
    REQUIRE(cpu.sample(20000000, 4000, 4) == 0.0);
    REQUIRE_FALSE(cpu.sample({}, 5000, 4).has_value());
}

TEST_CASE("AudioMeters sliding RMS, peak hold, clipping resets, and NaN isolation", "[meter][unit]")
{
    using namespace lightHostModern;

    AudioMeters meter;
    meter.prepare(1000, 2);
    std::vector<float> first(300, .5f), second(300, .25f);
    const float* data[]{first.data(), second.data()};

    meter.process(data, 2, 300);
    auto result = meter.snapshot();
    REQUIRE(std::abs(result.aggregate.rms - .5f) < 1e-6);
    REQUIRE(result.channelCount == 2);

    std::fill(first.begin(), first.end(), 0.0f);
    std::fill(second.begin(), second.end(), 0.0f);
    meter.process(data, 2, 150);
    REQUIRE(std::abs(meter.snapshot().aggregate.rms - std::sqrt(.125f)) < 1e-6);

    meter.process(data, 2, 150);
    REQUIRE(meter.snapshot().aggregate.rms == 0.0f);

    second[0] = 2.0f;
    meter.process(data, 2, 1);
    REQUIRE(meter.snapshot().aggregate.peak == 2.0f);
    REQUIRE(meter.snapshot().channels[1].clipped);

    second[0] = 0.0f;
    for (int index = 0; index < 1499; ++index)
        meter.process(data, 2, 1);
    REQUIRE(meter.snapshot().aggregate.peakHold == 2.0f);

    meter.process(data, 2, 1);
    REQUIRE(meter.snapshot().aggregate.peakHold == 0.0f);
    REQUIRE(meter.snapshot().aggregate.clipped);

    meter.resetClipping(0);
    REQUIRE(meter.snapshot().channels[1].clipped);

    meter.resetClipping(1);
    REQUIRE_FALSE(meter.snapshot().aggregate.clipped);

    first[0] = std::numeric_limits<float>::quiet_NaN();
    meter.process(data, 2, 1);
    REQUIRE(meter.snapshot().channels[0].clipped);
    REQUIRE(std::isfinite(meter.snapshot().aggregate.rms));

    meter.prepare(48000, 2);
    REQUIRE(meter.snapshot().channels[0].clipped);

    meter.resetClipping();
    REQUIRE_FALSE(meter.snapshot().aggregate.clipped);
}

TEST_CASE("AudioMeters handles 2 to 256 channels and disconnected inputs", "[meter][unit]")
{
    using namespace lightHostModern;

    AudioMeters meter;
    for (int channels : {2, 32, 64, 256})
    {
        meter.prepare(48000, channels);
        std::vector<float> sine(14400);
        for (size_t i = 0; i < sine.size(); ++i)
            sine[i] = .5f * std::sin(static_cast<float>(i * 2 * 3.141592653589793 * 1000 / 48000));
        std::vector<const float*> pointers(static_cast<size_t>(channels), sine.data());

        meter.process(pointers.data(), channels, static_cast<int>(sine.size()));
        const auto active = meter.snapshot();
        REQUIRE(active.channelCount == channels);
        REQUIRE(std::abs(active.aggregate.rms - .353553f) < 1e-5);

        meter.process(nullptr, 0, static_cast<int>(sine.size()));
        REQUIRE(meter.snapshot().aggregate.rms < 1e-6);
    }
}

TEST_CASE("MeterScale dB conversion and PresentationPeak hold behavior", "[meter][unit]")
{
    using namespace lightHostModern;

    REQUIRE(meterSegments(amplitudeDb(.001)) == 0);
    REQUIRE(meterSegments(amplitudeDb(1)) == 28);
    REQUIRE(std::abs(amplitudeDb(2) - 6.020599913) < 1e-6);
    REQUIRE_FALSE(std::isfinite(amplitudeDb(0)));

    PresentationPeak presentation;
    presentation.process(1, 64, 48000);
    for (int i = 0; i < 30; ++i)
        presentation.process(0, 64, 48000);
    REQUIRE(presentation.read() == 1);

    for (int i = 0; i < 50; ++i)
        presentation.process(0, 64, 48000);
    REQUIRE(presentation.read() == 0);
}
