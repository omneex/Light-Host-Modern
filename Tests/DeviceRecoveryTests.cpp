#include "DeviceController.h"
#include "AudioChannelAliases.h"
#include "GuardedAudioDeviceManager.h"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <functional>

void lightHostModernLog(const juce::String&) {}

namespace
{
enum class SelectionFault { none, stopped, rate, buffer, inputMask, outputMask };

struct Hardware
{
    StringArray names{"A", "B"};
    int creations = 0, opens = 0, scans = 0;
    bool fail = false;
    SelectionFault fault = SelectionFault::none;
    std::function<void()> opening;
};

class Device final : public AudioIODevice
{
public:
    Device(String name, Hardware& hardware, String backend) : AudioIODevice(name, backend), hardware(hardware) {}
    StringArray getOutputChannelNames() override { return {"Left", "Right", "Aux 1", "Aux 2"}; }
    StringArray getInputChannelNames() override { return {"Left", "Right", "Aux 1", "Aux 2"}; }
    Array<double> getAvailableSampleRates() override { return {44100, 48000, 96000}; }
    Array<int> getAvailableBufferSizes() override { return {64, 256, 1024}; }
    int getDefaultBufferSize() override { return 256; }
    String open(const BigInteger& in, const BigInteger& out, double rate, int block) override
    {
        ++hardware.opens;
        input = in;
        output = out;
        sampleRate = rate;
        blockSize = block;
        const auto fault = selectionFault();
        if (fault == SelectionFault::rate) sampleRate = 44100;
        if (fault == SelectionFault::buffer) blockSize = 1024;
        if (fault == SelectionFault::inputMask) input = BigInteger(1);
        if (fault == SelectionFault::outputMask) output = BigInteger(2);
        if (hardware.opening)
        {
            auto action = std::move(hardware.opening);
            action();
        }
        opened = !hardware.fail;
        return opened ? String{} : "Simulated driver failure";
    }
    void close() override { opened = false; playing = false; }
    bool isOpen() override { return opened; }
    void start(AudioIODeviceCallback* callback) override
    {
        playing = opened && selectionFault() != SelectionFault::stopped;
        if (playing && callback) callback->audioDeviceAboutToStart(this);
    }
    void stop() override { playing = false; }
    bool isPlaying() override { return playing; }
    String getLastError() override { return {}; }
    int getCurrentBufferSizeSamples() override { return blockSize; }
    double getCurrentSampleRate() override { return sampleRate; }
    int getCurrentBitDepth() override { return 32; }
    BigInteger getActiveOutputChannels() const override { return output; }
    BigInteger getActiveInputChannels() const override { return input; }
    int getOutputLatencyInSamples() override { return 16; }
    int getInputLatencyInSamples() override { return 8; }

private:
    SelectionFault selectionFault() const { return getName() == "B" ? hardware.fault : SelectionFault::none; }
    Hardware& hardware;
    bool opened = false, playing = false;
    double sampleRate = 48000;
    int blockSize = 256;
    BigInteger input, output;
};

class DeviceType final : public AudioIODeviceType
{
public:
    explicit DeviceType(Hardware& hardware, String backend = "Simulated")
        : AudioIODeviceType(backend), hardware(hardware) {}
    void scanForDevices() override { ++hardware.scans; }
    StringArray getDeviceNames(bool) const override { return hardware.names; }
    int getDefaultDeviceIndex(bool) const override { return hardware.names.isEmpty() ? -1 : 0; }
    int getIndexOfDevice(AudioIODevice* device, bool) const override { return device ? hardware.names.indexOf(device->getName()) : -1; }
    bool hasSeparateInputsAndOutputs() const override { return true; }
    AudioIODevice* createDevice(const String& output, const String& input) override
    {
        ++hardware.creations;
        if ((!input.isEmpty() && !hardware.names.contains(input))
            || (!output.isEmpty() && !hardware.names.contains(output)))
            return nullptr;
        return new Device(output.isEmpty() ? input : output, hardware, getTypeName());
    }

private:
    Hardware& hardware;
};

class Manager final : public AudioDeviceManager
{
public:
    Hardware hardware;
    Hardware alternative;
    bool includeAlternative = false;
    GuardedAudioDeviceType::Policy policy;
    void createAudioDeviceTypes(OwnedArray<AudioIODeviceType>& types) override
    {
        types.add(new GuardedAudioDeviceType(std::make_unique<DeviceType>(hardware),
            [this](const auto& backend, const auto& in, const auto& out) { return policy && policy(backend, in, out); }));
        if (includeAlternative)
        {
            types.add(new GuardedAudioDeviceType(std::make_unique<DeviceType>(alternative, "Alternative"),
                [this](const auto& backend, const auto& in, const auto& out) { return policy && policy(backend, in, out); }));
        }
    }
};

struct Scenario
{
    Manager manager;
    PropertySet settings;
    DeviceController::Clock::time_point now{};
    DeviceController controller{manager, settings, {}, {}, [this] { return now; }};
    explicit Scenario(const String& mode)
    {
        manager.policy = [this](const auto& backend, const auto& in, const auto& out) {
            return controller.isAudioDeviceCreationAllowed(backend, in, out);
        };
        settings.setValue("audioPersistenceMode", mode);
        settings.setValue("audioPersistenceRetrySeconds", 1);
        settings.setValue("audioPersistenceRetryAttempts", 3);
        for (const auto prefix : {"audioPersistenceLast", "audioPersistenceCustom"})
        {
            settings.setValue(String(prefix) + "Backend", "Simulated");
            settings.setValue(String(prefix) + "InputDevice", "A");
            settings.setValue(String(prefix) + "OutputDevice", "A");
        }
    }
    void advance()
    {
        now += std::chrono::seconds(1);
        controller.tick();
    }
};
}

