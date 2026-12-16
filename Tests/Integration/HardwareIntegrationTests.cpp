#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <chrono>
#include <memory>
#include <thread>

using namespace lightHostModern::tests::harness;
#define HARD_REQUIRE(...)                                                                                    \
    do                                                                                                       \
    {                                                                                                        \
        if (!(__VA_ARGS__))                                                                                  \
            throw std::runtime_error(#__VA_ARGS__);                                                          \
    } while (false)
#define HARD_REQUIRE_FALSE(...) HARD_REQUIRE(!(__VA_ARGS__))

TEST_CASE("Enumerated hardware drivers process and reconfigure", "[.hardware][hardware-validation]")
{
    const auto paths = resolveTestBinaryPaths();
    auto custom = getEnvironmentVariableValue(L"LIGHTHOST_HARDWARE_BACKENDS");
    juce::StringArray backends;
    if (custom.empty())
        backends.addArray({"Windows Audio", "Windows Audio (Exclusive Mode)",
                           "Windows Audio (Low Latency Mode)", "DirectSound", "ASIO"});
    else
        backends.addTokens(juce::String(custom.c_str()), ";", "");
    const auto appdata = getEnvironmentVariableValue(L"APPDATA"),
               local = getEnvironmentVariableValue(L"LOCALAPPDATA");
    const auto pref = std::filesystem::path(appdata) / "LightHostModern" / "LightHostModern.settings";
    const auto ui = std::filesystem::path(local) / "LightHostModern" / "ui-settings.ini";
    const auto prefHash = sha256FileHexOrEmpty(pref), uiHash = sha256FileHexOrEmpty(ui);
    juce::Array<juce::var> rows;
    const auto outputDir = getEnvironmentVariableValue(L"LIGHTHOST_HARDWARE_OUTPUT_DIRECTORY");
    const auto dir =
        outputDir.empty() ? paths.repoRoot / "out" / "hardware-validation" : std::filesystem::path(outputDir);
    std::filesystem::create_directories(dir);
    const juce::File resultsFile(juce::String((dir / "results.json").c_str()));
    auto writeResults = [&]
    { REQUIRE(resultsFile.replaceWithText(juce::JSON::toString(juce::var(rows), false))); };
    bool anyFailed = false;
    for (const auto &backend : backends)
    {
        INFO(backend.toStdString());
        juce::var row;
        std::unique_ptr<IsolatedHostFixture> hostOwner;
        try
        {
            HostFixtureOptions opts;
            opts.passNoAudioFlag = false;
            opts.cleanupOnDestroy = false;
            hostOwner = std::make_unique<IsolatedHostFixture>(L"hardware", opts);
            auto& host = *hostOwner;
            row = makeJsonObject({{"backend", backend},
                                  {"profile", juce::String(host.directory().c_str())},
                                  {"status", "failed"},
                                  {"scenarios", juce::var(juce::Array<juce::var>{})},
                                  {"physicalHotplug", "not_executed"},
                                  {"audioOutputMuted", true}});
            rows.add(row);
            writeResults();
            host.start();
            auto state = host.snapshot(10000);
            HARD_REQUIRE_FALSE(static_cast<bool>(state["audioSelection"]["driverAvailable"]));
            HARD_REQUIRE(state["activePlugins"].size() == 0);
            HARD_REQUIRE(host.mutate("set-global-mute", makeJsonArray({true}), 60000)["status"].toString() ==
                         "ok");
            auto devices = host.request("audio-device-options", makeJsonArray({backend}));
            setJsonProperty(row, "options", devices);
            juce::Array<juce::var> scenarios, attempts;
            auto addScenario = [&](juce::var scenario)
            {
                scenarios.add(scenario);
                setJsonProperty(row, "scenarios", juce::var(scenarios));
                writeResults();
            };
            setJsonProperty(row, "status", "unavailable");
            if (static_cast<bool>(devices["available"]) &&
                (devices["suggestedInput"].toString().isNotEmpty() ||
                 devices["suggestedOutput"].toString().isNotEmpty()))
            {
                auto makeRequest = [&]
                {
                    return makeJsonObject(
                        {{"backend", backend},
                         {"input", devices["suggestedInput"].toString()},
                         {"output", devices["suggestedOutput"].toString()},
                         {"inputMask", "0"},
                         {"outputMask", "0"},
                         {"defaultInputChannels", true},
                         {"defaultOutputChannels", true},
                         {"sampleRate", 0},
                         {"bufferSize", 0},
                         {"expectedGeneration", state["audioSelection"]["generation"].toString()}});
                };
                juce::Array<juce::var> candidates;
                candidates.add(makeRequest());
                for (int size : {512, 1024})
                {
                    auto c = makeRequest();
                    setJsonProperty(c, "sampleRate", 48000);
                    setJsonProperty(c, "bufferSize", size);
                    candidates.add(c);
                }
                if (static_cast<bool>(devices["separateInputsAndOutputs"]))
                {
                    for (auto role : {"input", "output"})
                    {
                        auto c = makeRequest();
                        setJsonProperty(c, role, "");
                        setJsonProperty(c, "sampleRate", 48000);
                        setJsonProperty(c, "bufferSize", 512);
                        candidates.add(c);
                    }
                }
                else if (auto *outputs = devices["outputs"].getArray())
                {
                    for (auto &device : *outputs)
                        if (device.toString() != devices["suggestedOutput"].toString())
                        {
                            auto c = makeRequest();
                            setJsonProperty(c, "input", device);
                            setJsonProperty(c, "output", device);
                            candidates.add(c);
                        }
                }
                bool opened = false;
                for (auto c : candidates)
                {
                    state = host.snapshot();
                    setJsonProperty(c, "expectedGeneration",
                                    state["audioSelection"]["generation"].toString());
                    auto result = host.mutate("select-audio-device", makeJsonArray({c}), 60000);
                    attempts.add(makeJsonObject({{"request", c}, {"result", result}}));
                    setJsonProperty(row, "openAttempts", juce::var(attempts));
                    writeResults();
                    if (result["status"].toString() == "ok" &&
                        static_cast<bool>(result["audioSelection"]["driverAvailable"]))
                    {
                        opened = true;
                        break;
                    }
                    HARD_REQUIRE(result["error"]["code"].toString() == "audio_configuration_failed");
                }
                setJsonProperty(row, "openAttempts", juce::var(attempts));
                if (opened)
                {
                    auto before = host.snapshot();
                    std::this_thread::sleep_for(std::chrono::seconds(3));
                    state = host.snapshot();
                    HARD_REQUIRE(static_cast<bool>(state["globalMuted"]));
                    HARD_REQUIRE(static_cast<juce::int64>(state["diagnostics"]["processedSamples"]) >
                                 static_cast<juce::int64>(before["diagnostics"]["processedSamples"]));
                    HARD_REQUIRE(static_cast<juce::int64>(state["diagnostics"]["processedBlocks"]) >
                                 static_cast<juce::int64>(before["diagnostics"]["processedBlocks"]));
                    HARD_REQUIRE(static_cast<int>(state["diagnostics"]["processFailures"]) == 0);
                    auto selection = [&](const juce::var &s)
                    {
                        auto source = s["audioSelection"]["effective"].getDynamicObject();
                        HARD_REQUIRE(source != nullptr);
                        auto c = juce::var(new juce::DynamicObject());
                        for (const auto &property : source->getProperties())
                            c.getDynamicObject()->setProperty(property.name, property.value);
                        setJsonProperty(c, "expectedGeneration",
                                        s["audioSelection"]["generation"].toString());
                        return c;
                    };
                    addScenario(makeJsonObject(
                        {{"name", "open and process"},
                         {"status", "passed"},
                         {"effective", state["audioSelection"]["effective"]},
                         {"blocks", static_cast<juce::int64>(state["diagnostics"]["processedBlocks"]) -
                                        static_cast<juce::int64>(before["diagnostics"]["processedBlocks"])},
                         {"samples", static_cast<juce::int64>(state["diagnostics"]["processedSamples"]) -
                                         static_cast<juce::int64>(before["diagnostics"]["processedSamples"])},
                         {"xruns", state["diagnostics"]["xRunCount"]}}));
                    auto original = selection(state);
                    const auto initialFormats = state;
                    for (auto field : {"sampleRate", "bufferSize"})
                    {
                        auto array =
                            initialFormats["audioConfig"][juce::String(field) == "sampleRate" ? "sampleRates"
                                                                                              : "bufferSizes"]
                                .getArray();
                        juce::var choice;
                        if (array)
                            for (auto &value : *array)
                                if (value != initialFormats["audioSelection"]["effective"][field] &&
                                    (juce::String(field) == "sampleRate" || static_cast<int>(value) >= 128))
                                {
                                    choice = value;
                                    break;
                                }
                        if (choice.isVoid())
                        {
                            addScenario(makeJsonObject({{"name", field}, {"status", "unavailable"}}));
                            continue;
                        }
                        state = host.snapshot();
                        auto c = selection(state);
                        setJsonProperty(c, field, choice);
                        auto result = host.mutate("select-audio-device", makeJsonArray({c}), 60000);
                        auto actual = host.snapshot();
                        HARD_REQUIRE(static_cast<bool>(actual["audioSelection"]["driverAvailable"]));
                        if (result["status"].toString() == "ok")
                            HARD_REQUIRE(static_cast<bool>(actual["globalMuted"]));
                        else
                            HARD_REQUIRE(result["error"]["code"].toString() == "audio_configuration_failed");
                        addScenario(makeJsonObject(
                            {{"name", field},
                             {"status", result["status"].toString() == "ok" ? "passed" : "driver_rejected"},
                             {"requested", c},
                             {"error", result["error"]},
                             {"effective", actual["audioSelection"]["effective"]}}));
                    }
                    state = host.snapshot();
                    auto channels = selection(state);
                    auto input = static_cast<int>(state["audioConfig"]["maxInputChannels"]) > 0 ? "1" : "0";
                    auto output = static_cast<int>(state["audioConfig"]["maxOutputChannels"]) > 0 ? "1" : "0";
                    setJsonProperty(channels, "inputMask", input);
                    setJsonProperty(channels, "outputMask", output);
                    setJsonProperty(channels, "defaultInputChannels", false);
                    setJsonProperty(channels, "defaultOutputChannels", false);
                    auto result = host.mutate("select-audio-device", makeJsonArray({channels}), 60000);
                    HARD_REQUIRE(result["status"].toString() == "ok");
                    HARD_REQUIRE(result["audioSelection"]["effective"]["inputMask"].toString() == input);
                    HARD_REQUIRE(result["audioSelection"]["effective"]["outputMask"].toString() == output);
                    addScenario(makeJsonObject({{"name", "channel masks"},
                                                {"status", "passed"},
                                                {"effective", result["audioSelection"]["effective"]}}));
                    state = host.snapshot();
                    auto none = selection(state);
                    for (auto key : {"input", "output"})
                        setJsonProperty(none, key, "");
                    for (auto key : {"inputMask", "outputMask"})
                        setJsonProperty(none, key, "0");
                    HARD_REQUIRE(host.mutate("select-audio-device", makeJsonArray({none}), 60000)["status"]
                                     .toString() == "ok");
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                    state = host.snapshot();
                    HARD_REQUIRE_FALSE(static_cast<bool>(state["audioSelection"]["driverAvailable"]));
                    setJsonProperty(original, "expectedGeneration",
                                    state["audioSelection"]["generation"].toString());
                    result = host.mutate("select-audio-device", makeJsonArray({original}), 60000);
                    HARD_REQUIRE(result["status"].toString() == "ok");
                    HARD_REQUIRE(static_cast<bool>(result["audioSelection"]["driverAvailable"]));
                    addScenario(makeJsonObject({{"name", "close and reopen driver"},
                                                {"status", "passed"},
                                                {"effective", result["audioSelection"]["effective"]}}));
                    setJsonProperty(row, "final", host.snapshot());
                    setJsonProperty(row, "status", "passed");
                }
                else
                    setJsonProperty(row, "error",
                                    "Enumerated drivers rejected every tested configuration; this backend "
                                    "was not validated.");
            }
            setJsonProperty(row, "scenarios", juce::var(scenarios));
            writeResults();

        }
        catch (const std::exception &error)
        {
            if (row.isVoid())
            {
                row = makeJsonObject({{"backend", backend},
                                      {"status", "failed"},
                                      {"physicalHotplug", "not_executed"},
                                      {"audioOutputMuted", true}});
                rows.add(row);
            }
            setJsonProperty(row, "status", "failed");
            setJsonProperty(row, "error", error.what());
            writeResults();
            anyFailed = true;
        }
        if (hostOwner && hostOwner->isRunning())
        {
            try
            {
                RequestOptions quitOptions;
                quitOptions.timeoutMs = 2000;
                try { hostOwner->request("quit-host", {}, quitOptions); } catch (...) {}
                if (!hostOwner->waitForExit(10000))
                {
                    const auto record = inspectProcess(hostOwner->pid());
                    const auto owned = queryJobProcessIds(hostOwner->jobHandle());
                    HARD_REQUIRE(record.has_value());
                    HARD_REQUIRE(record->creationTime == hostOwner->creationTime());
                    HARD_REQUIRE(std::filesystem::equivalent(record->executablePath, paths.hostExe));
                    HARD_REQUIRE(std::find(owned.begin(), owned.end(), record->pid) != owned.end());
                    hostOwner->kill();
                    setJsonProperty(row, "forcedShutdown", true);
                }
            }
            catch (const std::exception& error)
            {
                setJsonProperty(row, "status", "failed");
                setJsonProperty(row, "shutdownError", error.what());
                anyFailed = true;
            }
        }
        writeResults();
    }
    REQUIRE(sha256FileHexOrEmpty(pref) == prefHash);
    REQUIRE(sha256FileHexOrEmpty(ui) == uiHash);
    wchar_t manufacturer[512]{}, model[512]{};
    DWORD size = sizeof(manufacturer);
    const auto key = L"HARDWARE\\DESCRIPTION\\System\\BIOS";
    REQUIRE(RegGetValueW(HKEY_LOCAL_MACHINE, key, L"SystemManufacturer", RRF_RT_REG_SZ, nullptr, manufacturer,
                         &size) == ERROR_SUCCESS);
    size = sizeof(model);
    REQUIRE(RegGetValueW(HKEY_LOCAL_MACHINE, key, L"SystemProductName", RRF_RT_REG_SZ, nullptr, model,
                         &size) == ERROR_SUCCESS);
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    REQUIRE(GlobalMemoryStatusEx(&memory));
    auto computer = makeJsonObject({{"Manufacturer", juce::String(manufacturer)},
                                    {"Model", juce::String(model)},
                                    {"TotalPhysicalMemory", static_cast<juce::int64>(memory.ullTotalPhys)}});
    SYSTEMTIME utc{};
    GetSystemTime(&utc);
    const auto capturedUtc =
        juce::String::formatted("%04u-%02u-%02uT%02u:%02u:%02u.%03uZ", utc.wYear, utc.wMonth, utc.wDay,
                                utc.wHour, utc.wMinute, utc.wSecond, utc.wMilliseconds);
    auto environment = makeJsonObject({{"hostSha256", juce::String(sha256FileHex(paths.hostExe))},
                                       {"productionPreferencesUnchanged", true},
                                       {"computer", computer},
                                       {"capturedUtc", capturedUtc}});
    REQUIRE(juce::File(juce::String((dir / "environment.json").c_str()))
                .replaceWithText(juce::JSON::toString(environment, false)));
    REQUIRE_FALSE(anyFailed);
}
