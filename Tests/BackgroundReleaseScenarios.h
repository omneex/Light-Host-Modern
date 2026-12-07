#pragma once
#include "BackgroundRelease.h"
#include <atomic>
#include <cstring>
#include <memory>

namespace backgroundReleaseTests
{
namespace release = lightHostModern::backgroundRelease;

inline std::string metadata(const std::string& tag = "v2.0.1")
{
    return "{\"tag_name\":\"" + tag + "\",\"html_url\":\"https://github.com/heide-oficial/Light-Host-Modern/releases/tag/"
        + tag + "\",\"draft\":false,\"prerelease\":false}";
}

template<class Condition>
void waitFor(Condition&& condition)
{
    const auto deadline = release::Clock::now() + std::chrono::seconds(2);
    while (!condition())
    {
        REQUIRE(release::Clock::now() < deadline);
        Sleep(1);
    }
}

inline std::optional<std::wstring> finish(release::Checker& checker, release::Clock::time_point now)
{
    waitFor([&] { return !checker.running(); });
    return checker.poll(true, now);
}

inline release::Clock::time_point baselineStart()
{
    return release::Clock::time_point{} + std::chrono::hours(24);
}
}

TEST_CASE("Background release accepts only newer stable metadata from the exact repository", "[update][background-release]")
{
    using namespace backgroundReleaseTests;
    const auto valid = release::newerStableVersion(metadata(), L"2.0.0");
    REQUIRE(valid.has_value());
    REQUIRE(*valid == L"v2.0.1");
    for (const auto* tag : {"v2.0.0", "v1.4.1", "v2.0.1-beta", "v2.00.1", "v2.0"})
        REQUIRE(!release::newerStableVersion(metadata(tag), L"2.0.0").has_value());
    for (const auto* field : {"draft", "prerelease"})
    {
        auto body = metadata();
        const std::string key = std::string("\"") + field + "\":false";
        body.replace(body.find(key), key.size(), std::string("\"") + field + "\":true");
        REQUIRE(!release::newerStableVersion(body, L"2.0.0").has_value());
    }
    auto wrongRepository = metadata();
    wrongRepository.replace(wrongRepository.find("heide-oficial"), std::strlen("heide-oficial"), "unrelated-owner");
    REQUIRE(!release::newerStableVersion(wrongRepository, L"2.0.0").has_value());
    for (const auto& body : {std::string{}, std::string("{}"), std::string("{"),
            std::string("{\"tag_name\":\"v2.0.1\",\"draft\":\"false\",\"prerelease\":false}"),
            std::string(release::maximumResponseBytes + 1, ' '), metadata() + std::string(1, '\0')})
        REQUIRE(!release::newerStableVersion(body, L"2.0.0").has_value());
}

TEST_CASE("Background schedule starts without GUI, repeats at six hours and retries failures after five minutes", "[update][background-release]")
{
    using namespace backgroundReleaseTests;
    using namespace std::chrono;
    const auto start = baselineStart();
    release::Schedule schedule;
    REQUIRE(schedule.shouldCheck(true, false, false, start));
    REQUIRE(!schedule.shouldCheck(true, false, false, start + hours(6) - milliseconds(1)));
    REQUIRE(schedule.shouldCheck(true, false, false, start + hours(6)));
    schedule.failed(start + hours(6));
    REQUIRE(!schedule.shouldCheck(true, false, false, start + hours(6) + minutes(5) - milliseconds(1)));
    REQUIRE(schedule.shouldCheck(true, false, false, start + hours(6) + minutes(5)));
}

TEST_CASE("Background scheduling obeys live preferences and test profiles cannot use the network", "[update][background-release]")
{
    using namespace backgroundReleaseTests;
    using namespace std::chrono;
    const auto start = baselineStart();
    release::Schedule schedule;
    REQUIRE(!schedule.shouldCheck(false, false, false, start));
    REQUIRE(schedule.shouldCheck(true, false, false, start + seconds(1)));
    REQUIRE(!schedule.shouldCheck(false, false, false, start + seconds(2)));
    REQUIRE(schedule.shouldCheck(true, false, false, start + seconds(3)));

    release::Schedule isolated;
    REQUIRE(!isolated.shouldCheck(true, true, false, start));
    REQUIRE(!isolated.shouldCheck(true, true, false, start + hours(7)));
    REQUIRE(isolated.shouldCheck(true, true, true, start + hours(7)));

    release::Checker offline({L"2.0.0", true, {}});
    REQUIRE(!offline.poll(true, start).has_value());
    REQUIRE(!offline.running());
    REQUIRE(!offline.poll(true, start + hours(7)).has_value());
    REQUIRE(!offline.running());
}

