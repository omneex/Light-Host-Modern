#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <chrono>
#include <vector>

using namespace lightHostModern::tests::harness;

TEST_CASE("Meter transport stays independent of command clients", "[integration][meter-transport]")
{
    IsolatedHostFixture host(L"meter-transport");
    host.start();
    const auto snapshot = host.snapshot();
    REQUIRE_FALSE(static_cast<bool>(snapshot["audioSelection"]["driverAvailable"]));
    const auto first = sendHostRequest(host.metersPipeName(), "meter-levels");
    REQUIRE(first["status"].toString() == "ok");
    REQUIRE(static_cast<double>(first["inputPeak"]) == 0.0);
    REQUIRE(static_cast<double>(first["outputPeak"]) == 0.0);
    RequestOptions mutationOptions;
    mutationOptions.session = host.hostSession();
    const auto wrong =
        sendHostRequest(host.metersPipeName(), "set-global-mute", makeJsonArray({true}), mutationOptions);
    REQUIRE(wrong["status"].toString() == "error");
    REQUIRE(wrong["error"]["code"].toString() == "wrong_transport");

    auto blocked = PipeConnection::connect(host.pipeName(), 2000);
    std::vector<double> durations;
    for (int i = 0; i < 20; ++i)
    {
        const auto started = std::chrono::steady_clock::now();
        RequestOptions options;
        options.timeoutMs = 1000;
        const auto response = sendHostRequest(host.metersPipeName(), "meter-levels", {}, options);
        durations.push_back(
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
        REQUIRE(response["status"].toString() == "ok");
        REQUIRE(response["hostSession"].toString() == snapshot["hostSession"].toString());
    }
    blocked.close();
    std::sort(durations.begin(), durations.end());
    REQUIRE(durations[18] <= 150.0);
    REQUIRE(host.snapshot()["globalMuted"] == snapshot["globalMuted"]);
    auto pending = PipeConnection::connect(host.metersPipeName(), 2000);
    const auto quit = host.request("quit-host", {}, mutationOptions);
    REQUIRE((quit["status"].toString() == "ok" || quit["status"].toString() == "operation"));
    REQUIRE(host.waitForExit(3000));
}
