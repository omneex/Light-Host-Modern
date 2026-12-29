#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <fstream>
using namespace lightHostModern::tests::harness;
namespace
{
std::string readBytes(const std::filesystem::path &p)
{
    std::ifstream f(p, std::ios::binary);
    REQUIRE(f.good());
    return {std::istreambuf_iterator<char>(f), {}};
}
void writeBytes(const std::filesystem::path &p, const std::string &bytes)
{
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    REQUIRE(f.good());
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(f.good());
}
std::unique_ptr<juce::XmlElement> sessionXml(const std::filesystem::path &p)
{
    auto envelope = juce::JSON::parse(juce::File(p.c_str()).loadFileAsString());
    return juce::parseXML(envelope["sessionXml"].toString());
}
} // namespace
// Default Tests/SessionIntegrationTests.ps1 scenario.
TEST_CASE("Sessions recover durable revisions without reimporting legacy data", "[integration][session]")
{
    HostFixtureOptions options;
    options.passNoAudioFlag = false;
    IsolatedHostFixture host(L"session", options);
    host.writeLegacySettingsFixture();
    auto settings = host.settingsFilePath(), file = host.sessionFilePath();
    const auto originalHash = sha256FileHex(settings);
    const juce::String first = "22222222222222222222222222222222",
                       second = "11111111111111111111111111111111";
    auto chain = [&](const juce::var &snapshot)
    {
        REQUIRE(snapshot["activePlugins"].getArray() != nullptr);
        REQUIRE(snapshot["activePlugins"].getArray()->size() == 2);
        REQUIRE(snapshot["activePlugins"][0]["instanceId"].toString() == first);
        REQUIRE(snapshot["activePlugins"][1]["instanceId"].toString() == second);
        REQUIRE(snapshot["diagnostics"]["sampleRate"].isVoid());
    };
    auto mutate = [&](const juce::String &command, const juce::Array<juce::var> &args = {},
                      const juce::String &error = {})
    {
        auto result = host.mutate(command, args);
        INFO(juce::JSON::toString(result).toStdString());
        if (error.isEmpty())
            REQUIRE(result["status"].toString() == "ok");
        else
            REQUIRE(result["error"]["code"].toString() == error);
    };
    auto stop = [&]()
    {
        host.request("quit-host");
        REQUIRE(host.waitForExit(15000));
    };
    host.start();
    chain(host.snapshot());
    mutate("flush-session");
    REQUIRE(sha256FileHex(settings.wstring() + L".pre-session.bak") == originalHash);
    auto firstFile = readBytes(file);
    auto xml = sessionXml(file);
    REQUIRE(xml != nullptr);
    auto *one = xml->getChildByName("INSTANCE");
    REQUIRE(one != nullptr);
    auto *two = one->getNextElementWithTagName("INSTANCE");
    REQUIRE(two != nullptr);
    REQUIRE(one->getChildByName("STATE") != nullptr);
    REQUIRE(two->getChildByName("STATE") != nullptr);
    REQUIRE(one->getChildByName("STATE")->getAllSubText() != two->getChildByName("STATE")->getAllSubText());
    mutate("rename-plugin", makeJsonArray({first, "Durable before restart"}));
    mutate("flush-session");
    auto durableBytes = readBytes(file);
    auto durableHash = sha256FileHex(file);
    stop();
    host.start({L"--safe-mode"});
    auto safe = host.snapshot();
    chain(safe);
    REQUIRE_FALSE(static_cast<bool>(safe["diagnostics"]["session"]["writable"]));
    for (const auto &item : *safe["activePlugins"].getArray())
        REQUIRE(item["loading"].toString() == "suspended");
    mutate("remove-plugin", makeJsonArray({first}), "session_read_only");
    stop();
    REQUIRE(sha256FileHex(file) == durableHash);
    host.markSessionFailed();
    xml = sessionXml(file);
    REQUIRE(xml != nullptr);
    one = xml->getChildByName("INSTANCE");
    REQUIRE(one != nullptr);
    REQUIRE_FALSE(one->getStringAttribute("error").isEmpty());
    juce::StringArray states;
    for (auto *item = one; item != nullptr; item = item->getNextElementWithTagName("INSTANCE"))
    {
        auto *state = item->getChildByName("STATE");
        REQUIRE(state != nullptr);
        states.add(state->getAllSubText());
    }
    host.start({L"--safe-mode", L"--clear-failed-plugins"});
    chain(host.snapshot());
    stop();
    xml = sessionXml(file);
    REQUIRE(xml != nullptr);
    one = xml->getChildByName("INSTANCE");
    REQUIRE(one != nullptr);
    two = one->getNextElementWithTagName("INSTANCE");
    REQUIRE(two != nullptr);
    REQUIRE(two->getNextElementWithTagName("INSTANCE") == nullptr);
    REQUIRE(one->getStringAttribute("error").isEmpty());
    REQUIRE(two->getStringAttribute("error").isEmpty());
    REQUIRE(one->getStringAttribute("id") == first);
    REQUIRE(two->getStringAttribute("id") == second);
    REQUIRE(one->getChildByName("STATE") != nullptr);
    REQUIRE(two->getChildByName("STATE") != nullptr);
    REQUIRE(states.size() == 2);
    REQUIRE(one->getChildByName("STATE")->getAllSubText() == states[0]);
    REQUIRE(two->getChildByName("STATE")->getAllSubText() == states[1]);
    host.start();
    chain(host.snapshot());
    mutate("flush-session");
    durableBytes = readBytes(file);
    durableHash = sha256FileHex(file);
    HANDLE lock = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(lock != INVALID_HANDLE_VALUE);
    try
    {
        mutate("rename-plugin", makeJsonArray({first, "Recovered pending state"}));
        mutate("flush-session", {}, "session_save_failed");
        auto failed = host.snapshot();
        REQUIRE(static_cast<bool>(failed["diagnostics"]["session"]["pending"]));
        REQUIRE_FALSE(failed["diagnostics"]["session"]["error"].toString().isEmpty());
        REQUIRE(sha256FileHex(file) == durableHash);
        REQUIRE(std::filesystem::exists(file.wstring() + L".pending"));
        host.kill();
    }
    catch (...)
    {
        CloseHandle(lock);
        throw;
    }
    CloseHandle(lock);
    host.start();
    auto recovered = host.snapshot();
    chain(recovered);
    REQUIRE(recovered["activePlugins"][0]["customName"].toString() == "Recovered pending state");
    mutate("flush-session");
    stop();
    writeBytes(file, "{corrupt primary");
    host.start();
    chain(host.snapshot());
    mutate("flush-session");
    stop();
    bool archived = false;
    for (const auto &entry : std::filesystem::directory_iterator(host.directory()))
        if (entry.path().filename().wstring().find(L".damaged-") != std::wstring::npos &&
            readBytes(entry.path()) == "{corrupt primary")
            archived = true;
    REQUIRE(archived);
    writeBytes(file, "{unrecoverable primary");
    writeBytes(file.wstring() + L".bak", "{unrecoverable backup");
    host.start({L"--clear-failed-plugins"});
    auto invalid = host.snapshot();
    REQUIRE_FALSE(static_cast<bool>(invalid["diagnostics"]["session"]["writable"]));
    REQUIRE_FALSE(invalid["diagnostics"]["session"]["recoveryError"].toString().isEmpty());
    REQUIRE(invalid["activePlugins"].getArray() != nullptr);
    REQUIRE(invalid["activePlugins"].getArray()->isEmpty());
    mutate("flush-session", {}, "session_save_failed");
    stop();
    REQUIRE(readBytes(file) == "{unrecoverable primary");
    writeBytes(file, durableBytes);
    writeBytes(file.wstring() + L".bak", firstFile);
    host.start();
    mutate("remove-plugin", makeJsonArray({first}));
    mutate("remove-plugin", makeJsonArray({second}));
    mutate("flush-session");
    stop();
    auto empty = juce::JSON::parse(juce::File(file.c_str()).loadFileAsString());
    REQUIRE(static_cast<bool>(empty["intentionalEmpty"]));
    host.start();
    auto last = host.snapshot();
    REQUIRE(last["activePlugins"].getArray() != nullptr);
    REQUIRE(last["activePlugins"].getArray()->isEmpty());
    stop();
}
