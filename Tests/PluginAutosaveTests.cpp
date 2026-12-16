#include "AudioEngine.h"
#include "Harness/JuceTestInit.h"
#include <catch2/catch_test_macros.hpp>
#include <Windows.h>
#include <array>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <thread>

LIGHTHOST_REGISTER_JUCE_GUI_LISTENER();

using namespace std::chrono_literals;

namespace
{
ApplicationProperties* properties = nullptr;

struct ScopedTestProfile
{
    File directory;
    ApplicationProperties isolatedProperties;

    explicit ScopedTestProfile(const String& prefix)
        : directory(File::getSpecialLocation(File::tempDirectory).getChildFile(prefix + Uuid().toString()))
    {
        REQUIRE(directory.createDirectory().wasOk());
        PropertiesFile::Options options;
        options.applicationName = "LightHostModern";
        options.filenameSuffix = ".settings";
        options.folderName = directory.getFullPathName();
        isolatedProperties.setStorageParameters(options);
        isolatedProperties.getUserSettings()->setValue("audioSelectionSuspended", true);
        properties = &isolatedProperties;
    }

    ~ScopedTestProfile()
    {
        properties = nullptr;
        directory.deleteRecursively();
    }

    PropertiesFile& settings() { return *isolatedProperties.getUserSettings(); }
};

PluginDescription fixtureDescription()
{
    PluginDescription description;
    description.name = "Slow state fixture";
    description.pluginFormatName = "AutosaveTest";
    description.fileOrIdentifier = "slow-state";
    description.uniqueId = 1;
    description.numInputChannels = description.numOutputChannels = 1;
    return description;
}

class SlowStatePlugin final : public AudioPluginInstance
{
public:
    enum class CaptureMode { normal, throws, oversized, dirtyDuringCapture };

    SlowStatePlugin() : AudioPluginInstance(BusesProperties().withInput("In", AudioChannelSet::mono(), true)
        .withOutput("Out", AudioChannelSet::mono(), true)) {}

    const String getName() const override { return fixtureDescription().name; }
    void fillInPluginDescription(PluginDescription& description) const override { description = fixtureDescription(); }
    void prepareToPlay(double, int) override {}
    void releaseResources() override {}
    void processBlock(AudioBuffer<float>& audio, MidiBuffer&) override { audio.applyGain(static_cast<float>(getGain())); }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}
    bool hasEditor() const override { return false; }
    AudioProcessorEditor* createEditor() override { return nullptr; }

    void getStateInformation(MemoryBlock& state) override
    {
        ++captures;
        if (captureMode == CaptureMode::throws) throw std::runtime_error("Synthetic state capture failure");
        if (captureMode == CaptureMode::oversized)
        {
            state.setSize(lightHostModern::maximumPluginStateBytes + 1);
            return;
        }
        if (captureMode == CaptureMode::dirtyDuringCapture)
        {
            const int stale = staleCaptureGain;
            state.replaceAll(&stale, sizeof(stale));
            editGain(dirtyTargetGain);
            return;
        }
        const int value = getGain();
        std::this_thread::sleep_for(200ms);
        state.replaceAll(&value, sizeof(value));
    }

    void setStateInformation(const void* data, int bytes) override
    {
        if (bytes != static_cast<int>(sizeof(int))) return;
        int value = 0;
        std::memcpy(&value, data, sizeof(value));
        gain = value;
    }

    void editGain(int value)
    {
        gain = value;
        updateHostDisplay(AudioProcessorListener::ChangeDetails{}.withNonParameterStateChanged(true));
    }

    int getGain() const { return gain.load(); }
    int captures = 0;
    int staleCaptureGain = 1;
    int dirtyTargetGain = 1;
    CaptureMode captureMode = CaptureMode::normal;

private:
    std::atomic<int> gain{1};
};

class TestFormat final : public AudioPluginFormat
{
public:
    String getName() const override { return fixtureDescription().pluginFormatName; }
    void findAllTypesForFile(OwnedArray<PluginDescription>&, const String&) override {}
    bool fileMightContainThisPluginType(const String& path) override { return path == fixtureDescription().fileOrIdentifier; }
    String getNameOfPluginFromIdentifier(const String&) override { return fixtureDescription().name; }
    bool pluginNeedsRescanning(const PluginDescription&) override { return false; }
    bool doesPluginStillExist(const PluginDescription&) override { return true; }
    bool canScanForPlugins() const override { return false; }
    bool isTrivialToScan() const override { return true; }
    StringArray searchPathsForPlugins(const FileSearchPath&, bool, bool) override { return {}; }
    FileSearchPath getDefaultLocationsToSearch() override { return {}; }
    bool requiresUnblockedMessageThreadDuringCreation(const PluginDescription&) const override { return false; }

