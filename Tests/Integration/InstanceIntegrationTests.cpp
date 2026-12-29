#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
using namespace lightHostModern::tests::harness;

// Default Tests/InstanceIntegrationTests.ps1 scenario.
TEST_CASE("Legacy plugin instances retain identity through edits and restart", "[integration][instance]")
{
    HostFixtureOptions options;
    options.passNoAudioFlag = false;
    IsolatedHostFixture host(L"instances", options);
    host.writeLegacySettingsFixture();
    const auto originalHash = sha256FileHex(host.settingsFilePath());
    host.start();
    auto snapshot = host.snapshot();
    const juce::String first = "22222222222222222222222222222222",
                       second = "11111111111111111111111111111111";
    REQUIRE(snapshot["activePlugins"].getArray() != nullptr);
    REQUIRE(snapshot["activePlugins"].getArray()->size() == 2);
    REQUIRE(snapshot["activePlugins"][0]["instanceId"].toString() == first);
    REQUIRE(snapshot["activePlugins"][1]["instanceId"].toString() == second);
    REQUIRE(snapshot["diagnostics"]["sampleRate"].isVoid());
    REQUIRE(snapshot["activePlugins"][0]["loading"].toString() == "missing");
    REQUIRE(snapshot["diagnostics"]["inputLatency"].isVoid());
    REQUIRE(snapshot["diagnostics"]["outputLatency"].isVoid());
    auto mutate = [&](const juce::String &command, const juce::Array<juce::var> &args)
    {
        auto result = host.mutate(command, args);
        INFO(juce::JSON::toString(result).toStdString());
        REQUIRE(result["status"].toString() == "ok");
    };
    mutate(
        "operating-command",
        makeJsonArray({makeJsonObject({{"action", "card-color"}, {"id", first}, {"color", "#801234AB"}})}));
    auto colored = host.snapshot();
    REQUIRE(colored["activePlugins"][0]["cardColor"].toString() == "#801234AB");
    REQUIRE(colored["activePlugins"][1]["cardColor"].toString().isEmpty());
    mutate("operating-command",
           makeJsonArray({makeJsonObject(
               {{"action", "create"}, {"name", "Color persistence"}, {"includeAudio", false}})}));
    auto created = host.request("operating-state");
    auto profileId = created["activeProfile"];
    auto *profiles = created["profiles"].getArray();
    REQUIRE(profiles != nullptr);
    bool found = false;
    for (const auto &p : *profiles)
        if (p["id"] == profileId)
        {
            found = true;
            REQUIRE_FALSE(static_cast<bool>(p["hasUpdates"]));
        }
    REQUIRE(found);
    Sleep(30);
    mutate("operating-command",
           makeJsonArray({makeJsonObject({{"action", "overwrite"}, {"id", profileId}})}));
    auto updated = host.request("operating-state");
    found = false;
    REQUIRE(updated["profiles"].getArray() != nullptr);
    for (const auto &p : *updated["profiles"].getArray())
        if (p["id"] == profileId)
        {
            found = true;
            REQUIRE(static_cast<bool>(p["hasUpdates"]));
        }
    REQUIRE(found);
    const juce::String unicodeName = juce::String::fromUTF8(u8"Voz: 日本語");
    mutate("rename-plugin", makeJsonArray({first, "  " + unicodeName + "  "}));
    auto renamed = host.snapshot();
    REQUIRE(renamed["activePlugins"][0]["name"].toString() == unicodeName);
    REQUIRE(renamed["activePlugins"][1]["customName"].toString().isEmpty());
    auto details = host.request("instance-details", makeJsonArray({first}));
    REQUIRE(details["instanceId"].toString() == first);
    REQUIRE(details["name"] == snapshot["activePlugins"][0]["originalName"]);
    REQUIRE(details["customName"].toString() == unicodeName);
    mutate("rename-plugin", makeJsonArray({first, ""}));
    REQUIRE(host.mutate("rename-plugin", makeJsonArray({first, "line\nbreak"}))["error"]["code"].toString() ==
            "invalid_instance_name");
    mutate("swap-plugin-with", makeJsonArray({first, second}));
    REQUIRE(host.snapshot()["activePlugins"][0]["instanceId"].toString() == second);
    mutate("swap-plugin-with", makeJsonArray({first, second}));
    mutate("reset-clipping", makeJsonArray({makeJsonObject({{"direction", "all"}})}));
    mutate("reset-clipping", makeJsonArray({makeJsonObject({{"direction", "input"}, {"channel", 0}})}));
    auto meters = host.request("telemetry");
    REQUIRE_FALSE(static_cast<bool>(meters["diagnostics"]["meters"]["input"]["aggregate"]["clipped"]));
    REQUIRE_FALSE(static_cast<bool>(meters["diagnostics"]["meters"]["output"]["aggregate"]["clipped"]));
    REQUIRE(static_cast<int>(meters["diagnostics"]["processedBlocks"]) == 0);
    mutate("toggle-bypass", makeJsonArray({first}));
    mutate("duplicate-plugin", makeJsonArray({first}));
    snapshot = host.snapshot();
    REQUIRE(snapshot["activePlugins"].getArray() != nullptr);
    REQUIRE(snapshot["activePlugins"].getArray()->size() == 3);
    auto third = snapshot["activePlugins"][1]["instanceId"];
    REQUIRE(third.toString() != first);
    REQUIRE(third.toString() != second);
    REQUIRE(static_cast<bool>(snapshot["activePlugins"][1]["bypassed"]));
    mutate("move-plugin-to", makeJsonArray({third, second}));
    mutate("remove-plugin", makeJsonArray({first}));
    auto oldSession = host.hostSession();
    host.request("quit-host");
    REQUIRE(host.waitForExit(10000));
    REQUIRE(sha256FileHex(host.settingsFilePath().wstring() + L".pre-session.bak") == originalHash);
    juce::File session(host.sessionFilePath().c_str());
    auto saved = juce::JSON::parse(session.loadFileAsString());
    auto xml = juce::parseXML(saved["sessionXml"].toString());
    REQUIRE(xml != nullptr);
    auto *record0 = xml->getChildByName("INSTANCE");
    REQUIRE(record0 != nullptr);
    auto *record1 = record0->getNextElementWithTagName("INSTANCE");
    REQUIRE(record1 != nullptr);
    REQUIRE(record1->getNextElementWithTagName("INSTANCE") == nullptr);
    REQUIRE(record0->getStringAttribute("id") == second);
    REQUIRE(record1->getStringAttribute("id") == third.toString());
    REQUIRE(record0->getChildByName("STATE") != nullptr);
    REQUIRE(record1->getChildByName("STATE") != nullptr);
    REQUIRE(record0->getChildByName("STATE")->getAllSubText() !=
            record1->getChildByName("STATE")->getAllSubText());
    host.start();
    snapshot = host.snapshot();
    REQUIRE(snapshot["hostSession"].toString() != oldSession);
    REQUIRE(snapshot["activePlugins"].getArray() != nullptr);
    REQUIRE(snapshot["activePlugins"].getArray()->size() == 2);
    REQUIRE(snapshot["activePlugins"][1]["instanceId"] == third);
    REQUIRE_FALSE(static_cast<bool>(snapshot["globalMuted"]));
    REQUIRE_FALSE(static_cast<bool>(snapshot["globalBypassed"]));
    REQUIRE(snapshot["activePlugins"][1]["cardColor"].toString() == "#801234AB");
    host.request("quit-host");
    REQUIRE(host.waitForExit(10000));
}
