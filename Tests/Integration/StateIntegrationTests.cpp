#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
using namespace lightHostModern::tests::harness;

// Tests/StateIntegrationTests.ps1, default invocation.
TEST_CASE("Snapshots and event transport preserve state revisions", "[integration][state]")
{
    IsolatedHostFixture host(L"state");
    host.writeLegacySettingsFixture();
    host.start();
    auto manifest = host.request("snapshot-manifest");
    REQUIRE_FALSE(manifest["snapshotId"].toString().isEmpty());
    REQUIRE(static_cast<int>(manifest["collections"]["activePlugins"]) == 2);
    REQUIRE(manifest["activePlugins"].isVoid());
    auto pageArgs = [&](const juce::var &id, int limit)
    {
        return makeJsonArray({makeJsonObject(
            {{"snapshotId", id}, {"collection", "activePlugins"}, {"offset", 0}, {"limit", limit}})});
    };
    auto page = host.request("snapshot-page", pageArgs(manifest["snapshotId"], 1));
    REQUIRE(page["items"].getArray() != nullptr);
    REQUIRE(page["items"].getArray()->size() == 1);
    REQUIRE_FALSE(static_cast<bool>(page["items"][0]["bypassed"]));
    auto id = page["items"][0]["instanceId"];
    auto eventsArgs = [&](const juce::var &session, const juce::var &sequence, int wait)
    {
        return makeJsonArray(
            {makeJsonObject({{"hostSession", session}, {"afterSequence", sequence}, {"waitMs", wait}})});
    };
    auto startEvents = [&](const juce::var &m)
    {
        auto connection = PipeConnection::connect(host.eventsPipeName());
        auto wire =
            makeJsonObject({{"version", 5},
                            {"id", "event-read"},
                            {"command", "events"},
                            {"args", juce::var(eventsArgs(m["hostSession"], m["eventSequence"], 4000))}});
        connection.writeMessage(juce::JSON::toString(wire, true).toStdString());
        return startPendingRead(std::move(connection));
    };
    auto pending = startEvents(manifest);
    Sleep(100);
    auto start = GetTickCount64();
    auto result = host.mutate("toggle-bypass", makeJsonArray({id}));
    REQUIRE(result["status"].toString() == "ok");
    REQUIRE(GetTickCount64() - start <= 2000);
    auto event = pending.completeJson(5000);
    auto hasId = [&](const juce::var &e)
    {
        auto *chain = e["changes"]["chain"].getArray();
        return chain != nullptr && chain->contains(id);
    };
    auto deadline = GetTickCount64() + 5000;
    while (event["hostSession"] == manifest["hostSession"] && !hasId(event) && GetTickCount64() < deadline)
        event = sendHostRequest(host.eventsPipeName(), "events",
                                eventsArgs(manifest["hostSession"], event["sequence"], 1000));
    REQUIRE(event["hostSession"] == manifest["hostSession"]);
    REQUIRE(static_cast<juce::int64>(event["sequence"]) >
            static_cast<juce::int64>(manifest["eventSequence"]));
    REQUIRE(hasId(event));
    auto oldPage = host.request("snapshot-page", pageArgs(manifest["snapshotId"], 100));
    REQUIRE(oldPage["items"].getArray() != nullptr);
    REQUIRE_FALSE(oldPage["items"].getArray()->isEmpty());
    REQUIRE_FALSE(static_cast<bool>(oldPage["items"][0]["bypassed"]));
    auto latest = host.request("snapshot-manifest");
    auto newPage = host.request("snapshot-page", pageArgs(latest["snapshotId"], 100));
    REQUIRE(newPage["items"].getArray() != nullptr);
    REQUIRE_FALSE(newPage["items"].getArray()->isEmpty());
    REQUIRE(static_cast<bool>(newPage["items"][0]["bypassed"]));
    REQUIRE(static_cast<juce::int64>(latest["eventSequence"]) >= static_cast<juce::int64>(event["sequence"]));
    REQUIRE(sendHostRequest(host.eventsPipeName(), "events", eventsArgs("old-host", 0, 0))["error"]["code"]
                .toString() == "host_restarted");
    REQUIRE(static_cast<bool>(sendHostRequest(
        host.eventsPipeName(), "events", eventsArgs(latest["hostSession"], 999999, 0))["resyncRequired"]));
    auto selection =
        makeJsonObject({{"backend", "Unavailable test backend " + juce::Uuid().toString()},
                        {"input", "Missing input"},
                        {"output", "Missing output"},
                        {"inputMask", "0"},
                        {"outputMask", "0"},
                        {"defaultInputChannels", true},
                        {"defaultOutputChannels", true},
                        {"sampleRate", 0},
                        {"bufferSize", 0},
                        {"expectedGeneration", host.snapshot()["audioSelection"]["generation"].toString()}});
    auto accepted = host.request("select-audio-device", makeJsonArray({selection}));
    REQUIRE(accepted["status"].toString() == "operation");
    auto rejected = waitHostOperation(host.pipeName(), accepted);
    REQUIRE(rejected["status"].toString() == "error");
    REQUIRE(rejected["error"]["code"].toString() == "audio_configuration_failed");
    REQUIRE(rejected["error"]["message"] == rejected["audioSelection"]["error"]);
    REQUIRE_FALSE(static_cast<bool>(rejected["audioSelection"]["driverAvailable"]));
    REQUIRE(rejected["audioSelection"]["attempted"]["backend"] == selection["backend"]);
    REQUIRE(rejected["audioSelection"]["attempted"]["input"] == selection["input"]);
    REQUIRE(rejected["audioSelection"]["attemptedEffective"].isVoid());
    latest = host.request("snapshot-manifest");
    auto shutdownRead = startEvents(latest);
    host.request("quit-host");
    REQUIRE(host.waitForExit(3000));
}
