#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <set>

using namespace lightHostModern::tests::harness;

// Port of Tests/ScanIntegrationTests.ps1 (default invocation).
TEST_CASE("Scan failures retain identity and revision across retry", "[integration][scan]")
{
    HostFixtureOptions options;
    options.passNoAudioFlag = false;
    IsolatedHostFixture host(L"scan", options);
    host.start();
    auto snapshot = host.snapshot();
    REQUIRE(snapshot["diagnostics"]["recoveryState"].toString() == "suspended");
    REQUIRE(host.mutate("begin-plugin-scan")["status"].toString() == "ok");
    juce::String paths;
    for (int i = 0; i <= 150; ++i)
    {
        if (i)
            paths += ";";
        paths += juce::String((host.directory() / (L"missing-audio-" + std::to_wstring(i))).c_str());
    }
    REQUIRE(host.mutate("scan-plugin-path", makeJsonArray({paths}))["status"].toString() == "ok");
    auto waitIdle = [&]()
    {
        const auto deadline = GetTickCount64() + 45000;
        auto status = host.request("plugin-scan-status");
        while (static_cast<bool>(status["active"]) && GetTickCount64() < deadline)
        {
            Sleep(100);
            status = host.request("plugin-scan-status");
        }
        REQUIRE_FALSE(static_cast<bool>(status["active"]));
        return status;
    };
    auto status = waitIdle();
    const int count = static_cast<int>(status["failureCount"]);
    REQUIRE(count >= 151);
    juce::Array<juce::var> items;
    std::set<juce::String> ids;
    while (items.size() < count)
    {
        auto args = makeJsonObject({{"scanId", status["scanId"]},
                                    {"revision", status["revision"]},
                                    {"offset", items.size()},
                                    {"limit", 100}});
        auto page = host.request("plugin-scan-failures", makeJsonArray({args}));
        REQUIRE(page["status"].toString() == "ok");
        auto *failures = page["failures"].getArray();
        REQUIRE(failures != nullptr);
        REQUIRE(failures->size() >= 1);
        REQUIRE(failures->size() <= 100);
        for (auto &item : *failures)
        {
            REQUIRE(ids.insert(item["id"].toString()).second);
            REQUIRE(item["path"].toString().startsWith(juce::String(host.directory().c_str())));
            REQUIRE(item["kind"].toString() == "enumeration");
            REQUIRE(static_cast<int>(item["attempt"]) == 1);
            items.add(item);
        }
    }
    auto selected = items.getLast()["id"];
    auto retry = makeJsonObject({{"scanId", status["scanId"]},
                                 {"revision", status["revision"]},
                                 {"ids", juce::var(makeJsonArray({selected}))}});
    REQUIRE(host.mutate("retry-plugin-scan-selection", makeJsonArray({retry}))["status"].toString() == "ok");
    auto retried = waitIdle();
    auto staleArgs = makeJsonObject(
        {{"scanId", status["scanId"]}, {"revision", status["revision"]}, {"offset", 0}, {"limit", 100}});
    REQUIRE(host.request("plugin-scan-failures", makeJsonArray({staleArgs}))["error"]["code"].toString() ==
            "stale_revision");
    auto lastArgs = makeJsonObject({{"scanId", retried["scanId"]},
                                    {"revision", retried["revision"]},
                                    {"offset", items.size() - 1},
                                    {"limit", 100}});
    auto last = host.request("plugin-scan-failures", makeJsonArray({lastArgs}));
    REQUIRE(last["failures"].getArray() != nullptr);
    REQUIRE_FALSE(last["failures"].getArray()->isEmpty());
    REQUIRE(last["failures"][0]["id"] == selected);
    REQUIRE(static_cast<int>(last["failures"][0]["attempt"]) == 2);
    snapshot = host.snapshot();
    REQUIRE(snapshot["diagnostics"]["sampleRate"].isVoid());
    REQUIRE(snapshot["diagnostics"]["recoveryState"].toString() == "suspended");
    host.request("quit-host");
    REQUIRE(host.waitForExit(10000));
}