TEST_CASE("enabled devices reject stale inventories and apply batches atomically", "[device-recovery][unit]")
{
    Scenario scenario("disabled");
    auto choices = scenario.controller.getAvailableAudioChoicesConfiguration();
    auto request = juce::JSON::parse(R"({"backends":{},"devices":{"Simulated|input|A":false},"names":{"Simulated|input|A":"My input"}})");
    request.getDynamicObject()->setProperty("token", choices.token);
    scenario.manager.hardware.names = {"B", "A"};
    REQUIRE(scenario.controller.updateEnabledChoices(request).isNotEmpty());
    REQUIRE_FALSE(scenario.controller.isAudioDeviceBlocked("Simulated", "input", "A"));

    choices = scenario.controller.getAvailableAudioChoicesConfiguration();
    request.getDynamicObject()->setProperty("token", choices.token);
    request["devices"].getDynamicObject()->setProperty("Simulated|input|Missing", false);
    REQUIRE(scenario.controller.updateEnabledChoices(request).isNotEmpty());
    REQUIRE_FALSE(scenario.controller.isAudioDeviceBlocked("Simulated", "input", "A"));

    request["devices"].getDynamicObject()->removeProperty("Simulated|input|Missing");
    REQUIRE(scenario.controller.updateEnabledChoices(request).isEmpty());
    REQUIRE(scenario.controller.isAudioDeviceBlocked("Simulated", "input", "A"));
    REQUIRE_FALSE(scenario.controller.isAudioDeviceBlocked("Simulated", "input", "B"));
    REQUIRE(scenario.settings.getValue("audioDeviceAliases").contains("My input"));
}