    SlowStatePlugin* instance = nullptr;

private:
    void createPluginInstance(const PluginDescription&, double, int, PluginCreationCallback callback) override
    {
        auto plugin = std::make_unique<SlowStatePlugin>();
        instance = plugin.get();
        callback(std::move(plugin), {});
    }
};

struct PlaybackProbe
{
    std::atomic<bool> monitoring{false};
    std::atomic<unsigned> audibleBlocks{0}, silentBlocks{0};
};

class TestDevice final : public AudioIODevice
{
public:
    explicit TestDevice(PlaybackProbe& probeIn) : AudioIODevice("Signal", "AutosaveTest"), probe(probeIn) {}
    ~TestDevice() override { close(); }
    StringArray getOutputChannelNames() override { return {"Output"}; }
    StringArray getInputChannelNames() override { return {"Input 1", "Input 2"}; }
    Array<double> getAvailableSampleRates() override { return {48000.0}; }
    Array<int> getAvailableBufferSizes() override { return {64}; }
    int getDefaultBufferSize() override { return 64; }
    int getCurrentBufferSizeSamples() override { return 64; }
    double getCurrentSampleRate() override { return 48000; }
    int getCurrentBitDepth() override { return 32; }
    int getOutputLatencyInSamples() override { return 0; }
    int getInputLatencyInSamples() override { return 0; }
    BigInteger getActiveOutputChannels() const override { return BigInteger(1); }
    BigInteger getActiveInputChannels() const override { return inputMask; }
    bool isOpen() override { return opened; }
    bool isPlaying() override { return running.load(); }
    String getLastError() override { return {}; }

    String open(const BigInteger& inputs, const BigInteger&, double, int) override
    {
        inputMask = inputs;
        opened = true;
        return {};
    }

    void close() override
    {
        stop();
        opened = false;
    }

    void start(AudioIODeviceCallback* receiver) override
    {
        callback = receiver;
        callback->audioDeviceAboutToStart(this);
        startPlayback();
    }

    void stop() override
    {
        if (!running.exchange(false)) return;
        audio.join();
        callback->audioDeviceStopped();
    }

    float restartWithInputMask(const BigInteger& inputs)
    {
        stop();
        inputMask = inputs;
        callback->audioDeviceAboutToStart(this);
        const auto startupSample = renderSignal();
        startPlayback();
        return startupSample;
    }

private:
    void startPlayback()
    {
        running = true;
        audio = std::thread([this] {
            while (running)
            {
                if (renderSignal() > 0.0f) ++probe.audibleBlocks;
                else if (probe.monitoring) ++probe.silentBlocks;
                std::this_thread::sleep_for(2ms);
            }
        });
    }

    float renderSignal()
    {
        std::array<float, 64> input, output{};
        input.fill(0.25f);
        const float* inputs[] = {input.data()};
        float* outputs[] = {output.data()};
        callback->audioDeviceIOCallbackWithContext(inputs, 1, outputs, 1, static_cast<int>(input.size()), {});
        return output.back();
    }

    PlaybackProbe& probe;
    BigInteger inputMask;
    bool opened = false;
    std::atomic<bool> running{false};
    AudioIODeviceCallback* callback = nullptr;
    std::thread audio;
};

class TestDeviceType final : public AudioIODeviceType
{
public:
    explicit TestDeviceType(PlaybackProbe& probeIn) : AudioIODeviceType("AutosaveTest"), probe(probeIn) {}
    void scanForDevices() override {}
    StringArray getDeviceNames(bool) const override { return {"Signal"}; }
    int getDefaultDeviceIndex(bool) const override { return 0; }
    int getIndexOfDevice(AudioIODevice* device, bool) const override { return device ? 0 : -1; }
    bool hasSeparateInputsAndOutputs() const override { return false; }
    AudioIODevice* createDevice(const String&, const String&) override { return new TestDevice(probe); }

private:
    PlaybackProbe& probe;
};

