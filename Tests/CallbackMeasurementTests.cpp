#include "CallbackMeasurement.h"
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <stdexcept>
#include <thread>

TEST_CASE("CallbackMeasurement quantile bucket upper bounds respect error and overflow limits", "[callback-measurement][unit]")
{
    using Measurement = lightHostModern::CallbackMeasurement;

    for (unsigned exponent = 0; exponent < 64; ++exponent)
    {
        for (auto offset : {0ull, 1ull, 17ull, 255ull})
        {
            const auto value = (std::uint64_t{1} << exponent) | offset;
            const auto upper = Measurement::upperBound(Measurement::bucket(value));
            REQUIRE(upper >= value);
            REQUIRE(static_cast<long double>(upper - value) <= value / 256.0L);
        }
    }

    REQUIRE(Measurement::upperBound(Measurement::bucket(UINT64_MAX)) == UINT64_MAX);
}

TEST_CASE("CallbackMeasurement excludes warmup/end boundaries and prevents overwriting completed runs", "[callback-measurement][unit]")
{
    using Measurement = lightHostModern::CallbackMeasurement;

    Measurement meter;
    REQUIRE_FALSE(meter.enabled());
    REQUIRE(meter.snapshot().phase == Measurement::Phase::disabled);

    meter.configure(1000, 1, 2);
    meter.record(100, 900, 64); // Warmup's longest callback must be excluded.
    meter.record(1099, 1100, 64);
    for (unsigned i = 0; i < 100; ++i)
        meter.record(1100 + i * 20, 1101 + i * 20 + i, 128);
    REQUIRE_FALSE(meter.snapshot().quantilesAvailable);

    meter.record(3100, 4100, 256); // The end boundary also must be excluded.
    const auto result = meter.snapshot();
    REQUIRE(result.phase == Measurement::Phase::completed);
    REQUIRE(result.quantilesAvailable);
    REQUIRE(result.callbacks == 100);
    REQUIRE(result.samples == 12800);
    REQUIRE(result.totalTicks == 5050);
    REQUIRE(result.p95UpperTicks == 95);
    REQUIRE(result.p99UpperTicks == 99);
    REQUIRE(result.maximumTicks == 100);

    REQUIRE_THROWS_AS(meter.configure(1000, 0, 1), std::invalid_argument);
}

TEST_CASE("CallbackMeasurement concurrent reader snapshots observe complete histograms", "[callback-measurement][unit]")
{
    using Measurement = lightHostModern::CallbackMeasurement;

    Measurement concurrent;
    concurrent.configure(100000, 0, 1);
    std::thread writer([&] {
        for (unsigned i = 1; i <= 100001; ++i)
            concurrent.record(i, i + 2, 32);
    });

    bool incompleteRead = false;
    while (concurrent.enabled())
    {
        const auto partial = concurrent.snapshot();
        if (partial.quantilesAvailable && partial.p99UpperTicks != 2)
            incompleteRead = true;
    }
    writer.join();

    REQUIRE_FALSE(incompleteRead);
    REQUIRE(concurrent.snapshot().callbacks == 100000);
}

TEST_CASE("CallbackMeasurement stop marks measurement interrupted", "[callback-measurement][unit]")
{
    using Measurement = lightHostModern::CallbackMeasurement;

    Measurement stopped;
    stopped.configure(1000, 0, 1);
    stopped.record(100, 108, 64);
    stopped.stop();

    const auto snapshot = stopped.snapshot();
    REQUIRE(snapshot.phase == Measurement::Phase::interrupted);
    REQUIRE(snapshot.maximumTicks == 8);
}