TEST_CASE("disabled never substitutes an available device for the saved missing one", "[device-recovery][unit]")
{
    Scenario scenario("disabled");
    XmlElement state("DEVICESETUP");
    state.setAttribute("deviceType", "Simulated");
    state.setAttribute("audioInputDeviceName", "Missing");
    state.setAttribute("audioOutputDeviceName", "Missing");
    scenario.settings.setValue("audioDeviceState", &state);
    scenario.controller.start(false, false);
    REQUIRE(scenario.manager.getCurrentAudioDevice() == nullptr);

    const auto attempts = scenario.manager.hardware.creations;
    for (int i = 0; i < 20; ++i)
        scenario.advance();
    REQUIRE(scenario.manager.hardware.creations <= attempts + 1);
    REQUIRE(scenario.manager.hardware.opens == 0);
    REQUIRE_FALSE(scenario.controller.isAudioDeviceCreationAllowed("Simulated", "A", "A"));
}

TEST_CASE("all modes preserve explicit suspension and never open blocked drivers", "[device-recovery][unit]")
{
    for (const auto* mode : {"disabled", "lastSelected", "custom"})
    {
        CAPTURE(mode);
        Scenario scenario(mode);
        scenario.controller.start(false, true);
        for (int i = 0; i < 60; ++i)
            scenario.advance();
        REQUIRE(scenario.manager.hardware.creations == 0);
        REQUIRE(scenario.controller.setAudioBackendByIndex(0));

        const auto generation = scenario.controller.getGeneration();
        REQUIRE(scenario.controller.addBlockedAudioBackend("Simulated"));
        scenario.advance();
        const auto calls = scenario.manager.hardware.creations;
        for (int i = 0; i < 60; ++i)
            scenario.advance();
        REQUIRE(scenario.manager.hardware.creations == calls);
        REQUIRE(scenario.manager.getCurrentAudioDevice() == nullptr);

        auto config = scenario.controller.getAudioDeviceConfiguration();
        REQUIRE(config.currentInputDeviceIndex == -1);
        REQUIRE(config.currentOutputDeviceIndex == -1);
        REQUIRE(scenario.controller.getGeneration() > generation);
        REQUIRE(scenario.settings.getValue("audioPersistenceLastInputDevice") == "A");
    }
}

TEST_CASE("disappearance, bounded retries and device return", "[device-recovery][unit]")
{
    for (const auto* mode : {"lastSelected", "custom"})
    {
        CAPTURE(mode);
        Scenario scenario(mode);
        scenario.manager.hardware.names = {"B"};
        scenario.controller.start(false, false);
        for (int i = 0; i < 8; ++i)
            scenario.advance();
        auto state = scenario.controller.createDiagnosticsSnapshot(scenario.manager);
        REQUIRE(state.recoveryAttempt == 3);
        REQUIRE(state.recoveryState == "failed");
        REQUIRE(state.recoveryTargetInputDevice == "A");

        scenario.manager.hardware.names = {"A", "B"};
        scenario.controller.devicesChanged();
        scenario.advance();
        REQUIRE(scenario.manager.getCurrentAudioDevice() != nullptr);
        REQUIRE(scenario.manager.getCurrentAudioDevice()->getName() == "A");
    }
}

TEST_CASE("manual selection supersedes retry without a timing grace period", "[device-recovery][unit]")
{
    for (const auto* mode : {"lastSelected", "custom"})
    {
        CAPTURE(mode);
        Scenario scenario(mode);
        scenario.manager.hardware.names = {"B"};
        scenario.controller.start(false, false);
        scenario.advance();
        REQUIRE(scenario.controller.setAudioBackendByIndex(0));
        scenario.manager.hardware.names = {"A", "B"};
        scenario.controller.devicesChanged();
        for (int i = 0; i < 25; ++i)
            scenario.advance();
        REQUIRE(scenario.manager.getCurrentAudioDevice()->getName() == "B");
    }
}

