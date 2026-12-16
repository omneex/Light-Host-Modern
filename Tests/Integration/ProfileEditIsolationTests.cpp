#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
using namespace lightHostModern::tests::harness;

namespace
{
struct ProfileEditObservation
{
    juce::var result;
    juce::var snapshot;
    juce::var profileB;
    bool leaked = false;
};

template <typename Snapshot, typename Mutate, typename Submit>
ProfileEditObservation observeDelayedProfileEdit(Snapshot snapshot, Mutate mutate, Submit submit)
{
    mutate(makeJsonObject({{"action", "create"}, {"name", "Profile A"}, {"includeAudio", false}}));
    auto a = snapshot();
    auto aId = a["operating"]["activeProfile"];
    mutate(makeJsonObject(
        {{"action", "duplicate"}, {"id", aId}, {"name", "Profile B"}, {"includeAudio", false}}));
    auto s = snapshot();
    auto *profiles = s["operating"]["profiles"].getArray();
    REQUIRE(profiles != nullptr);
    juce::var bId;
    for (const auto &profile : *profiles)
        if (profile["name"].toString() == "Profile B")
            bId = profile["id"];
    REQUIRE_FALSE(bId.isVoid());
    auto delayed = a["operating"]["graph"];
    auto *nodes = delayed["nodes"].getArray();
    REQUIRE(nodes != nullptr);
    for (auto &node : *nodes)
        if (node["kind"].toString() == "mixer")
            setJsonProperty(node, "customName", "STALE EDIT FROM A");
    mutate(makeJsonObject({{"action", "activate"}, {"id", bId}, {"discard", true}}));
    auto b = snapshot();
    auto stale = makeJsonObject({{"action", "graph"},
                                 {"graph", delayed},
                                 {"revision", b["chainVersion"].toString()},
                                 {"profileId", aId},
                                 {"generation", a["operating"]["generation"].toString()}});
    auto result = submit(stale);
    auto after = snapshot();
    auto *afterNodes = after["operating"]["graph"]["nodes"].getArray();
    REQUIRE(afterNodes != nullptr);
    bool leaked = false;
    for (const auto &node : *afterNodes)
        if (node["kind"].toString() == "mixer" && node["customName"].toString() == "STALE EDIT FROM A")
            leaked = true;
    return {result, after, bId, leaked};
}
} // namespace
// Default protocol-v5 profile isolation.
// The opt-in protocol-v4 case below tests historical hosts separately.
TEST_CASE("Stale graph edits cannot cross profile generations", "[integration][profile-edit]")
{
    HostFixtureOptions options;
    options.passNoAudioFlag = false;
    IsolatedHostFixture host(L"profile-edit", options);
    host.start();
    auto change = [&](juce::var command)
    {
        auto snapshot = host.snapshot();
        setJsonProperty(command, "revision", snapshot["chainVersion"].toString());
        setJsonProperty(command, "profileId", snapshot["operating"]["activeProfile"]);
        setJsonProperty(command, "generation", snapshot["operating"]["generation"].toString());
        auto result = host.mutate("operating-command", makeJsonArray({command}));
        INFO(juce::JSON::toString(result).toStdString());
        REQUIRE(result["status"].toString() == "ok");
    };
    change(makeJsonObject({{"action", "mode"}, {"mode", "chain"}, {"discard", true}}));
    host.stop();
    host.start();
    change(makeJsonObject({{"action", "add"}, {"kind", "mixer"}, {"x", 300}, {"y", 150}}));
    auto pending = host.snapshot();
    Sleep(1500);
    auto settled = host.snapshot();
    REQUIRE(pending["chainVersion"] == settled["chainVersion"]);
    auto graph = pending["operating"]["graph"];
    auto *nodes = graph["nodes"].getArray();
    REQUIRE(nodes != nullptr);
    bool found = false;
    for (auto &node : *nodes)
        if (node["kind"].toString() == "mixer")
        {
            setJsonProperty(node, "x", 320);
            found = true;
        }
    REQUIRE(found);
    auto edit = makeJsonObject({{"action", "graph"},
                                {"graph", graph},
                                {"revision", pending["chainVersion"].toString()},
                                {"profileId", pending["operating"]["activeProfile"]},
                                {"generation", pending["operating"]["generation"]}});
    REQUIRE(host.mutate("operating-command", makeJsonArray({edit}))["status"].toString() == "ok");
    for (const auto *action : {"add", "remove", "undo"})
    {
        auto before = host.snapshot();
        if (std::string(action) == "add")
            change(makeJsonObject({{"action", "add"}, {"kind", "mixer"}, {"x", 800}, {"y", 200}}));
        else if (std::string(action) == "remove")
        {
            auto *list = before["operating"]["graph"]["nodes"].getArray();
            REQUIRE(list != nullptr);
            juce::var id;
            for (const auto &node : *list)
                if (node["kind"].toString() == "mixer")
                    id = node["id"];
            REQUIRE_FALSE(id.isVoid());
            change(makeJsonObject({{"action", "remove"}, {"id", id}}));
        }
        else
            change(makeJsonObject({{"action", "undo"}}));
        auto confirmed = host.snapshot();
        auto stale = makeJsonObject({{"action", "graph"},
                                     {"graph", before["operating"]["graph"]},
                                     {"revision", before["chainVersion"].toString()},
                                     {"profileId", before["operating"]["activeProfile"]},
                                     {"generation", before["operating"]["generation"]}});
        REQUIRE(host.mutate("operating-command", makeJsonArray({stale}))["status"].toString() == "error");
        REQUIRE(juce::JSON::toString(host.snapshot()["operating"]["graph"], true) ==
                juce::JSON::toString(confirmed["operating"]["graph"], true));
        auto *list = confirmed["operating"]["graph"]["nodes"].getArray();
        REQUIRE(list != nullptr);
        juce::var id;
        for (const auto &node : *list)
            if (node["kind"].toString() == "mixer")
            {
                id = node["id"];
                break;
            }
        REQUIRE_FALSE(id.isVoid());
        auto value = makeJsonObject({{"id", id}, {"lane", 0}, {"gain", 0.25}});
        auto preview = makeJsonObject({{"action", "mixer-gain"},
                                       {"values", juce::var(makeJsonArray({value}))},
                                       {"revision", before["chainVersion"].toString()},
                                       {"profileId", before["operating"]["activeProfile"]},
                                       {"generation", before["operating"]["generation"]}});
        REQUIRE(host.mutate("operating-command", makeJsonArray({preview}))["status"].toString() == "error");
    }
    auto observation =
        observeDelayedProfileEdit([&]() { return host.snapshot(); }, change, [&](juce::var command)
                                  { return host.mutate("operating-command", makeJsonArray({command})); });
    REQUIRE(observation.result["status"].toString() == "error");
    REQUIRE_FALSE(observation.leaked);
    REQUIRE(observation.snapshot["operating"]["activeProfile"] == observation.profileB);
    host.request("quit-host");
    REQUIRE(host.waitForExit(15000));
}