template <typename Condition>
bool dispatchUntil(std::chrono::milliseconds timeout, Condition condition)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    do
    {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        if (condition()) return true;
        std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

TestFormat& installFormat(AudioEngine& engine)
{
    auto format = std::make_unique<TestFormat>();
    auto& installed = *format;
    engine.getFormatManager().addFormat(std::move(format));
    return installed;
}

String operate(AudioEngine& engine, const String& action, const String& id = {}, const String& name = {}, bool discard = false)
{
    const auto state = engine.getOperatingState();
    var request(new DynamicObject());
    request.getDynamicObject()->setProperty("action", action);
    request.getDynamicObject()->setProperty("id", id);
    request.getDynamicObject()->setProperty("name", name);
    request.getDynamicObject()->setProperty("discard", discard);
    request.getDynamicObject()->setProperty("profileId", state["activeProfile"]);
    request.getDynamicObject()->setProperty("generation", state["generation"]);
    return engine.handleOperatingCommand(request);
}
}

ApplicationProperties& getAppProperties() { return *properties; }
void lightHostModernLog(const String&) {}
void setLightHostModernCrashContext(const String&) {}
void clearLightHostModernCrashContext() {}

TEST_CASE("slow automatic plugin capture stays pending while the device is attached and saves the latest edit after close",
    "[plugin-autosave][unit]")
{
    ScopedTestProfile profile("lhm-autosave-");
    auto& settings = profile.settings();

    constexpr int latestGain = 4;
    PlaybackProbe probe;
    {
        AudioEngine engine(false, true);
        auto& format = installFormat(engine);
        engine.getKnownPluginList().addType(fixtureDescription());
        REQUIRE(engine.addKnownPluginByIndex(0));
        REQUIRE(format.instance != nullptr);
        auto& plugin = *format.instance;
        INFO(engine.getSessionSaveStatus().error);
        REQUIRE(static_cast<bool>(engine.flushSession()));

        const auto initialRevision = engine.getSessionSaveStatus().savedRevision;
        const int initialCaptures = plugin.captures;

        auto& manager = engine.getDeviceManager();
        manager.addAudioDeviceType(std::make_unique<TestDeviceType>(probe));
        manager.setCurrentAudioDeviceType("AutosaveTest", false);
        auto setup = manager.getAudioDeviceSetup();
        setup.inputDeviceName = setup.outputDeviceName = "Signal";
        setup.useDefaultInputChannels = setup.useDefaultOutputChannels = false;
        setup.inputChannels = setup.outputChannels = BigInteger(1);
        REQUIRE(manager.setAudioDeviceSetup(setup, false).isEmpty());
        REQUIRE(dispatchUntil(2s, [&] { return probe.audibleBlocks >= 8; }));
        probe.monitoring = true;
        const auto playbackRevision = engine.getChainVersion();

        for (const int value : {2, 3})
        {
            CAPTURE(value);
            const auto before = probe.audibleBlocks.load();
            plugin.editGain(value);
            dispatchUntil(1800ms, [] { return false; });
            REQUIRE(probe.audibleBlocks > before);
            REQUIRE(probe.silentBlocks == 0);
            REQUIRE(plugin.captures == initialCaptures);
            REQUIRE(engine.getSessionSaveStatus().requestedRevision == initialRevision);
            REQUIRE(engine.getChainVersion() == playbackRevision);
        }

        auto* const attachedDevice = manager.getCurrentAudioDevice();
        REQUIRE(attachedDevice != nullptr);
        attachedDevice->stop();
        plugin.editGain(latestGain);
        dispatchUntil(1800ms, [] { return false; });
        REQUIRE(manager.getCurrentAudioDevice() == attachedDevice);
        REQUIRE(attachedDevice->isOpen());
        REQUIRE_FALSE(attachedDevice->isPlaying());
        REQUIRE(plugin.captures == initialCaptures);
        REQUIRE(engine.getSessionSaveStatus().requestedRevision == initialRevision);

        manager.closeAudioDevice();
        REQUIRE(dispatchUntil(5s, [&] { return engine.getSessionSaveStatus().savedRevision > initialRevision; }));
        REQUIRE(plugin.captures == initialCaptures + 1);

        // Read the primary before an explicit flush or destruction can capture the edit.
        lightHostModern::DiskSessionStorage storage(settings.getFile());
        const auto primary = storage.read(lightHostModern::SessionStorage::Slot::primary);
        String error;
        const auto document = lightHostModern::SessionCodec::decode(primary.bytes, error);
        REQUIRE(document);
        REQUIRE(document->instances.records.size() == 1);
        MemoryBlock state;
        REQUIRE(lightHostModern::decodePluginState(document->instances.records.front().lastValidState, state));
        REQUIRE(state.getSize() == sizeof(int));
        int saved = 0;
        std::memcpy(&saved, state.getData(), sizeof(saved));
        REQUIRE(saved == latestGain);
    }

    AudioEngine reloaded(false, true);
    auto& format = installFormat(reloaded);
    reloaded.loadActivePlugins();
    REQUIRE(format.instance != nullptr);
    REQUIRE(format.instance->getGain() == latestGain);
}