TEST_CASE("complete setup preserves masks, format and stale completions", "[device-recovery][unit]")
{
    Scenario scenario("lastSelected");
    scenario.controller.start(false, true);
    AudioDeviceManager::AudioDeviceSetup setup;
    setup.inputDeviceName = "A";
    setup.outputDeviceName = "A";
    setup.sampleRate = 96000;
    setup.bufferSize = 64;
    setup.useDefaultInputChannels = setup.useDefaultOutputChannels = false;
    setup.inputChannels.setBit(2);
    setup.outputChannels.setBit(3);
    REQUIRE(scenario.controller.apply(scenario.manager, "Simulated", setup).isEmpty());

    auto* device = scenario.manager.getCurrentAudioDevice();
    REQUIRE(device->getCurrentSampleRate() == 96000);
    REQUIRE(device->getCurrentBufferSizeSamples() == 64);
    REQUIRE(device->getActiveInputChannels() == setup.inputChannels);
    REQUIRE(device->getActiveOutputChannels() == setup.outputChannels);

    scenario.manager.closeAudioDevice();
    scenario.manager.hardware.opening = [&] { scenario.controller.setAudioPersistenceMode("disabled"); };
    REQUIRE(scenario.controller.apply(scenario.manager, "Simulated", setup) == "Audio configuration was superseded");
}

TEST_CASE("saved retry values keep their limits", "[device-recovery][unit]")
{
    Scenario scenario("custom");
    scenario.controller.setAudioPersistenceRetrySeconds(0);
    scenario.controller.setAudioPersistenceRetryAttempts(200);
    REQUIRE(scenario.controller.getAudioRecoveryConfiguration().retrySeconds == 1);
    REQUIRE(scenario.controller.getAudioRecoveryConfiguration().retryAttempts == 100);

    scenario.controller.setAudioPersistenceRetrySeconds(60);
    scenario.controller.setAudioPersistenceRetryAttempts(1);
    REQUIRE(scenario.controller.getAudioRecoveryConfiguration().retrySeconds == 60);
    REQUIRE(scenario.controller.getAudioRecoveryConfiguration().retryAttempts == 1);
}

TEST_CASE("custom recovery choices use their own backend without opening it", "[device-recovery][unit]")
{
    Scenario scenario("disabled");
    scenario.manager.includeAlternative = true;
    scenario.manager.alternative.names = {"C", "D"};
    scenario.controller.start(false, true);
    REQUIRE(scenario.controller.setAudioBackendByIndex(0));
    REQUIRE(scenario.controller.setAudioPersistenceCustomBackendByIndex(1));

    const auto choices = scenario.controller.getAudioDeviceConfiguration();
    REQUIRE(choices.customInputDeviceNames == std::vector<String>{"C", "D"});
    REQUIRE(choices.inputDeviceNames == std::vector<String>{"A", "B"});
    REQUIRE(scenario.controller.setAudioPersistenceCustomInputByIndex(0));
    REQUIRE(scenario.controller.setAudioPersistenceCustomOutputByIndex(1));

    const auto saved = scenario.controller.getAudioRecoveryConfiguration();
    REQUIRE(saved.customBackend == "Alternative");
    REQUIRE(saved.customInputDevice == "C");
    REQUIRE(saved.customOutputDevice == "D");
    REQUIRE(scenario.manager.getCurrentAudioDevice()->getTypeName() == "Simulated");
    REQUIRE(scenario.manager.alternative.creations == 0);
}