TEST_CASE("Host and UI notification paths deduplicate normalized releases only within the current run", "[update][background-release]")
{
    using namespace backgroundReleaseTests;
    for (const auto* first : {L"v2.0.1", L"2.0.1"})
    {
        release::NotificationHistory history;
        REQUIRE(history.shouldNotify(first));
        // The common host delivery endpoint records both host-initiated and UI IPC notices.
        history.didNotify(first);
        for (const auto* equivalent : {L"v2.0.1", L"V2.0.1", L"2.0.1"})
            REQUIRE(!history.shouldNotify(equivalent));
        REQUIRE(history.shouldNotify(L"2.0.2"));
        REQUIRE(!history.shouldNotify(L"invalid"));
        release::NotificationHistory restarted;
        REQUIRE(restarted.shouldNotify(first));
    }
}

TEST_CASE("Checker discovers a release without GUI and does not fetch again before the six-hour boundary", "[update][background-release]")
{
    using namespace backgroundReleaseTests;
    using namespace std::chrono;
    const auto start = baselineStart();
    std::atomic<unsigned> calls{0};
    release::Checker checker({L"2.0.0", true, {}}, [&](HANDLE) {
        ++calls;
        return metadata();
    });
    checker.poll(true, start);
    REQUIRE(finish(checker, start) == std::optional<std::wstring>(L"v2.0.1"));
    REQUIRE(!checker.poll(true, start + hours(6) - milliseconds(1)).has_value());
    REQUIRE(calls == 1);
    checker.poll(true, start + hours(6));
    REQUIRE(finish(checker, start + hours(6)).has_value());
    REQUIRE(calls == 2);
}

TEST_CASE("No newer release is silent and an HTTP failure is retried without crashing the host", "[update][background-release]")
{
    using namespace backgroundReleaseTests;
    using namespace std::chrono;
    const auto start = baselineStart();
    std::atomic<unsigned> calls{0};
    release::Checker checker({L"2.0.0", true, {}}, [&](HANDLE) {
        if (++calls == 1)
            throw std::runtime_error("fixture_http_503");
        return metadata("v2.0.0");
    });
    checker.poll(true, start);
    REQUIRE(!finish(checker, start).has_value());
    checker.poll(true, start + minutes(5) - milliseconds(1));
    REQUIRE(calls == 1);
    REQUIRE(!checker.running());
    checker.poll(true, start + minutes(5));
    REQUIRE(!finish(checker, start + minutes(5)).has_value());
    REQUIRE(calls == 2);
    checker.poll(true, start + minutes(6));
    REQUIRE(calls == 2);
    REQUIRE(!checker.running());
}

TEST_CASE("Disabling an in-flight check cancels and discards its result; live enable starts a fresh check", "[update][background-release]")
{
    using namespace backgroundReleaseTests;
    using namespace std::chrono;
    const auto start = baselineStart();
    std::atomic<unsigned> calls{0};
    std::atomic<bool> cancelled{false};
    release::Checker checker({L"2.0.0", true, {}}, [&](HANDLE cancel) {
        if (++calls == 1)
            cancelled = WaitForSingleObject(cancel, 5000) == WAIT_OBJECT_0;
        return metadata();
    });
    checker.poll(true, start);
    waitFor([&] { return calls.load() == 1; });
    REQUIRE(!checker.poll(false, start + seconds(1)).has_value());
    waitFor([&] { return !checker.running(); });
    REQUIRE(cancelled.load());
    REQUIRE(!checker.poll(false, start + seconds(1)).has_value());
    checker.poll(true, start + seconds(2));
    REQUIRE(finish(checker, start + seconds(2)).has_value());
    REQUIRE(calls == 2);
}

TEST_CASE("Checker destruction cancels and joins an outstanding request without a late callback", "[update][background-release]")
{
    using namespace backgroundReleaseTests;
    using namespace std::chrono;
    const auto start = baselineStart();
    std::atomic<bool> entered{false}, exited{false}, cancelled{false};
    auto checker = std::make_unique<release::Checker>(release::Checker::Config{L"2.0.0", true, {}}, [&](HANDLE cancel) {
        entered = true;
        cancelled = WaitForSingleObject(cancel, 5000) == WAIT_OBJECT_0;
        exited = true;
        return metadata();
    });
    checker->poll(true, start);
    waitFor([&] { return entered.load(); });
    const auto began = release::Clock::now();
    checker.reset();
    REQUIRE(cancelled.load());
    REQUIRE(exited.load());
    REQUIRE(release::Clock::now() - began < seconds(2));
}
