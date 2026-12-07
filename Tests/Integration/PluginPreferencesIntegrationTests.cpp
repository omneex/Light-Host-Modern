#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>

using namespace lightHostModern::tests::harness;

namespace
{
juce::var findPreferencePlugin(const juce::var &snapshot, const juce::var &id)
{
    if (auto *list = snapshot["knownPluginList"].getArray())
        for (const auto &plugin : *list)
            if (plugin["knownId"] == id)
                return plugin;
    return {};
}
} // namespace

TEST_CASE("Plugin aliases and diagnostics preferences persist", "[integration][plugin-preferences]")
{
    IsolatedHostFixture host(L"preferences");
    host.writeUiSettingsFixture(2);
    const std::vector<std::wstring> args{L"--no-restore-active-plugins"};
    host.start(args);
    auto snapshot = host.snapshot();
    REQUIRE(static_cast<bool>(snapshot["diagnosticsEnabled"]));
    REQUIRE_FALSE(static_cast<bool>(snapshot["audioSelection"]["driverAvailable"]));
    auto *list = snapshot["knownPluginList"].getArray();
    REQUIRE(list != nullptr);
    REQUIRE(list->size() == 2);
    const auto plugin = (*list)[0];
    const auto other = (*list)[1];
    const auto original = plugin["originalName"];
    const auto id = plugin["knownId"];
    REQUIRE(host.mutate("rename-known-plugin", makeJsonArray({id, "Studio Reverb"}))["status"].toString() ==
            "ok");
    const auto details = host.request("known-plugin-details", makeJsonArray({id}));
    REQUIRE(details["name"] == original);
    REQUIRE(details["customName"].toString() == "Studio Reverb");
    REQUIRE(host.mutate("rename-known-plugin", makeJsonArray({id, "bad\nname"}))["status"].toString() ==
            "error");
    REQUIRE(host.mutate("set-diagnostics-enabled", makeJsonArray({false}))["status"].toString() == "ok");
    snapshot = host.snapshot();
    REQUIRE_FALSE(static_cast<bool>(snapshot["diagnosticsEnabled"]));
    REQUIRE(snapshot["diagnostics"]["hostCpuPercent"].isVoid());
    REQUIRE(snapshot["diagnostics"]["workerCpuPercent"].isVoid());
    REQUIRE(host.mutate("measure-callbacks", makeJsonArray({1, 1}))["status"].toString() == "error");
    REQUIRE(sendHostRequest(host.metersPipeName(), "meter-levels")["status"].toString() == "ok");
    host.stop(10000);
    host.start(args);
    snapshot = host.snapshot();
    REQUIRE_FALSE(static_cast<bool>(snapshot["diagnosticsEnabled"]));
    auto restored = findPreferencePlugin(snapshot, id);
    REQUIRE(restored["name"].toString() == "Studio Reverb");
    REQUIRE(restored["originalName"] == original);
    REQUIRE(findPreferencePlugin(snapshot, other["knownId"])["name"] == other["name"]);
    REQUIRE(host.mutate("rename-known-plugin", makeJsonArray({id, ""}))["status"].toString() == "ok");
    REQUIRE(host.mutate("set-diagnostics-enabled", makeJsonArray({true}))["status"].toString() == "ok");
    host.stop(10000);
    host.start(args);
    snapshot = host.snapshot();
    REQUIRE(static_cast<bool>(snapshot["diagnosticsEnabled"]));
    restored = findPreferencePlugin(snapshot, id);
    REQUIRE(restored["name"] == original);
    REQUIRE(restored["customName"].toString().isEmpty());
    host.stop(10000);
}
