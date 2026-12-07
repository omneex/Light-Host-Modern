#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <fstream>
#include <thread>
#include <vector>
using namespace lightHostModern::tests::harness;
namespace
{
struct QuitGate
{
    std::filesystem::path path;
    ~QuitGate()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};
} // namespace
TEST_CASE("Command workers preserve mutation order and quit grace", "[integration][host-command-concurrency]")
{
    IsolatedHostFixture host(L"command-workers");
    host.start();
    const auto initial = host.snapshot();
    REQUIRE_FALSE(static_cast<bool>(initial["audioSelection"]["driverAvailable"]));
    std::vector<PipeConnection> idle;
    idle.push_back(PipeConnection::connect(host.pipeName(), 2000));
    RequestOptions quick;
    quick.timeoutMs = 1000;
    const auto healthy = host.request("hello", {}, quick);
    REQUIRE(healthy["status"].toString() == "ok");
    REQUIRE(healthy["hostSession"] == initial["hostSession"]);
    while (idle.size() < 4)
        idle.push_back(PipeConnection::connect(host.pipeName(), 2000));
    DWORD connectionError = 0;
    auto extra = PipeConnection::tryConnect(host.pipeName(), 250, &connectionError);
    REQUIRE_FALSE(extra.has_value());
    REQUIRE((connectionError == ERROR_PIPE_BUSY || connectionError == ERROR_SEM_TIMEOUT));
    idle.pop_back();
    idle.pop_back();
    auto unacknowledged = PipeConnection::connect(host.pipeName(), 2000);
    const juce::String firstId = juce::Uuid().toString().removeCharacters("-");
    auto wire = makeJsonObject({{"version", 5},
                                {"id", firstId},
                                {"hostSession", host.hostSession()},
                                {"command", "set-global-mute"},
                                {"args", juce::var(makeJsonArray({true}))}});
    const auto json = juce::JSON::toString(wire, true).toStdString();
    unacknowledged.writeMessage(json, 1500);
    const auto first = juce::JSON::parse(juce::String::fromUTF8(unacknowledged.readMessage(1500).c_str()));
    REQUIRE(first["status"].toString() == "operation");
    REQUIRE(first["operationId"].toString() == firstId);
    const auto second = host.request("set-global-mute", makeJsonArray({false}), quick);
    REQUIRE(waitHostOperation(host.pipeName(), first)["status"].toString() == "ok");
    REQUIRE(waitHostOperation(host.pipeName(), second)["status"].toString() == "ok");
    RequestOptions replayOptions;
    replayOptions.requestId = firstId;
    replayOptions.session = host.hostSession();
    const auto replay = host.request("set-global-mute", makeJsonArray({true}), replayOptions);
    REQUIRE(waitHostOperation(host.pipeName(), replay)["status"].toString() == "ok");
    REQUIRE_FALSE(static_cast<bool>(host.snapshot()["globalMuted"]));
    const auto confirmed =
        host.request("operation-status", makeJsonArray({firstId, host.hostSession()}), quick);
    REQUIRE(confirmed["status"].toString() == "operation");
    REQUIRE(confirmed["operationState"].toString() == "completed");
    REQUIRE(confirmed["result"]["status"].toString() == "ok");
    unacknowledged.close();
    QuitGate gate{host.directory() / L"hold-quit-grace"};
    {
        std::ofstream f(gate.path);
        REQUIRE(f.good());
    }
    const auto quit = host.request("quit-host", {}, quick);
    REQUIRE(quit["status"].toString() == "operation");
    PipeConnection quitStatusPipe;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    for (;;)
    {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        auto candidate = PipeConnection::connect(host.pipeName(), 2000);
        auto statusWire =
            makeJsonObject({{"version", 5},
                            {"id", juce::Uuid().toString().removeCharacters("-")},
                            {"hostSession", host.hostSession()},
                            {"command", "operation-status"},
                            {"args", juce::var(makeJsonArray({quit["operationId"], host.hostSession()}))}});
        candidate.writeMessage(juce::JSON::toString(statusWire, true).toStdString(), 1500);
        const auto status = juce::JSON::parse(juce::String::fromUTF8(candidate.readMessage(1500).c_str()));
        if (status["status"].toString() == "operation" && status["operationState"].toString() == "completed")
        {
            REQUIRE(status["result"]["status"].toString() == "ok");
            quitStatusPipe = std::move(candidate);
            break;
        }
        candidate.writeReceipt(1000);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    const auto before = host.snapshot(1000);
    REQUIRE_FALSE(static_cast<bool>(before["globalMuted"]));
    replayOptions.timeoutMs = 1000;
    const auto graceReplay = host.request("set-global-mute", makeJsonArray({true}), replayOptions);
    REQUIRE(graceReplay["status"].toString() == "operation");
    REQUIRE(graceReplay["operationId"].toString() == firstId);
    REQUIRE(graceReplay["operationState"].toString() == "completed");
    REQUIRE(graceReplay["result"]["status"].toString() == "ok");
    const auto during = host.snapshot(1000);
    REQUIRE_FALSE(static_cast<bool>(during["globalMuted"]));
    REQUIRE(during["chainVersion"] == before["chainVersion"]);
    const auto conflict = host.request("set-global-mute", makeJsonArray({false}), replayOptions);
    REQUIRE(conflict["status"].toString() == "error");
    REQUIRE(conflict["error"]["code"].toString() == "request_id_conflict");
    RequestOptions freshOptions = quick;
    freshOptions.requestId = juce::Uuid().toString().removeCharacters("-");
    const auto fresh = host.request("set-global-mute", makeJsonArray({true}), freshOptions);
    REQUIRE(fresh["status"].toString() == "error");
    REQUIRE(fresh["error"]["code"].toString() == "shutting_down");
    const auto freshStatus =
        host.request("operation-status", makeJsonArray({freshOptions.requestId, host.hostSession()}), quick);
    REQUIRE(freshStatus["status"].toString() == "error");
    REQUIRE(freshStatus["error"]["code"].toString() == "operation_unknown");
    quitStatusPipe.writeReceipt(1000);
    std::filesystem::remove(gate.path);
    REQUIRE(host.waitForExit(2500));
}
