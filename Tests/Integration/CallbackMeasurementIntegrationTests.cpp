#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <thread>

using namespace lightHostModern::tests::harness;

namespace
{
struct CallbackReport
{
    juce::var value;
    std::filesystem::path directory;
    bool write() const
    {
        std::filesystem::create_directories(directory);
        const juce::File output(juce::String((directory / "results.json").c_str()));
        return output.replaceWithText(juce::JSON::toString(value, false));
    }
    ~CallbackReport()
    {
        try
        {
            write();
        }
        catch (...)
        {
        }
    }
};
} // namespace

TEST_CASE("Real callback measurement", "[.hardware][callback-measurement]")
{
    HostFixtureOptions fixtureOptions;
    fixtureOptions.passNoAudioFlag = false;
    fixtureOptions.cleanupOnDestroy = false;
    IsolatedHostFixture host(L"callback", fixtureOptions);
    auto outputDirectory = getEnvironmentVariableValue(L"LIGHTHOST_CALLBACK_OUTPUT_DIRECTORY");
    CallbackReport report{makeJsonObject({{"profile", juce::String(host.directory().c_str())},
                                          {"status", "failed"},
                                          {"inputOpened", false},
                                          {"outputMuted", true},
                                          {"performanceAcceptance", false}}),
                          outputDirectory.empty() ? resolveRepoRoot() / "out" / "callback-measurement"
                                                  : std::filesystem::path(outputDirectory)};
    host.start();
    auto initial = host.snapshot();
    REQUIRE_FALSE(static_cast<bool>(initial["audioSelection"]["driverAvailable"]));
    REQUIRE(host.mutate("measure-callbacks", makeJsonArray({1, 2}))["status"].toString() == "ok");
    REQUIRE(host.mutate("measure-callbacks", makeJsonArray({0, 1}))["error"]["code"].toString() ==
            "measurement_unavailable");
    REQUIRE(host.mutate("set-global-mute", makeJsonArray({true}))["status"].toString() == "ok");
    auto options = host.request("audio-device-options", makeJsonArray({"Windows Audio"}));
    REQUIRE(static_cast<bool>(options["available"]));
    REQUIRE(options["suggestedOutput"].toString().isNotEmpty());
    auto selection =
        makeJsonObject({{"backend", "Windows Audio"},
                        {"input", ""},
                        {"output", options["suggestedOutput"]},
                        {"inputMask", "0"},
                        {"outputMask", "0"},
                        {"defaultInputChannels", false},
                        {"defaultOutputChannels", true},
                        {"sampleRate", 48000},
                        {"bufferSize", 0},
                        {"expectedGeneration", initial["audioSelection"]["generation"].toString()}});
    auto opened = host.mutate("select-audio-device", makeJsonArray({selection}));
    REQUIRE(opened["status"].toString() == "ok");
    REQUIRE(static_cast<bool>(opened["audioSelection"]["driverAvailable"]));
    setJsonProperty(report.value, "selection", opened["audioSelection"]);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    juce::var measurement;
    do
    {
        measurement = host.request("callback-measurement");
        REQUIRE(measurement["phase"].toString() != "interrupted");
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        if (measurement["phase"].toString() == "completed")
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    } while (true);
    auto final = host.snapshot();
    auto diagnostic = final["diagnostics"];
    setJsonProperty(report.value, "measurement", measurement);
    setJsonProperty(report.value, "diagnostics", diagnostic);
    REQUIRE(static_cast<bool>(final["globalMuted"]));
    REQUIRE(static_cast<int>(diagnostic["inputChannels"]) == 0);
    const auto num = [](const juce::var &v) { return static_cast<juce::int64>(v); };
    REQUIRE(num(measurement["windowEndTick"]) - num(measurement["windowStartTick"]) ==
            2 * num(measurement["frequency"]));
    const auto count = num(measurement["callbacks"]), samples = num(measurement["samples"]);
    REQUIRE(count > 0);
    REQUIRE(samples > 0);
    REQUIRE(samples <= num(diagnostic["processedSamples"]));
    REQUIRE(count <= num(diagnostic["processedBlocks"]));
    REQUIRE(samples == count * num(diagnostic["bufferSize"]));
    REQUIRE_FALSE(measurement["p95UpperTicks"].isVoid());
    REQUIRE_FALSE(measurement["p99UpperTicks"].isVoid());
    REQUIRE(num(measurement["p95UpperTicks"]) <= num(measurement["p99UpperTicks"]));
    REQUIRE(static_cast<double>(measurement["p99UpperTicks"]) <=
            static_cast<double>(measurement["maximumTicks"]) *
                (1.0 + static_cast<double>(measurement["quantileRelativeErrorBound"])));
    const bool audit = static_cast<bool>(measurement["hostAllocationAuditAvailable"]);
    if (!getEnvironmentVariableValue(L"LIGHTHOST_REQUIRE_ALLOCATION_AUDIT").empty())
        REQUIRE(audit);
    if (audit)
    {
        REQUIRE(num(measurement["hostAllocations"]) == 0);
        REQUIRE(num(measurement["hostFrees"]) == 0);
    }
    REQUIRE_FALSE(static_cast<bool>(measurement["thirdPartyAllocationAuditAvailable"]));
    REQUIRE(host.stop() == 0);
    setJsonProperty(report.value, "status", "passed");
    const bool reportWritten = report.write();
    if (!reportWritten)
        setJsonProperty(report.value, "status", "failed");
    REQUIRE(reportWritten);
}
