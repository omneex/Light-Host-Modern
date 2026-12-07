#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <memory>
using namespace lightHostModern::tests::harness;
namespace
{
juce::String realClassIdentity(const juce::XmlElement &plugin)
{
    auto uid = plugin.getStringAttribute("uniqueId");
    if (uid.trimCharactersAtStart("0").isEmpty())
        uid = plugin.getStringAttribute("uid");
    uid = uid.trimCharactersAtStart("0").toLowerCase();
    if (uid.isEmpty())
        uid = "0";
    juce::String identity;
    for (const auto &field : {plugin.getStringAttribute("format"), plugin.getStringAttribute("file"), uid})
        identity += juce::String(field.length()) + ":" + field;
    const auto utf8 = identity.toUTF8();
    return juce::String(sha256Hex(utf8.getAddress(), utf8.sizeInBytes() - 1));
}
void realPreferences(IsolatedHostFixture &host, const juce::XmlElement &plugin,
                     const juce::XmlElement &instance)
{
    juce::XmlElement xml("PROPERTIES");
    auto *enabled = xml.createNewChildElement("VALUE");
    enabled->setAttribute("name", "enableVst2");
    enabled->setAttribute("val", "1");
    auto *bank = xml.createNewChildElement("VALUE");
    bank->setAttribute("name", "pluginList");
    bank->createNewChildElement("KNOWNPLUGINS")->addChildElement(new juce::XmlElement(plugin));
    auto *value = xml.createNewChildElement("VALUE");
    value->setAttribute("name", "pluginInstancesV1");
    auto *chain = value->createNewChildElement("LIGHTHOSTSESSION");
    chain->setAttribute("version", "1");
    chain->setAttribute("revision", "0");
    chain->addChildElement(new juce::XmlElement(instance));
    host.writeSettingsXml(xml.toString().toStdString());
}
std::unique_ptr<juce::XmlElement> realSavedSession(IsolatedHostFixture &host)
{
    auto saved = juce::JSON::parse(juce::File(juce::String(host.sessionFilePath().c_str())));
    return juce::XmlDocument::parse(saved["sessionXml"].toString());
}
} // namespace
TEST_CASE("Real plugin identity rejects a replaced class while preserving state",
          "[.real-plugin][real-plugin-identity]")
{
    auto metadataPath = getEnvironmentVariableValue(L"LIGHTHOST_REAL_PLUGIN_METADATA_CACHE");
    if (metadataPath.empty())
        metadataPath = (resolveTestBinaryPaths().repoRoot /
                        L"out/real-plugin-test/ScannerMetadataCache-VST/"
                        L"003bb3719822beac5c81e46f5e82aa5dc610997445e9f92425e0e797801822aa.xml")
                           .wstring();
    auto reportDirectory = getEnvironmentVariableValue(L"LIGHTHOST_REAL_PLUGIN_OUTPUT_DIRECTORY");
    if (reportDirectory.empty())
        reportDirectory = (resolveTestBinaryPaths().repoRoot / L"out/real-plugin-identity").wstring();
    INFO("Identity results are written to " << juce::String(reportDirectory.c_str()).toStdString());
    auto report =
        makeJsonObject({{"hostSha256", juce::String(sha256FileHex(resolveTestBinaryPaths().hostExe))},
                        {"audioOpened", false}});
    juce::Array<juce::var> runs;
    auto writeReport = [&]
    {
        if (reportDirectory.empty())
            return;
        setJsonProperty(report, "runs", juce::var(runs));
        const juce::File outputDirectory{juce::String(reportDirectory.c_str())};
        REQUIRE(outputDirectory.createDirectory().wasOk());
        REQUIRE(outputDirectory.getChildFile("results.json").replaceWithText(juce::JSON::toString(report)));
    };
    auto cache = juce::XmlDocument::parse(juce::File(juce::String(metadataPath.c_str())));
    REQUIRE(cache != nullptr);
    REQUIRE(cache->hasTagName("SCAN"));
    auto *entry = cache->getChildByName("ENTRY");
    REQUIRE(entry != nullptr);
    auto *plugin = entry->getChildByName("PLUGIN");
    REQUIRE(plugin != nullptr);
    REQUIRE(entry->getStringAttribute("verifiedMetadata") == "verified");
    REQUIRE(plugin->getStringAttribute("format") == "VST");
    REQUIRE(plugin->getStringAttribute("name") == "PurestGain64");
    REQUIRE(juce::File(plugin->getStringAttribute("file")).existsAsFile());
    REQUIRE(realClassIdentity(*plugin) == entry->getStringAttribute("knownId"));
    auto instance = std::make_unique<juce::XmlElement>("INSTANCE");
    instance->setAttribute("id", "11111111111111111111111111111111");
    instance->setAttribute("identityResolved", "1");
    instance->setAttribute("bypassed", "0");
    instance->setAttribute("customName", "");
    instance->setAttribute("loading", "unloaded");
    instance->setAttribute("error", "");
    instance->setAttribute("stateCaptureAllowed", "1");
    instance->createNewChildElement("STATE");
    instance->addChildElement(new juce::XmlElement(*plugin));
    instance->setAttribute("identity", entry->getStringAttribute("knownId"));
    std::unique_ptr<juce::XmlElement> savedInstance;
    for (int scenario = 0; scenario < 2; ++scenario)
    {
        CAPTURE(scenario);
        HostFixtureOptions options;
        options.passNoAudioFlag = false;
        IsolatedHostFixture host(L"identity", options);
        auto run = makeJsonObject({{"scenario", scenario == 0 ? "exact-class" : "replaced-class"},
                                   {"profile", juce::String(host.directory().c_str())},
                                   {"status", "failed"}});
        runs.add(run);
        writeReport();
        if (scenario == 1)
        {
            REQUIRE(savedInstance != nullptr);
            instance = std::make_unique<juce::XmlElement>(*savedInstance);
            auto *description = instance->getChildByName("PLUGIN");
            REQUIRE(description != nullptr);
            description->setAttribute("uniqueId", "badcafe");
            description->setAttribute("uid", "badcafe");
            instance->setAttribute("identity", realClassIdentity(*description));
            instance->setAttribute("identityResolved", "0");
            instance->setAttribute("loading", "unloaded");
            instance->setAttribute("error", "");
        }
        realPreferences(host, *plugin, *instance);
        host.start();
        const auto snapshot = host.snapshot();
        REQUIRE_FALSE(static_cast<bool>(snapshot["audioSelection"]["driverAvailable"]));
        auto *active = snapshot["activePlugins"].getArray();
        REQUIRE(active != nullptr);
        REQUIRE(active->size() == 1);
        if (scenario == 0)
        {
            REQUIRE((*active)[0]["loading"].toString() == "loaded");
            REQUIRE(static_cast<int>(snapshot["diagnostics"]["loadedPlugins"]) == 1);
        }
        else
        {
            const auto details =
                host.request("instance-details", makeJsonArray({(*active)[0]["instanceId"]}));
            REQUIRE(static_cast<int>(snapshot["diagnostics"]["loadedPlugins"]) == 0);
            REQUIRE(details["error"].toString() == "plugin_identity_mismatch");
        }
        host.stop();
        auto session = realSavedSession(host);
        REQUIRE(session != nullptr);
        auto *persisted = session->getChildByName("INSTANCE");
        REQUIRE(persisted != nullptr);
        auto *state = persisted->getChildByName("STATE");
        REQUIRE(state != nullptr);
        if (scenario == 0)
        {
            REQUIRE(state->getAllSubText().isNotEmpty());
            savedInstance = std::make_unique<juce::XmlElement>(*persisted);
        }
        else
        {
            REQUIRE(persisted->getStringAttribute("id") == savedInstance->getStringAttribute("id"));
            auto *savedState = savedInstance->getChildByName("STATE");
            REQUIRE(savedState != nullptr);
            REQUIRE(state->getAllSubText() == savedState->getAllSubText());
            REQUIRE(persisted->getStringAttribute("error") == "plugin_identity_mismatch");
        }
        setJsonProperty(run, "status", "passed");
        if (scenario == 1)
            setJsonProperty(run, "errorCode", "plugin_identity_mismatch");
        writeReport();
    }
}
