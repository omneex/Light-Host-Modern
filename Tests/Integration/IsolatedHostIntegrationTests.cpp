#include "Harness/IntegrationHarness.h"
#include "RoutingGraph.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <thread>
using namespace lightHostModern::tests::harness;
namespace
{
template <class F> void isolatedWait(F predicate)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(35);
    while (!predicate())
    {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(70));
    }
}
juce::var isolatedChange(IsolatedHostFixture &host, const char *command,
                         const juce::Array<juce::var> &args = {})
{
    auto result = host.mutate(command, args, 45000);
    REQUIRE(result["status"].toString() == "ok");
    return result;
}
void isolatedOperating(IsolatedHostFixture &host, juce::var request)
{
    auto snapshot = host.snapshot();
    setJsonProperty(request, "profileId", snapshot["operating"]["activeProfile"]);
    setJsonProperty(request, "generation", snapshot["operating"]["generation"]);
    setJsonProperty(request, "revision", snapshot["chainVersion"].toString());
    isolatedChange(host, "operating-command", makeJsonArray({request}));
}
juce::var isolatedPlugin(IsolatedHostFixture &host, int index = 0)
{
    auto snapshot = host.snapshot();
    auto *active = snapshot["activePlugins"].getArray();
    if (!active || active->size() <= index)
        return {};
    return (*active)[index];
}
std::unique_ptr<juce::XmlElement> isolatedSession(IsolatedHostFixture &host)
{
    auto json = juce::JSON::parse(juce::File(juce::String(host.sessionFilePath().c_str())));
    return juce::XmlDocument::parse(json["sessionXml"].toString());
}
struct IsolatedCaptureLock
{
    HANDLE value = INVALID_HANDLE_VALUE;
    ~IsolatedCaptureLock()
    {
        if (value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
    }
    void close()
    {
        if (value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
        value = INVALID_HANDLE_VALUE;
    }
};
} // namespace
TEST_CASE("Isolated plugin capture and worker recovery survive restart", "[integration][isolated-host]")
{
    IsolatedHostFixture host(L"isolated-host");
    const auto binary = resolveTestBinaryPaths();
    REQUIRE(std::filesystem::exists(binary.scenarioPluginVst3));
    host.start();
    isolatedChange(host, "begin-plugin-scan");
    isolatedChange(host, "scan-plugin-path",
                   makeJsonArray({juce::String(binary.scenarioPluginVst3.c_str())}));
    isolatedWait([&] { return !static_cast<bool>(host.request("plugin-scan-status")["active"]); });
    auto snapshot = host.snapshot();
    auto *known = snapshot["knownPluginList"].getArray();
    REQUIRE(known != nullptr);
    REQUIRE_FALSE(known->isEmpty());
    const auto knownId = (*known)[0]["knownId"];
    REQUIRE_FALSE(knownId.toString().isEmpty());
    isolatedChange(host, "add-known-plugin", makeJsonArray({knownId}));
    const auto id = isolatedPlugin(host)["instanceId"];
    isolatedChange(host, "rename-plugin", makeJsonArray({id, "Isolated test voice"}));
    isolatedOperating(host, makeJsonObject({{"action", "card-color"}, {"id", id}, {"color", "#FF123456"}}));
    isolatedOperating(host, makeJsonObject({{"action", "isolation"}, {"id", id}, {"enabled", true}}));
    isolatedWait(
        [&]
        {
            auto p = isolatedPlugin(host);
            return static_cast<bool>(p["isolated"]) && p["loading"].toString() == "loaded" &&
                   static_cast<int>(p["worker"]["pid"]) > 0;
        });
    const auto workerPid = static_cast<int>(isolatedPlugin(host)["worker"]["pid"]);
    isolatedChange(host, "flush-session");
    auto xml = isolatedSession(host);
    REQUIRE(xml != nullptr);
    auto *instance = xml->getChildByName("INSTANCE");
    REQUIRE(instance != nullptr);
    auto *state = instance->getChildByName("STATE");
    REQUIRE(state != nullptr);
    const auto savedState = state->getAllSubText();
    REQUIRE(savedState.isNotEmpty());
    std::vector<std::filesystem::path> captures;
    for (const auto &item :
         std::filesystem::recursive_directory_iterator(host.directory() / L"worker-runtime"))
        if (item.is_regular_file() && item.path().filename() == L"capture.bin")
            captures.push_back(item.path());
    REQUIRE(captures.size() == 1);
    IsolatedCaptureLock lock;
    lock.value = CreateFileW(captures[0].c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(lock.value != INVALID_HANDLE_VALUE);
    for (const auto *command : {"flush-session", "restart-host", "quit-host"})
    {
        juce::Array<juce::var> args;
        if (std::string(command) == "restart-host")
            args = makeJsonArray({makeJsonObject({{"uiPid", 0}, {"uiCreated", "1"}})});
        const auto reply = host.mutate(command, args, 45000);
        REQUIRE(reply["status"].toString() == "error");
        REQUIRE(reply["error"]["code"].toString() == "session_capture_failed");
        snapshot = host.snapshot();
        REQUIRE(snapshot["hostSession"].toString() == host.hostSession());
        const auto p = isolatedPlugin(host);
        REQUIRE(static_cast<int>(p["worker"]["pid"]) == workerPid);
        REQUIRE(p["worker"]["captureError"].toString() == "Cannot write captured state");
        auto *failures = snapshot["diagnostics"]["session"]["captureFailures"].getArray();
        REQUIRE(failures != nullptr);
        REQUIRE(failures->contains(id));
        REQUIRE(snapshot["diagnostics"]["session"]["error"].toString().isEmpty());
    }
    auto disableIsolation = makeJsonObject({{"action", "isolation"}, {"id", id}, {"enabled", false},
                                            {"profileId", snapshot["operating"]["activeProfile"]},
                                            {"generation", snapshot["operating"]["generation"]}});
    const auto rejected = host.mutate("operating-command", makeJsonArray({disableIsolation}), 45000);
    REQUIRE(rejected["status"].toString() == "error");
    REQUIRE(static_cast<bool>(isolatedPlugin(host)["isolated"]));
    xml = isolatedSession(host);
    REQUIRE(xml != nullptr);
    instance = xml->getChildByName("INSTANCE");
    REQUIRE(instance != nullptr);
    state = instance->getChildByName("STATE");
    REQUIRE(state != nullptr);
    REQUIRE(state->getAllSubText() == savedState);
    lock.close();
    isolatedChange(host, "flush-session");
    snapshot = host.snapshot();
    auto *failures = snapshot["diagnostics"]["session"]["captureFailures"].getArray();
    REQUIRE((failures == nullptr || failures->isEmpty()));
    REQUIRE(isolatedPlugin(host)["worker"]["captureError"].toString().isEmpty());
    isolatedOperating(
        host, makeJsonObject({{"action", "create"}, {"name", "Isolated profile"}, {"includeAudio", false}}));
    const auto profileId = host.snapshot()["operating"]["activeProfile"];
    REQUIRE_FALSE(static_cast<bool>(host.snapshot()["operating"]["dirty"]));
    isolatedOperating(host, makeJsonObject({{"action", "mode"}, {"mode", "chain"}}));
    REQUIRE(host.snapshot()["operating"]["pendingMode"].toString() == "chain");
    isolatedOperating(host, makeJsonObject({{"action", "mode"}, {"mode", "list"}}));
    isolatedOperating(host, makeJsonObject({{"action", "activate"}, {"id", profileId}}));
    isolatedWait([&] { return isolatedPlugin(host)["loading"].toString() == "loaded"; });
    const auto currentWorkerPid = static_cast<int>(isolatedPlugin(host)["worker"]["pid"]);
    REQUIRE(currentWorkerPid > 0);
    const auto duplicate = isolatedChange(host, "duplicate-plugin", makeJsonArray({id}));
    isolatedWait(
        [&]
        {
            auto a = isolatedPlugin(host, 0), b = isolatedPlugin(host, 1);
            return a["loading"].toString() == "loaded" && b["loading"].toString() == "loaded";
        });
    auto other = isolatedPlugin(host, 1);
    REQUIRE(other["instanceId"] == duplicate["instanceId"]);
    REQUIRE(static_cast<bool>(other["isolated"]));
    REQUIRE(static_cast<int>(other["worker"]["pid"]) != currentWorkerPid);
    isolatedOperating(host, makeJsonObject({{"action", "overwrite"}, {"id", profileId}}));
    isolatedChange(host, "flush-session");
    host.stop();
    host.start();
    isolatedWait(
        [&]
        {
            auto a = isolatedPlugin(host, 0), b = isolatedPlugin(host, 1);
            return a["loading"].toString() == "loaded" && b["loading"].toString() == "loaded";
        });
    auto p = isolatedPlugin(host);
    REQUIRE(p["instanceId"] == id);
    REQUIRE(p["name"].toString() == "Isolated test voice");
    REQUIRE(p["cardColor"].toString() == "#FF123456");
    const auto restartedPid = static_cast<DWORD>(static_cast<int>(p["worker"]["pid"]));
    const auto worker = inspectProcess(restartedPid);
    REQUIRE(worker.has_value());
    REQUIRE(worker->parentPid == host.pid());
    REQUIRE(std::filesystem::equivalent(worker->executablePath, binary.workerExe));
    const auto jobPids = queryJobProcessIds(host.jobHandle());
    REQUIRE(std::find(jobPids.begin(), jobPids.end(), worker->pid) != jobPids.end());
    REQUIRE(terminateVerifiedProcess(worker->pid, worker->creationTime, worker->executablePath));
    isolatedWait([&] { return isolatedPlugin(host)["loading"].toString() == "failed"; });
    const auto start = std::chrono::steady_clock::now();
    snapshot = host.snapshot();
    REQUIRE(std::chrono::steady_clock::now() - start <= std::chrono::seconds(2));
    auto *active = snapshot["activePlugins"].getArray();
    REQUIRE(active != nullptr);
    REQUIRE(active->size() >= 2);
    REQUIRE((*active)[1]["loading"].toString() == "loaded");
    isolatedOperating(host, makeJsonObject({{"action", "retry"}, {"id", id}}));
    isolatedWait(
        [&]
        {
            auto retry = isolatedPlugin(host);
            return retry["loading"].toString() == "loaded" &&
                   static_cast<DWORD>(static_cast<int>(retry["worker"]["pid"])) != restartedPid;
        });
    isolatedOperating(host, makeJsonObject({{"action", "isolation"}, {"id", id}, {"enabled", false}}));
    REQUIRE_FALSE(static_cast<bool>(isolatedPlugin(host)["isolated"]));
    isolatedChange(host, "flush-session");
    host.stop();
    xml = isolatedSession(host);
    REQUIRE(xml != nullptr);
    auto *first = xml->getChildByName("INSTANCE");
    REQUIRE(first != nullptr);
    auto *second = first->getNextElementWithTagName("INSTANCE");
    REQUIRE(second != nullptr);
    REQUIRE(second->getStringAttribute("isolated") == "1");
    REQUIRE(second->getNextElementWithTagName("INSTANCE") == nullptr);
}

TEST_CASE("Duplicate plugin returns an IPC error when the Chain canvas is full", "[integration][isolated-host]")
{
    IsolatedHostFixture host(L"full-chain");
    const auto binary = resolveTestBinaryPaths();
    REQUIRE(std::filesystem::exists(binary.scenarioPluginVst3));
    host.start();
    isolatedOperating(host, makeJsonObject({{"action", "mode"}, {"mode", "chain"}, {"discard", true}}));
    host.stop();
    host.start();
    REQUIRE(host.snapshot()["operating"]["mode"].toString() == "chain");
    isolatedChange(host, "begin-plugin-scan");
    isolatedChange(host, "scan-plugin-path", makeJsonArray({juce::String(binary.scenarioPluginVst3.c_str())}));
    isolatedWait([&] { return !static_cast<bool>(host.request("plugin-scan-status")["active"]); });
    const auto known = host.snapshot()["knownPluginList"][0]["knownId"];
    REQUIRE(known.toString().isNotEmpty());
    isolatedChange(host, "add-known-plugin", makeJsonArray({known}));
    const auto id = isolatedPlugin(host)["instanceId"];
    REQUIRE(id.toString().isNotEmpty());

    lightHostModern::RoutingGraph graph;
    juce::String parseError;
    REQUIRE(lightHostModern::RoutingGraph::parse(host.snapshot()["operating"]["graph"], graph, parseError));
    while (graph.nodes.size() < lightHostModern::RoutingGraph::maxNodes) {
        lightHostModern::RouteNode mixer;
        mixer.id = "mixer-" + juce::String(static_cast<int>(graph.nodes.size()));
        mixer.kind = "mixer";
        mixer.inputs = 8;
        graph.nodes.push_back(std::move(mixer));
    }
    isolatedOperating(host, makeJsonObject({{"action", "graph"}, {"graph", graph.json()}}));

    const auto result = host.mutate("duplicate-plugin", makeJsonArray({id}));
    REQUIRE(result["status"].toString() == "error");
    REQUIRE(result["instanceId"].isVoid());
    const auto snapshot = host.snapshot();
    REQUIRE(snapshot["activePlugins"].getArray() != nullptr);
    REQUIRE(snapshot["activePlugins"].getArray()->size() == 1);
    REQUIRE(snapshot["operating"]["graph"]["nodes"].getArray() != nullptr);
    REQUIRE(snapshot["operating"]["graph"]["nodes"].getArray()->size() == lightHostModern::RoutingGraph::maxNodes);
}