TEST_CASE("named configuration applies complete masks and reports actual driver format", "[device-recovery][unit]")
{
    Scenario scenario("disabled");
    scenario.controller.start(false, true);

    AudioDeviceSelection selected;
    selected.backend = "Simulated";
    selected.setup.inputDeviceName = "B";
    selected.setup.outputDeviceName = "A";
    selected.setup.inputChannels.setBit(2);
    selected.setup.outputChannels.setBit(1);
    selected.setup.outputChannels.setBit(3);
    selected.setup.useDefaultInputChannels = selected.setup.useDefaultOutputChannels = false;
    selected.setup.sampleRate = 96000;
    selected.setup.bufferSize = 64;
    selected.expectedGeneration = scenario.controller.getGeneration();

    auto value = lightHostModern::audioSelection::setupJson(selected.backend, selected.setup);
    value.getDynamicObject()->setProperty("expectedGeneration", String(selected.expectedGeneration));
    AudioDeviceSelection parsed;
    REQUIRE(lightHostModern::audioSelection::parse(value, parsed));
    REQUIRE(scenario.controller.selectConfiguration(parsed));

    const auto result = scenario.controller.selectionState();
    REQUIRE(result["configured"]["input"].toString() == "B");
    REQUIRE(result["effective"]["output"].toString() == "A");
    REQUIRE(result["effective"]["inputMask"].toString() == "100");
    REQUIRE(result["effective"]["outputMask"].toString() == "1010");
    REQUIRE(static_cast<double>(result["effective"]["sampleRate"]) == 96000);
    REQUIRE(static_cast<int>(result["effective"]["bufferSize"]) == 64);

    const auto calls = scenario.manager.hardware.creations;
    const auto opens = scenario.manager.hardware.opens;
    REQUIRE_FALSE(scenario.controller.selectConfiguration(parsed));
    REQUIRE(scenario.manager.hardware.creations == calls);
    REQUIRE(scenario.manager.hardware.opens == opens);

    value.getDynamicObject()->setProperty("inputMask", String::repeatedString("1", 257));
    REQUIRE_FALSE(lightHostModern::audioSelection::parse(value, parsed));

    selected.expectedGeneration = scenario.controller.getGeneration();
    selected.setup.useDefaultInputChannels = selected.setup.useDefaultOutputChannels = true;
    selected.setup.inputChannels.clear();
    selected.setup.outputChannels.clear();
    REQUIRE(scenario.controller.selectConfiguration(selected));

    const auto restored = scenario.controller.selectionState();
    REQUIRE(restored["effective"]["inputMask"].toString() == "100");
    REQUIRE(restored["effective"]["outputMask"].toString() == "1010");
}

TEST_CASE("a stopped or substituted named selection reports the attempt and restores playback", "[device-recovery][unit]")
{
    struct Case
    {
        SelectionFault fault;
        const char* message;
        const char* property;
        var observed;
    };
    const Case cases[] = {
        {SelectionFault::stopped, "did not start", "processingAvailable", false},
        {SelectionFault::rate, "sample rate", "sampleRate", 44100.0},
        {SelectionFault::buffer, "buffer size", "bufferSize", 1024},
        {SelectionFault::inputMask, "input channel mask", "inputMask", "1"},
        {SelectionFault::outputMask, "output channel mask", "outputMask", "10"}
    };

    for (const auto& test : cases)
    {
        CAPTURE(test.message);
        Scenario scenario("disabled");
        scenario.controller.start(false, true);

        AudioDeviceSelection request;
        request.backend = "Simulated";
        request.setup.inputDeviceName = request.setup.outputDeviceName = "A";
        request.setup.sampleRate = 48000;
        request.setup.bufferSize = 256;
        request.setup.useDefaultInputChannels = request.setup.useDefaultOutputChannels = false;
        request.setup.inputChannels = request.setup.outputChannels = BigInteger(3);
        request.expectedGeneration = scenario.controller.getGeneration();
        REQUIRE(scenario.controller.selectConfiguration(request));
        const auto before = scenario.controller.selectionState();
        const auto saved = scenario.settings.getValue("audioDeviceState");

        scenario.manager.hardware.fault = test.fault;
        request.setup.inputDeviceName = request.setup.outputDeviceName = "B";
        request.setup.sampleRate = 96000;
        request.setup.bufferSize = 64;
        request.setup.inputChannels = BigInteger(4);
        request.setup.outputChannels = BigInteger(10);
        request.expectedGeneration = scenario.controller.getGeneration();
        REQUIRE_FALSE(scenario.controller.selectConfiguration(request));

        const auto after = scenario.controller.selectionState();
        const auto observed = after["attemptedEffective"];
        REQUIRE(after["error"].toString().contains(test.message));
        REQUIRE(observed[test.property] == test.observed);
        REQUIRE(observed["input"].toString() == "B");
        REQUIRE(after["attempted"]["input"].toString() == "B");
        REQUIRE(after["attempted"]["inputMask"].toString() == "100");
        REQUIRE(JSON::toString(after["configured"]) == JSON::toString(before["configured"]));
        REQUIRE(JSON::toString(after["effective"]) == JSON::toString(before["effective"]));
        REQUIRE(static_cast<bool>(after["processingAvailable"]));
        REQUIRE(scenario.settings.getValue("audioDeviceState") == saved);
        REQUIRE(scenario.settings.getValue("audioPersistenceLastInputDevice") == "A");
        REQUIRE(scenario.settings.getValue("audioPersistenceCustomOutputDevice") == "A");

        scenario.controller.invalidateConfiguration();
        REQUIRE(scenario.controller.selectionState()["attemptedEffective"].isVoid());
    }
}

