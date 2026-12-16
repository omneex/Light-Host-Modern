#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <thread>

using namespace lightHostModern::tests::harness;

TEST_CASE("Isolated plugin audio on hardware", "[.hardware][isolated-audio]")
{
    auto secondsText = getEnvironmentVariableValue(L"LIGHTHOST_ISOLATED_AUDIO_SECONDS");
    const int seconds = secondsText.empty() ? 60 : std::stoi(secondsText);
    REQUIRE(seconds >= 5);
    REQUIRE(seconds <= 1800);
    auto ratioText = getEnvironmentVariableValue(L"LIGHTHOST_ISOLATED_AUDIO_MAX_MISSED_RATIO");
    const double maximumRatio = ratioText.empty() ? 0.001 : std::stod(ratioText);
    REQUIRE(maximumRatio >= 0);
    REQUIRE(maximumRatio <= 1);
    auto bufferText = getEnvironmentVariableValue(L"LIGHTHOST_ISOLATED_AUDIO_BUFFER_SIZE");
    const int buffer = bufferText.empty() ? 0 : std::stoi(bufferText);
    REQUIRE(buffer >= 0);
    REQUIRE(buffer <= 8192);
    const auto paths = resolveTestBinaryPaths();
    REQUIRE(std::filesystem::exists(paths.scenarioPluginVst3));
    auto backendsText = getEnvironmentVariableValue(L"LIGHTHOST_ISOLATED_AUDIO_BACKENDS");
    juce::StringArray backends;
    if (backendsText.empty())
    {
        backends.add("Windows Audio");
        backends.add("ASIO");
    }
    else
        backends.addTokens(juce::String(backendsText.c_str()), ";", "");
    juce::Array<juce::var> rows;
    for (const auto &backend : backends)
    {
        INFO(backend.toStdString());
        HostFixtureOptions options;
        options.passNoAudioFlag = false;
        options.cleanupOnDestroy = false;
        IsolatedHostFixture host(L"isolated-audio", options);
        host.start();
        auto change = [&](const juce::String &cmd, const juce::Array<juce::var> &args = {})
        {
            auto result = host.mutate(cmd, args, 45000);
            INFO(juce::JSON::toString(result).toStdString());
            REQUIRE(result["status"].toString() == "ok");
            return result;
        };
        change("set-global-mute", makeJsonArray({true}));
        change("begin-plugin-scan");
        change("scan-plugin-path", makeJsonArray({juce::String(paths.scenarioPluginVst3.c_str())}));
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
        while (static_cast<bool>(host.request("plugin-scan-status")["active"]))
        {
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        auto state = host.snapshot();
        REQUIRE(state["knownPluginList"].size() > 0);
        auto known = state["knownPluginList"][0]["knownId"];
        REQUIRE(known.toString().isNotEmpty());
        change("add-known-plugin", makeJsonArray({known}));
        state = host.snapshot();
        REQUIRE(state["activePlugins"].size() > 0);
        auto id = state["activePlugins"][0]["instanceId"];
        change("operating-command",
               makeJsonArray({makeJsonObject({{"action", "isolation"},
                                              {"id", id},
                                              {"enabled", true},
                                              {"profileId", state["operating"]["activeProfile"]},
                                              {"generation", state["operating"]["generation"]}})}));
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (host.snapshot()["activePlugins"][0]["loading"].toString() != "loaded")
        {
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        change("measure-callbacks", makeJsonArray({2, seconds}));
        state = host.snapshot();
        auto devices = host.request("audio-device-options", makeJsonArray({backend}));
        REQUIRE(static_cast<bool>(devices["available"]));
        REQUIRE(devices["suggestedOutput"].toString().isNotEmpty());
        auto asio = getEnvironmentVariableValue(L"LIGHTHOST_ISOLATED_AUDIO_ASIO_DEVICE");
        auto device = backend == "ASIO" && !asio.empty() ? juce::String(asio.c_str())
                                                         : devices["suggestedOutput"].toString();
        bool found = false;
        if (auto *outputs = devices["outputs"].getArray())
            for (auto &item : *outputs)
                if (item.toString() == device)
                    found = true;
        REQUIRE(found);
        auto selection = makeJsonObject(
            {{"backend", backend},
             {"input", static_cast<bool>(devices["separateInputsAndOutputs"]) ? juce::String() : device},
             {"output", device},
             {"inputMask", "0"},
             {"outputMask", "11"},
             {"defaultInputChannels", false},
             {"defaultOutputChannels", false},
             {"sampleRate", 48000},
             {"bufferSize", buffer},
             {"expectedGeneration", state["audioSelection"]["generation"]}});
        change("select-audio-device", makeJsonArray({selection}));
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds + 25);
        juce::var measurement;
        do
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            state = host.snapshot();
            REQUIRE(static_cast<bool>(state["globalMuted"]));
            REQUIRE(static_cast<int>(state["diagnostics"]["inputChannels"]) == 0);
            REQUIRE(state["activePlugins"][0]["loading"].toString() == "loaded");
            measurement = host.request("callback-measurement");
            REQUIRE(measurement["phase"].toString() != "interrupted");
            REQUIRE(std::chrono::steady_clock::now() <= deadline);
        } while (measurement["phase"].toString() != "completed");
        auto diagnostic = state["diagnostics"], worker = state["activePlugins"][0]["worker"];
        REQUIRE(static_cast<int>(diagnostic["processFailures"]) == 0);
        REQUIRE(static_cast<juce::int64>(diagnostic["processedBlocks"]) > 0);
        auto workerBlocks = static_cast<double>(diagnostic["processedSamples"]) /
                            std::max(1.0, static_cast<double>(worker["blockSize"]));
        auto ratio = static_cast<double>(worker["underruns"]) / std::max(1.0, workerBlocks);
        rows.add(makeJsonObject({{"passed", ratio <= maximumRatio},
                                 {"backend", backend},
                                 {"profile", juce::String(host.directory().c_str())},
                                 {"outputMuted", true},
                                 {"inputChannels", 0},
                                 {"seconds", seconds},
                                 {"missedBlockRatio", ratio},
                                 {"maximumMissedBlockRatio", maximumRatio},
                                 {"effective", state["audioSelection"]["effective"]},
                                 {"worker", worker},
                                 {"diagnostics", diagnostic},
                                 {"measurement", measurement}}));
        auto out = getEnvironmentVariableValue(L"LIGHTHOST_ISOLATED_AUDIO_OUTPUT_DIRECTORY");
        auto dir = out.empty() ? paths.repoRoot / "out" / "isolated-audio" : std::filesystem::path(out);
        std::filesystem::create_directories(dir);
        REQUIRE(juce::File(juce::String((dir / "results.json").c_str()))
                    .replaceWithText(juce::JSON::toString(juce::var(rows), false)));
        REQUIRE(ratio <= maximumRatio);
        change("flush-session");
        REQUIRE(host.stop() == 0);
    }
}