TEST_CASE("an unsolicited driver restart republishes Chain routing for a changed input mask",
    "[plugin-autosave][unit]")
{
    ScopedTestProfile profile("lhm-mask-restart-");
    profile.settings().setValue("operatingMode", "chain");

    PlaybackProbe probe;
    const auto ownedEngine = std::make_unique<AudioEngine>(false, true);
    auto& engine = *ownedEngine;
    REQUIRE(engine.isChainMode());

    auto& manager = engine.getDeviceManager();
    manager.addAudioDeviceType(std::make_unique<TestDeviceType>(probe));
    manager.setCurrentAudioDeviceType("AutosaveTest", false);
    auto setup = manager.getAudioDeviceSetup();
    setup.inputDeviceName = setup.outputDeviceName = "Signal";
    setup.useDefaultInputChannels = setup.useDefaultOutputChannels = false;
    setup.inputChannels = setup.outputChannels = BigInteger(1);
    REQUIRE(manager.setAudioDeviceSetup(setup, false).isEmpty());
    auto* device = dynamic_cast<TestDevice*>(manager.getCurrentAudioDevice());
    REQUIRE(device != nullptr);
    REQUIRE(device->isPlaying());

    const auto state = engine.getOperatingState();
    lightHostModern::RoutingGraph graph;
    String parseError;
    REQUIRE(lightHostModern::RoutingGraph::parse(state["graph"], graph, parseError));
    graph.edges = {{"stereo-to-mono", "audio-in", "audio-out", 0, 0, 2, 1}};
    DynamicObject::Ptr request = new DynamicObject();
    request->setProperty("action", "graph");
    request->setProperty("profileId", state["activeProfile"]);
    request->setProperty("generation", state["generation"]);
    request->setProperty("revision", String(engine.getChainVersion()));
    request->setProperty("graph", graph.json());
    const auto error = engine.handleOperatingCommand(var(request.get()));
    INFO(error);
    REQUIRE(error.isEmpty());
    REQUIRE(dispatchUntil(2s, [&] { return probe.audibleBlocks >= 8; }));

    const auto beforeRestart = engine.getChainVersion();
    REQUIRE(device->restartWithInputMask(BigInteger(2)) == 0.0f);
    REQUIRE(engine.getChainVersion() == beforeRestart);
    const auto audibleBeforeDispatch = probe.audibleBlocks.load();
    REQUIRE(dispatchUntil(2s, [&] {
        return engine.getChainVersion() > beforeRestart && probe.audibleBlocks >= audibleBeforeDispatch + 8;
    }));
    manager.closeAudioDevice();
}