TEST_CASE("named selection accepts driver choices for requested defaults", "[device-recovery][unit]")
{
    for (const auto fault : {SelectionFault::rate, SelectionFault::buffer, SelectionFault::inputMask, SelectionFault::outputMask})
    {
        CAPTURE(static_cast<int>(fault));
        Scenario scenario("disabled");
        scenario.controller.start(false, true);

        AudioDeviceSelection request;
        request.backend = "Simulated";
        request.setup.inputDeviceName = request.setup.outputDeviceName = "B";
        request.setup.sampleRate = 96000;
        request.setup.bufferSize = 64;
        request.setup.useDefaultInputChannels = request.setup.useDefaultOutputChannels = false;
        request.setup.inputChannels = request.setup.outputChannels = BigInteger(3);
        request.expectedGeneration = scenario.controller.getGeneration();
        REQUIRE(scenario.controller.selectConfiguration(request));

        scenario.manager.hardware.fault = fault;
        request.setup.sampleRate = 0;
        request.setup.bufferSize = 0;
        request.setup.useDefaultInputChannels = request.setup.useDefaultOutputChannels = true;
        request.expectedGeneration = scenario.controller.getGeneration();
        REQUIRE(scenario.controller.selectConfiguration(request));

        const auto result = scenario.controller.selectionState();
        const auto effective = result["effective"];
        if (fault == SelectionFault::rate) REQUIRE(static_cast<double>(effective["sampleRate"]) == 44100);
        if (fault == SelectionFault::buffer) REQUIRE(static_cast<int>(effective["bufferSize"]) == 1024);
        if (fault == SelectionFault::inputMask) REQUIRE(effective["inputMask"].toString() == "1");
        if (fault == SelectionFault::outputMask) REQUIRE(effective["outputMask"].toString() == "10");
        REQUIRE(static_cast<bool>(result["processingAvailable"]));
        REQUIRE(result["error"].toString().isEmpty());
        REQUIRE(result["attemptedEffective"].isVoid());
    }
}

TEST_CASE("named options and preferred draft commits never open a driver", "[device-recovery][unit]")
{
    Scenario scenario("custom");
    scenario.controller.start(false, true);
    scenario.manager.includeAlternative = true;
    scenario.manager.alternative.names = {"C", "D"};
    const auto initial = scenario.controller.getGeneration();
    const auto options = scenario.controller.optionsForBackend("Alternative");
    REQUIRE(static_cast<bool>(options["available"]));
    REQUIRE(options["inputs"].getArray()->getFirst().toString() == "C");
    REQUIRE(scenario.controller.getGeneration() == initial);
    REQUIRE(scenario.manager.alternative.creations == 0);

    REQUIRE(scenario.controller.setPreferredDevice("Alternative", "C", "D", initial));
    const auto recovery = scenario.controller.getAudioRecoveryConfiguration();
    REQUIRE(recovery.customBackend == "Alternative");
    REQUIRE(recovery.customInputDevice == "C");
    REQUIRE(recovery.customOutputDevice == "D");
    REQUIRE(scenario.manager.alternative.creations == 0);
    REQUIRE(scenario.manager.hardware.creations == 0);
    REQUIRE_FALSE(scenario.controller.setPreferredDevice("Simulated", "A", "A", initial));
}

