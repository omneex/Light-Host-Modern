#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
using namespace lightHostModern::tests::harness;
namespace
{
juce::var mixerNode(const juce::var &snapshot, const juce::var &id = {})
{
    if (auto *nodes = snapshot["operating"]["graph"]["nodes"].getArray())
        for (const auto &node : *nodes)
            if (id.isVoid() ? node["kind"].toString() == "mixer" : node["id"] == id)
                return node;
    return {};
}
void mixerChange(IsolatedHostFixture &host, juce::var request)
{
    const auto snapshot = host.snapshot();
    setJsonProperty(request, "revision", snapshot["chainVersion"].toString());
    setJsonProperty(request, "profileId", snapshot["operating"]["activeProfile"]);
    setJsonProperty(request, "generation", snapshot["operating"]["generation"].toString());
    REQUIRE(host.mutate("operating-command", makeJsonArray({request}))["status"].toString() == "ok");
}
} // namespace
TEST_CASE("Mixer channel edits survive undo redo and restart", "[integration][mixer]")
{
    HostFixtureOptions options;
    options.passNoAudioFlag = false;
    IsolatedHostFixture host(L"mixer-colors", options);
    host.start();
    mixerChange(host, makeJsonObject({{"action", "mode"}, {"mode", "chain"}, {"discard", true}}));
    host.stop(10000);
    host.start();
    REQUIRE(host.snapshot()["operating"]["mode"].toString() == "chain");
    mixerChange(host, makeJsonObject({{"action", "add"}, {"kind", "mixer"}, {"x", 300}, {"y", 200}}));
    const auto id = mixerNode(host.snapshot())["id"];
    REQUIRE_FALSE(id.isVoid());
    mixerChange(host, makeJsonObject(
                          {{"action", "mixer-channels"}, {"id", id}, {"output", false}, {"removePair", -1}}));
    mixerChange(host, makeJsonObject(
                          {{"action", "mixer-channels"}, {"id", id}, {"output", true}, {"removePair", -1}}));
    auto mixer = mixerNode(host.snapshot(), id);
    REQUIRE(static_cast<int>(mixer["inputs"]) == 10);
    REQUIRE(static_cast<int>(mixer["outputs"]) == 4);
    REQUIRE(mixer["gains"].getArray() != nullptr);
    REQUIRE(mixer["gains"].getArray()->size() == 5);
    mixerChange(host, makeJsonObject(
                          {{"action", "mixer-channels"}, {"id", id}, {"output", false}, {"removePair", 1}}));
    mixerChange(host, makeJsonObject({{"action", "undo"}}));
    REQUIRE(static_cast<int>(mixerNode(host.snapshot(), id)["inputs"]) == 10);
    mixerChange(host, makeJsonObject({{"action", "redo"}}));
    host.stop(10000);
    host.start();
    mixer = mixerNode(host.snapshot(), id);
    REQUIRE(static_cast<int>(mixer["inputs"]) == 8);
    REQUIRE(static_cast<int>(mixer["outputs"]) == 4);
    REQUIRE(mixer["gains"].getArray() != nullptr);
    REQUIRE(mixer["gains"].getArray()->size() == 4);
    host.stop(10000);
}
