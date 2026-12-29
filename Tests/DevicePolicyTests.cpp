#include "GuardedAudioDeviceManager.h"
#include <catch2/catch_test_macros.hpp>

namespace
{
class SimulatedType final : public juce::AudioIODeviceType
{
public:
    explicit SimulatedType(int& attemptsIn) : AudioIODeviceType("Simulated"), attempts(attemptsIn) {}
    void scanForDevices() override {}
    juce::StringArray getDeviceNames(bool) const override { return {"Blocked", "Allowed"}; }
    int getDefaultDeviceIndex(bool) const override { return 0; }
    int getIndexOfDevice(juce::AudioIODevice*, bool) const override { return -1; }
    bool hasSeparateInputsAndOutputs() const override { return true; }
    juce::AudioIODevice* createDevice(const juce::String&, const juce::String&) override
    {
        ++attempts;
        return nullptr; // Simulate a driver that fails at creation, without hardware.
    }
private:
    int& attempts;
};

class SimulatedManager final : public juce::AudioDeviceManager
{
public:
    int attempts = 0;
    bool allBlocked = false;
    void createAudioDeviceTypes(juce::OwnedArray<juce::AudioIODeviceType>& types) override
    {
        types.add(new GuardedAudioDeviceType(std::make_unique<SimulatedType>(attempts),
            [this](const auto&, const auto& input, const auto& output) {
                return !allBlocked && input != "Blocked" && output != "Blocked";
            }));
    }
};
}

TEST_CASE("GuardedAudioDeviceType keeps blocked devices visible, skips blocked defaults, and enforces live policy",
    "[device-policy][unit]")
{
    SimulatedManager manager;
    auto* type = manager.getAvailableDeviceTypes()[0];
    REQUIRE(type->getDeviceNames(false).contains("Blocked"));
    REQUIRE(type->getDefaultDeviceIndex(false) == 1);
    REQUIRE(type->createDevice("Blocked", "Allowed") == nullptr);
    REQUIRE(manager.attempts == 0);
    REQUIRE(type->createDevice("Allowed", "Blocked") == nullptr);
    REQUIRE(manager.attempts == 0);

    type->createDevice("Allowed", "Allowed");
    REQUIRE(manager.attempts == 1);

    manager.allBlocked = true;
    REQUIRE(type->getDefaultDeviceIndex(false) == -1);
    type->createDevice("Allowed", "Allowed");
    REQUIRE(manager.attempts == 1);
}

TEST_CASE("AudioDeviceManager restore, fallback, and restart never reach prohibited drivers and allow explicit retry",
    "[device-policy][unit]")
{
    SimulatedManager manager;
    manager.allBlocked = true;

    juce::XmlElement state("DEVICESETUP");
    state.setAttribute("deviceType", "Simulated");
    state.setAttribute("audioInputDeviceName", "Blocked");
    state.setAttribute("audioOutputDeviceName", "Blocked");
    manager.initialise(2, 2, &state, true);
    manager.restartLastAudioDevice();
    REQUIRE(manager.attempts == 0);

    manager.allBlocked = false;
    state.setAttribute("audioInputDeviceName", "Allowed");
    state.setAttribute("audioOutputDeviceName", "Allowed");
    manager.initialise(2, 2, &state, false);
    REQUIRE(manager.attempts == 1);
}