TEST_CASE("opening a suspended backend resets obsolete default channel requirements", "[device-recovery][unit]")
{
    Scenario scenario("disabled");
    // Seed JUCE's obsolete defaults before installing the controller guard.
    const auto strictPolicy = scenario.manager.policy;
    scenario.manager.policy = [](const auto&, const auto&, const auto&) { return true; };
    REQUIRE(scenario.manager.initialise(0, 2, nullptr, false).isEmpty());
    scenario.manager.policy = strictPolicy;
    scenario.manager.closeAudioDevice();
    scenario.controller.start(false, true);

    AudioDeviceSelection selected;
    selected.backend = "Simulated";
    selected.setup.inputDeviceName = selected.setup.outputDeviceName = "A";
    selected.setup.useDefaultInputChannels = selected.setup.useDefaultOutputChannels = true;
    selected.expectedGeneration = scenario.controller.getGeneration();
    REQUIRE(scenario.controller.selectConfiguration(selected));

    const auto effective = scenario.controller.selectionState()["effective"];
    REQUIRE(effective["inputMask"].toString() == String::repeatedString("1", 256));
    REQUIRE(effective["outputMask"].toString() == String::repeatedString("1", 256));
}

TEST_CASE("a failed manual open preserves an editable named attempt without saving it", "[device-recovery][unit]")
{
    Scenario scenario("disabled");
    scenario.controller.start(false, true);
    scenario.manager.hardware.fail = true;

    AudioDeviceSelection selected;
    selected.backend = "Simulated";
    selected.setup.inputDeviceName = "B";
    selected.setup.outputDeviceName = "A";
    selected.expectedGeneration = scenario.controller.getGeneration();
    REQUIRE_FALSE(scenario.controller.selectConfiguration(selected));

    const auto state = scenario.controller.selectionState();
    REQUIRE_FALSE(static_cast<bool>(state["driverAvailable"]));
    REQUIRE(state["editable"]["backend"].toString() == "Simulated");
    REQUIRE(state["attempted"]["input"].toString() == "B");

    const auto options = scenario.controller.getAudioDeviceConfiguration();
    REQUIRE(options.currentBackendIndex == 0);
    REQUIRE(options.inputDeviceNames.size() == 2);
    REQUIRE(options.currentInputDeviceIndex == -1);
    REQUIRE(scenario.settings.getValue("audioPersistenceLastInputDevice") == "A");

    scenario.controller.setAudioPersistenceMode("lastSelected");
    REQUIRE(scenario.controller.selectionState()["attempted"].isVoid());
}

TEST_CASE("blocked named choices never create devices and explicit None remains suspended", "[device-recovery][unit]")
{
    Scenario scenario("lastSelected");
    scenario.controller.start(false, true);
    AudioDeviceSelection selected;
    selected.backend = "Simulated";
    selected.setup.inputDeviceName = selected.setup.outputDeviceName = "A";

    scenario.controller.addBlockedAudioBackend("Simulated");
    selected.expectedGeneration = scenario.controller.getGeneration();
    REQUIRE_FALSE(scenario.controller.selectConfiguration(selected));
    REQUIRE(scenario.manager.hardware.creations == 0);

    scenario.controller.removeBlockedAudioBackend(0);
    selected.expectedGeneration = scenario.controller.getGeneration();
    REQUIRE(scenario.controller.selectConfiguration(selected));

    AudioDeviceSelection none;
    none.expectedGeneration = scenario.controller.getGeneration();
    REQUIRE(scenario.controller.selectConfiguration(none));
    REQUIRE(scenario.manager.getCurrentAudioDevice() == nullptr);

    const auto calls = scenario.manager.hardware.creations;
    for (int i = 0; i < 5; ++i)
        scenario.advance();
    REQUIRE(calls == scenario.manager.hardware.creations);
    REQUIRE(scenario.settings.getBoolValue("audioSelectionSuspended"));
}

