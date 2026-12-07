#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cmath>
#include <functional>
#include <thread>

using namespace lightHostModern::tests::harness;

TEST_CASE("Profile digest snapshot benchmark", "[.benchmark][profile-digest]")
{
    juce::Array<juce::var> results;
    for (const int stateBytes : {4, 16777216})
    {
        HostFixtureOptions options;
        options.cleanupOnDestroy = false;
        options.passNoAudioFlag = false;
        IsolatedHostFixture host(L"digest-benchmark", options);
        host.writeUiSettingsFixture(1);
        const juce::File settings(juce::String(host.settingsFilePath().c_str()));
        auto xml = juce::XmlDocument::parse(settings);
        REQUIRE(xml != nullptr);
        // Locate STATE recursively: fixture layout may contain other VALUE elements.
        std::function<juce::XmlElement *(juce::XmlElement *)> findState =
            [&](juce::XmlElement *e) -> juce::XmlElement *
        {
            if (e->hasTagName("INSTANCE"))
                return e->getChildByName("STATE");
            for (auto *child : e->getChildIterator())
                if (auto *found = findState(child))
                    return found;
            return nullptr;
        };
        auto *state = findState(xml.get());
        REQUIRE(state != nullptr);
        state->deleteAllChildElements();
        const auto length = static_cast<size_t>(std::ceil(stateBytes * 8.0 / 6.0));
        state->addTextElement(juce::String(stateBytes) + "." + juce::String(std::string(length, '.')));
        REQUIRE(xml->writeTo(settings));
        host.start({}, 45000);
        auto snapshot = host.snapshot(15000);
        REQUIRE(static_cast<int>(snapshot["hostPid"]) == static_cast<int>(host.pid()));
        std::this_thread::sleep_for(std::chrono::seconds(3));
        juce::Array<juce::var> samples;
        double total = 0;
        for (int i = 0; i < 5; ++i)
        {
            const auto start = std::chrono::steady_clock::now();
            snapshot = host.snapshot(15000);
            const auto elapsed =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            const auto rounded = std::round(elapsed * 100.0) / 100.0;
            samples.add(rounded);
            total += rounded;
        }
        auto row = makeJsonObject({{"stateBytes", stateBytes},
                                   {"timesMs", juce::var(samples)},
                                   {"meanMs", total / 5.0},
                                   {"hostPid", static_cast<int>(host.pid())},
                                   {"directory", juce::String(host.directory().c_str())},
                                   {"activeCount", snapshot["activePlugins"].size()}});
        results.add(row);
        REQUIRE(host.stop(20000) == 0);
    }
    const auto output = resolveRepoRoot() / "out" / "profile-digest-benchmark-results.json";
    const juce::File file(juce::String(output.c_str()));
    REQUIRE(file.replaceWithText(juce::JSON::toString(juce::var(results), false)));
    INFO(juce::JSON::toString(juce::var(results), false).toStdString());
}
