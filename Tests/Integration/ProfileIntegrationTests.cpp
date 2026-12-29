#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <array>
#include <vector>
using namespace lightHostModern::tests::harness;
namespace
{
std::vector<BYTE> startupValue()
{
    HKEY key = nullptr;
    auto opened = RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0,
                                KEY_QUERY_VALUE, &key);
    if (opened == ERROR_FILE_NOT_FOUND)
        return {};
    if (opened != ERROR_SUCCESS)
        throw std::runtime_error("Cannot open startup registry key");
    DWORD type = 0, size = 0;
    auto result = RegQueryValueExW(key, L"LightHostModern", nullptr, &type, nullptr, &size);
    if (result != ERROR_SUCCESS && result != ERROR_FILE_NOT_FOUND)
    {
        RegCloseKey(key);
        throw std::runtime_error("Cannot query startup registry value");
    }
    std::vector<BYTE> data;
    if (result == ERROR_SUCCESS)
    {
        data.resize(size + sizeof(type));
        memcpy(data.data(), &type, sizeof(type));
        if (RegQueryValueExW(key, L"LightHostModern", nullptr, nullptr, data.data() + sizeof(type), &size) !=
            ERROR_SUCCESS)
        {
            RegCloseKey(key);
            throw std::runtime_error("Cannot read startup registry value");
        }
    }
    RegCloseKey(key);
    return data;
}
} // namespace
// Tests/ProfileIntegrationTests.ps1; WinUI/host-integration-tests.ps1 delegates to it.
TEST_CASE("Test profiles isolate production settings and host operations", "[integration][profile]")
{
    const std::array<std::filesystem::path, 2> files = {
        std::filesystem::path(getEnvironmentVariableValue(L"APPDATA")) /
            L"LightHostModern/LightHostModern.settings",
        std::filesystem::path(getEnvironmentVariableValue(L"LOCALAPPDATA")) /
            L"LightHostModern/ui-settings.ini"};
    const std::array<std::string, 2> before = {sha256FileHexOrEmpty(files[0]),
                                               sha256FileHexOrEmpty(files[1])};
    const auto startupBefore = startupValue();
    HostFixtureOptions options;
    options.passNoAudioFlag = false;
    IsolatedHostFixture host(L"profile", options);
    host.start();
    auto snapshot = host.snapshot();
    REQUIRE(snapshot["diagnostics"]["sampleRate"].isVoid());
    REQUIRE(snapshot["diagnostics"]["recoveryState"].toString() == "suspended");
    REQUIRE_FALSE(snapshot["hostSession"].toString().isEmpty());
    REQUIRE_FALSE(static_cast<bool>(snapshot["monoOutput"]));
    auto generation = snapshot["audioSelection"]["generation"].toString().getLargeIntValue();
    for (const auto *command : {"set-mono-inputs", "set-mono-output"})
    {
        auto stale =
            makeJsonObject({{"enabled", true}, {"expectedGeneration", juce::String(generation + 1)}});
        auto result = host.mutate(command, makeJsonArray({stale}));
        REQUIRE(result["status"].toString() == "error");
        REQUIRE(result["error"]["code"].toString() == "stale_configuration");
        for (const auto &enabled : {juce::var("true"), juce::var(true)})
        {
            auto invalid = makeJsonObject(
                {{"enabled", enabled}, {"expectedGeneration", snapshot["audioSelection"]["generation"]}});
            REQUIRE(host.mutate(command, makeJsonArray({invalid}))["error"]["code"].toString() ==
                    "invalid_arguments");
        }
    }
    RequestOptions request;
    request.requestId = juce::Uuid().toString();
    auto accepted = host.request("set-global-mute", makeJsonArray({true}), request);
    REQUIRE(accepted["status"].toString() == "operation");
    REQUIRE(waitHostOperation(host.pipeName(), accepted)["status"].toString() == "ok");
    REQUIRE(host.request("set-global-mute", makeJsonArray({true}), request)["operationState"].toString() ==
            "completed");
    REQUIRE(host.request("set-global-mute", makeJsonArray({false}), request)["error"]["code"].toString() ==
            "request_id_conflict");
    REQUIRE(
        host.request("operation-status", makeJsonArray({request.requestId, "previous-host"}))["error"]["code"]
            .toString() == "host_restarted");
    REQUIRE(host.mutate("set-start-with-windows", makeJsonArray({true}))["status"].toString() == "error");
    Sleep(6000);
    snapshot = host.snapshot();
    REQUIRE(snapshot["diagnostics"]["sampleRate"].isVoid());
    REQUIRE(static_cast<bool>(snapshot["globalMuted"]));
    host.request("quit-host");
    REQUIRE(host.waitForExit(10000));
    REQUIRE(sha256FileHexOrEmpty(files[0]) == before[0]);
    REQUIRE(sha256FileHexOrEmpty(files[1]) == before[1]);
    REQUIRE(startupValue() == startupBefore);
}