TEST_CASE("mono and UI preferences follow device identity rather than active channel masks", "[device-recovery][unit]")
{
    Scenario scenario("disabled");
    scenario.controller.start(false, true);
    AudioDeviceSelection selected;
    selected.backend = "Simulated";
    selected.setup.inputDeviceName = selected.setup.outputDeviceName = "A";
    selected.setup.inputChannels = selected.setup.outputChannels = BigInteger(3);
    selected.setup.useDefaultInputChannels = selected.setup.useDefaultOutputChannels = false;
    const auto apply = [&] {
        selected.expectedGeneration = scenario.controller.getGeneration();
        return scenario.controller.selectConfiguration(selected);
    };
    REQUIRE(apply());

    const auto inputKey = scenario.controller.monoInputsKey();
    const auto outputKey = scenario.controller.monoOutputKey();
    REQUIRE(inputKey.isNotEmpty());
    REQUIRE(outputKey.isNotEmpty());
    REQUIRE(inputKey != outputKey);

    scenario.settings.setValue(outputKey, true);
    REQUIRE(static_cast<bool>(scenario.controller.selectionState()["mainOutputPairActive"]));

    selected.setup.outputChannels = BigInteger(5);
    REQUIRE(apply());
    REQUIRE_FALSE(static_cast<bool>(scenario.controller.selectionState()["mainOutputPairActive"]));
    REQUIRE(scenario.controller.monoOutputKey() == outputKey);
    REQUIRE(scenario.controller.selectionState()["preferenceKey"].toString() == inputKey);

    selected.setup.inputDeviceName = selected.setup.outputDeviceName = "B";
    REQUIRE(apply());
    REQUIRE(scenario.controller.monoOutputKey() != outputKey);
    REQUIRE_FALSE(scenario.settings.getBoolValue(scenario.controller.monoOutputKey(), false));

    selected.setup.inputDeviceName = selected.setup.outputDeviceName = "A";
    REQUIRE(apply());
    REQUIRE(scenario.settings.getBoolValue(scenario.controller.monoOutputKey(), false));
}

TEST_CASE("restoring a pair removes inherited individual names only within that pair", "[device-recovery][unit]")
{
    DynamicObject names;
    lightHostModern::editAudioChannelAlias(names, 0, 1, "Left renamed");
    lightHostModern::editAudioChannelAlias(names, 1, 1, "Right renamed");
    lightHostModern::editAudioChannelAlias(names, 2, 1, "Keep aux");
    lightHostModern::editAudioChannelAlias(names, 0, 2, "");
    REQUIRE_FALSE(names.hasProperty("0:1"));
    REQUIRE_FALSE(names.hasProperty("1:1"));
    REQUIRE_FALSE(names.hasProperty("0:2"));
    REQUIRE(names.getProperty("2:1").toString() == "Keep aux");

    lightHostModern::editAudioChannelAlias(names, 0, 2, "Pair renamed");
    lightHostModern::editAudioChannelAlias(names, 1, 1, "Right renamed");
    REQUIRE_FALSE(names.hasProperty("0:2"));

    lightHostModern::editAudioChannelAlias(names, 1, 1, "");
    REQUIRE_FALSE(names.hasProperty("1:1"));
    REQUIRE(names.getProperty("2:1").toString() == "Keep aux");
}