static void verifyCaptureFailurePreservesSession(SlowStatePlugin::CaptureMode mode)
{
    ScopedTestProfile profile("lhm-flush-");
    auto& settings = profile.settings();

    constexpr int durableGain = 2, newestGain = 4;
    String id, durableState;
    {
        auto engine = std::make_unique<AudioEngine>(false, true);
        auto& format = installFormat(*engine);
        engine->getKnownPluginList().addType(fixtureDescription());
        REQUIRE(engine->addKnownPluginByIndex(0));
        REQUIRE(format.instance != nullptr);
        format.instance->editGain(durableGain);
        REQUIRE(static_cast<bool>(engine->flushSession()));
        id = engine->getPluginInstances().front().id;
        durableState = engine->getPluginInstances().front().lastValidState;
        REQUIRE(durableState.isNotEmpty());

        format.instance->editGain(newestGain);
        format.instance->captureMode = mode;
        REQUIRE(engine->renamePlugin(0, "Preserved chain edit"));
        const auto failed = engine->flushSession();
        REQUIRE_FALSE(static_cast<bool>(failed));
        REQUIRE(failed.captureFailed);
        REQUIRE(engine->getStateCaptureFailures().contains(id));
        REQUIRE(engine->getSessionSaveStatus().error.isEmpty());

        lightHostModern::DiskSessionStorage storage(settings.getFile());
        const auto primary = storage.read(lightHostModern::SessionStorage::Slot::primary);
        String error;
        const auto document = lightHostModern::SessionCodec::decode(primary.bytes, error);
        REQUIRE(document);
        REQUIRE(document->instances.records.size() == 1);
        REQUIRE(document->instances.records.front().lastValidState == durableState);
        REQUIRE(document->instances.records.front().customName == "Preserved chain edit");
    }

    auto restored = std::make_unique<AudioEngine>(false, true);
    auto& format = installFormat(*restored);
    restored->loadActivePlugins();
    REQUIRE(format.instance != nullptr);
    REQUIRE(format.instance->getGain() == durableGain);
    format.instance->editGain(newestGain);
    REQUIRE(static_cast<bool>(restored->flushSession()));
    REQUIRE(restored->getStateCaptureFailures().isEmpty());
    REQUIRE(restored->getPluginInstances().front().lastValidState != durableState);
}

TEST_CASE("a throwing state capture fails flush and preserves the recoverable session", "[plugin-autosave][unit]")
{
    verifyCaptureFailurePreservesSession(SlowStatePlugin::CaptureMode::throws);
}

TEST_CASE("an oversized state capture fails flush and preserves the recoverable session", "[plugin-autosave][unit]")
{
    verifyCaptureFailurePreservesSession(SlowStatePlugin::CaptureMode::oversized);
}

TEST_CASE("a dirty notification during in-process capture makes flush incomplete until a retry persists the latest state",
    "[plugin-autosave][unit]")
{
    ScopedTestProfile profile("lhm-dirty-flush-");
    auto& settings = profile.settings();

    constexpr int durableGain = 2, newestGain = 4;
    const auto readPrimaryGain = [&] {
        lightHostModern::DiskSessionStorage storage(settings.getFile());
        const auto primary = storage.read(lightHostModern::SessionStorage::Slot::primary);
        String error;
        const auto document = lightHostModern::SessionCodec::decode(primary.bytes, error);
        REQUIRE(document);
        REQUIRE(document->instances.records.size() == 1);
        MemoryBlock state;
        REQUIRE(lightHostModern::decodePluginState(document->instances.records.front().lastValidState, state));
        REQUIRE(state.getSize() == sizeof(int));
        int saved = 0;
        std::memcpy(&saved, state.getData(), sizeof(saved));
        return saved;
    };

    {
        auto engine = std::make_unique<AudioEngine>(false, true);
        auto& format = installFormat(*engine);
        engine->getKnownPluginList().addType(fixtureDescription());
        REQUIRE(engine->addKnownPluginByIndex(0));
        REQUIRE(format.instance != nullptr);
        format.instance->editGain(durableGain);
        REQUIRE(static_cast<bool>(engine->flushSession()));

        format.instance->staleCaptureGain = durableGain;
        format.instance->dirtyTargetGain = newestGain;
        format.instance->captureMode = SlowStatePlugin::CaptureMode::dirtyDuringCapture;

        const auto firstFlush = engine->flushSession();
        REQUIRE_FALSE(static_cast<bool>(firstFlush));
        REQUIRE(firstFlush.captureFailed);
        REQUIRE(engine->getStateCaptureFailures().isEmpty());
        REQUIRE(engine->getSessionSaveStatus().error.isEmpty());
        REQUIRE(readPrimaryGain() == durableGain);

        format.instance->captureMode = SlowStatePlugin::CaptureMode::normal;
        const auto secondFlush = engine->flushSession();
        REQUIRE(static_cast<bool>(secondFlush));
        REQUIRE(readPrimaryGain() == newestGain);
    }

    auto restored = std::make_unique<AudioEngine>(false, true);
    auto& format = installFormat(*restored);
    restored->loadActivePlugins();
    REQUIRE(format.instance != nullptr);
    REQUIRE(format.instance->getGain() == newestGain);
}