// Historical protocol-v4 reproduction.
// The caller must explicitly point at a historical host; this case never runs in CTest.
TEST_CASE("Historical protocol v4 reproduces cross-profile graph edit", "[.legacy-profile-edit]")
{
    const auto legacyExe = getEnvironmentVariableValue(L"LIGHTHOST_LEGACY_PROFILE_EDIT_HOST_EXE");
    REQUIRE_FALSE(legacyExe.empty());
    REQUIRE(std::filesystem::is_regular_file(legacyExe));

    HostFixtureOptions options;
    options.hostExecutable = legacyExe;
    options.protocolVersion = 4;
    options.passNoAudioFlag = false;
    IsolatedHostFixture host(L"legacy-profile-edit", options);
    host.start({}, 40000);
    RequestOptions protocol;
    protocol.protocolVersion = 4;
    auto request = [&](const juce::String &command, const juce::Array<juce::var> &args = {})
    { return host.request(command, args, protocol); };
    auto resolve = [&](const juce::var &response)
    { return waitHostOperation(host.pipeName(), response, 15000, 4); };
    auto mutate = [&](juce::var command)
    {
        auto snapshot = request("snapshot");
        setJsonProperty(command, "revision", snapshot["chainVersion"].toString());
        auto accepted = request("operating-command", makeJsonArray({command}));
        auto result = resolve(accepted);
        INFO(juce::JSON::toString(result).toStdString());
        REQUIRE(result["status"].toString() == "ok");
    };
    auto quit = [&]()
    {
        request("quit-host");
        REQUIRE(host.waitForExit(15000));
    };
    REQUIRE(static_cast<DWORD>(static_cast<juce::int64>(request("snapshot")["hostPid"])) == host.pid());
    mutate(makeJsonObject({{"action", "mode"}, {"mode", "chain"}, {"discard", true}}));
    quit();
    host.start({}, 40000);
    REQUIRE(static_cast<DWORD>(static_cast<juce::int64>(request("snapshot")["hostPid"])) == host.pid());
    mutate(makeJsonObject({{"action", "add"}, {"kind", "mixer"}, {"x", 300}, {"y", 150}}));
    auto observation = observeDelayedProfileEdit(
        [&]() { return request("snapshot"); }, mutate,
        [&](juce::var command) { return resolve(request("operating-command", makeJsonArray({command}))); });
    REQUIRE(observation.leaked);
    quit();
}