TEST_CASE("Profile switching sees an in-process edit before the watchdog runs", "[plugin-autosave][unit]")
{
    ScopedTestProfile profile("lhm-immediate-profile-edit-");
    auto engine = std::make_unique<AudioEngine>(false, true);
    auto& format = installFormat(*engine);
    engine->getKnownPluginList().addType(fixtureDescription());
    REQUIRE(engine->addKnownPluginByIndex(0));
    REQUIRE(format.instance != nullptr);
    REQUIRE(operate(*engine, "create", {}, "Audio profile").isEmpty());
    const auto profileId = engine->getOperatingState()["activeProfile"].toString();
    const auto defaultId = lightHostModern::OperatingProfiles::defaultId("list");
    REQUIRE_FALSE(static_cast<bool>(engine->getOperatingState()["dirty"]));

    format.instance->editGain(4);
    REQUIRE(static_cast<bool>(engine->getOperatingState()["dirty"]));
    REQUIRE(operate(*engine, "activate", defaultId).contains("Save or discard"));
    REQUIRE(engine->getOperatingState()["activeProfile"].toString() == profileId);
    REQUIRE(format.instance->getGain() == 4);

    REQUIRE(operate(*engine, "activate", defaultId, {}, true).isEmpty());
    REQUIRE(operate(*engine, "activate", profileId).isEmpty());
    REQUIRE(format.instance != nullptr);
    REQUIRE(format.instance->getGain() == 1);
    REQUIRE_FALSE(static_cast<bool>(engine->getOperatingState()["dirty"]));
}

TEST_CASE("Operations that copy live plugin state reject a capture interrupted by an edit", "[plugin-autosave][unit]")
{
    ScopedTestProfile profile("lhm-interrupted-profile-capture-");
    auto engine = std::make_unique<AudioEngine>(false, true);
    auto& format = installFormat(*engine);
    engine->getKnownPluginList().addType(fixtureDescription());
    REQUIRE(engine->addKnownPluginByIndex(0));
    REQUIRE(format.instance != nullptr);
    REQUIRE(operate(*engine, "create", {}, "Original").isEmpty());
    const auto before = engine->getOperatingState();
    const auto profileId = before["activeProfile"].toString();
    const auto profilesBefore = JSON::toString(before["profiles"], true);

    format.instance->staleCaptureGain = 2;
    format.instance->dirtyTargetGain = 4;
    format.instance->captureMode = SlowStatePlugin::CaptureMode::dirtyDuringCapture;

    for (const auto* action : {"save", "overwrite", "create"}) {
        CAPTURE(action);
        const auto error = operate(*engine, action, profileId, "Replacement");
        REQUIRE(error.contains("latest plugin settings"));
        const auto state = engine->getOperatingState();
        REQUIRE(state["activeProfile"].toString() == profileId);
        REQUIRE(JSON::toString(state["profiles"], true) == profilesBefore);
        REQUIRE(static_cast<bool>(state["dirty"]));
    }

    PluginInstanceId duplicateId;
    REQUIRE(engine->duplicatePlugin(0, duplicateId).contains("latest plugin settings"));
    REQUIRE(duplicateId.isEmpty());
    REQUIRE(engine->getPluginInstances().size() == 1);

    var request(new DynamicObject());
    const auto current = engine->getOperatingState();
    request.getDynamicObject()->setProperty("action", "isolation");
    request.getDynamicObject()->setProperty("id", engine->getPluginInstances().front().id);
    request.getDynamicObject()->setProperty("enabled", true);
    request.getDynamicObject()->setProperty("profileId", profileId);
    request.getDynamicObject()->setProperty("generation", current["generation"]);
    REQUIRE(engine->handleOperatingCommand(request).contains("current plugin settings"));
    REQUIRE_FALSE(engine->getPluginInstances().front().isolated);

    format.instance->captureMode = SlowStatePlugin::CaptureMode::normal;
    REQUIRE(operate(*engine, "save", profileId, "Original").isEmpty());
    REQUIRE_FALSE(static_cast<bool>(engine->getOperatingState()["dirty"]));
    REQUIRE(operate(*engine, "activate", profileId).isEmpty());
    REQUIRE(format.instance != nullptr);
    REQUIRE(format.instance->getGain() == 4);
}
