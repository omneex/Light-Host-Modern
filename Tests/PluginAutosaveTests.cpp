#include "AudioEngine.h"
#include "ScenarioRunner.h"
#include <Windows.h>
#include <chrono>
#include <cstring>
#include <thread>

using namespace std::chrono_literals;
using scenarios::require;

namespace
{
ApplicationProperties* properties = nullptr;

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
        std::array<float, 64> input, output {};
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

void verifyDeferredAutosave()
{
    const auto directory = File::getSpecialLocation(File::tempDirectory).getChildFile("lhm-autosave-" + Uuid().toString());
    struct Cleanup { File directory; ~Cleanup() { directory.deleteRecursively(); } } cleanup{directory};
    require(directory.createDirectory().wasOk(), "Could not create the isolated test directory");
    ApplicationProperties isolatedProperties;
    properties = &isolatedProperties;
    PropertiesFile::Options options;
    options.applicationName = "LightHostModern";
    options.filenameSuffix = ".settings";
    options.folderName = directory.getFullPathName();
    isolatedProperties.setStorageParameters(options);
    auto& settings = *isolatedProperties.getUserSettings();
    settings.setValue("audioSelectionSuspended", true);

    constexpr int latestGain = 4;
    PlaybackProbe probe;
    {
        AudioEngine engine(false, true);
        auto& format = installFormat(engine);
        engine.getKnownPluginList().addType(fixtureDescription());
        require(engine.addKnownPluginByIndex(0) && format.instance, "Could not load the slow in-process fixture");
        auto& plugin = *format.instance;
        if (!engine.flushSession())
            throw std::runtime_error(("Could not save the baseline state: " + engine.getSessionSaveStatus().error).toStdString());
        const auto initialRevision = engine.getSessionSaveStatus().savedRevision;
        const int initialCaptures = plugin.captures;

        auto& manager = engine.getDeviceManager();
        manager.addAudioDeviceType(std::make_unique<TestDeviceType>(probe));
        manager.setCurrentAudioDeviceType("AutosaveTest", false);
        auto setup = manager.getAudioDeviceSetup();
        setup.inputDeviceName = setup.outputDeviceName = "Signal";
        setup.useDefaultInputChannels = setup.useDefaultOutputChannels = false;
        setup.inputChannels = setup.outputChannels = BigInteger(1);
        require(manager.setAudioDeviceSetup(setup, false).isEmpty(), "Could not start simulated playback");
        require(dispatchUntil(2s, [&] { return probe.audibleBlocks >= 8; }), "Playback did not reach the synthetic output");
        probe.monitoring = true;
        const auto playbackRevision = engine.getChainVersion();

        for (const int value : {2, 3})
        {
            const auto before = probe.audibleBlocks.load();
            plugin.editGain(value);
            dispatchUntil(1800ms, [] { return false; });
            require(probe.audibleBlocks > before, "Callbacks did not continue through the autosave deadline");
            require(probe.silentBlocks == 0, "Automatic state capture silenced playback");
            require(plugin.captures == initialCaptures, "Automatic state capture ran while playback was active");
            require(engine.getSessionSaveStatus().requestedRevision == initialRevision, "Deferral queued a redundant disk save");
            require(engine.getChainVersion() == playbackRevision, "Deferral changed the chain revision");
        }

        auto* const attachedDevice = manager.getCurrentAudioDevice();
        require(attachedDevice != nullptr, "The synthetic device was detached before stopping it");
        attachedDevice->stop();
        plugin.editGain(latestGain);
        dispatchUntil(1800ms, [] { return false; });
        require(manager.getCurrentAudioDevice() == attachedDevice && attachedDevice->isOpen() && !attachedDevice->isPlaying(),
            "The synthetic device did not stay attached and stopped through the autosave deadline");
        require(plugin.captures == initialCaptures, "Automatic state capture ran during a transient device stop");
        require(engine.getSessionSaveStatus().requestedRevision == initialRevision, "A transient device stop queued a disk save");

        manager.closeAudioDevice();
        require(dispatchUntil(5s, [&] { return engine.getSessionSaveStatus().savedRevision > initialRevision; }),
            "Deferred plugin state was not written after the device closed");
        require(plugin.captures == initialCaptures + 1, "Deferred edits did not coalesce into one capture");

        // Read the primary before an explicit flush or destruction can capture the edit.
        lightHostModern::DiskSessionStorage storage(settings.getFile());
        const auto primary = storage.read(lightHostModern::SessionStorage::Slot::primary);
        String error;
        const auto document = lightHostModern::SessionCodec::decode(primary.bytes, error);
        require(document && document->instances.records.size() == 1, "Could not decode the autosaved session");
        MemoryBlock state;
        require(lightHostModern::decodePluginState(document->instances.records.front().lastValidState, state)
            && state.getSize() == sizeof(int), "Could not decode the autosaved plugin state");
        int saved = 0;
        std::memcpy(&saved, state.getData(), sizeof(saved));
        require(saved == latestGain, "The autosave did not preserve the edit made during the transient stop");
    }

    AudioEngine reloaded(false, true);
    auto& format = installFormat(reloaded);
    reloaded.loadActivePlugins();
    require(format.instance && format.instance->getGain() == latestGain, "The latest edit did not survive session reload");
}

void verifyDriverRestartRemapsChain()
{
    const auto directory = File::getSpecialLocation(File::tempDirectory).getChildFile("lhm-mask-restart-" + Uuid().toString());
    struct Cleanup { File directory; ~Cleanup() { directory.deleteRecursively(); } } cleanup{directory};
    require(directory.createDirectory().wasOk(), "Could not create the isolated restart test directory");
    ApplicationProperties isolatedProperties;
    properties = &isolatedProperties;
    PropertiesFile::Options options;
    options.applicationName = "LightHostModern";
    options.filenameSuffix = ".settings";
    options.folderName = directory.getFullPathName();
    isolatedProperties.setStorageParameters(options);
    auto& settings = *isolatedProperties.getUserSettings();
    settings.setValue("audioSelectionSuspended", true);
    settings.setValue("operatingMode", "chain");

    PlaybackProbe probe;
    const auto ownedEngine = std::make_unique<AudioEngine>(false, true);
    auto& engine = *ownedEngine;
    require(engine.isChainMode(), "The restart test did not open in Chain mode");
    auto& manager = engine.getDeviceManager();
    manager.addAudioDeviceType(std::make_unique<TestDeviceType>(probe));
    manager.setCurrentAudioDeviceType("AutosaveTest", false);
    auto setup = manager.getAudioDeviceSetup();
    setup.inputDeviceName = setup.outputDeviceName = "Signal";
    setup.useDefaultInputChannels = setup.useDefaultOutputChannels = false;
    setup.inputChannels = setup.outputChannels = BigInteger(1);
    require(manager.setAudioDeviceSetup(setup, false).isEmpty(), "Could not start the restart test device");
    auto* device = dynamic_cast<TestDevice*>(manager.getCurrentAudioDevice());
    require(device && device->isPlaying(), "The restart test device did not start");

    const auto state = engine.getOperatingState();
    lightHostModern::RoutingGraph graph;
    String parseError;
    require(lightHostModern::RoutingGraph::parse(state["graph"], graph, parseError), "Could not read the restart test graph");
    graph.edges = {{"stereo-to-mono", "audio-in", "audio-out", 0, 0, 2, 1}};
    DynamicObject::Ptr request = new DynamicObject();
    request->setProperty("action", "graph");
    request->setProperty("profileId", state["activeProfile"]);
    request->setProperty("generation", state["generation"]);
    request->setProperty("revision", String(engine.getChainVersion()));
    request->setProperty("graph", graph.json());
    const auto error = engine.handleOperatingCommand(var(request.get()));
    if (error.isNotEmpty())
        throw std::runtime_error(("Could not connect both physical inputs: " + error).toStdString());
    require(dispatchUntil(2s, [&] { return probe.audibleBlocks >= 8; }), "Initial physical input did not reach the output");

    const auto beforeRestart = engine.getChainVersion();
    require(device->restartWithInputMask(BigInteger(2)) == 0.0f, "Driver restart passed signal through the stale input map");
    require(engine.getChainVersion() == beforeRestart, "Routing republished before dispatching the driver's restart notification");
    const auto audibleBeforeDispatch = probe.audibleBlocks.load();
    require(dispatchUntil(2s, [&] {
        return engine.getChainVersion() > beforeRestart && probe.audibleBlocks >= audibleBeforeDispatch + 8;
    }), "Driver restart notification did not publish routing for the new physical input");
    manager.closeAudioDevice();
}

void verifyCaptureFailurePreservesSession(SlowStatePlugin::CaptureMode mode)
{
    const auto directory = File::getSpecialLocation(File::tempDirectory).getChildFile("lhm-flush-" + Uuid().toString());
    struct Cleanup { File directory; ~Cleanup() { directory.deleteRecursively(); } } cleanup{directory};
    require(directory.createDirectory().wasOk(), "Could not create an isolated session directory");
    ApplicationProperties isolatedProperties;
    properties = &isolatedProperties;
    PropertiesFile::Options options;
    options.applicationName = "LightHostModern";
    options.filenameSuffix = ".settings";
    options.folderName = directory.getFullPathName();
    isolatedProperties.setStorageParameters(options);
    auto& settings = *isolatedProperties.getUserSettings();
    settings.setValue("audioSelectionSuspended", true);

    constexpr int durableGain = 2, newestGain = 4;
    String id, durableState;
    {
        auto engine = std::make_unique<AudioEngine>(false, true);
        auto& format = installFormat(*engine);
        engine->getKnownPluginList().addType(fixtureDescription());
        require(engine->addKnownPluginByIndex(0) && format.instance, "Could not load a plugin to save");
        format.instance->editGain(durableGain);
        require(static_cast<bool>(engine->flushSession()), "Could not flush the initial plugin state");
        id = engine->getPluginInstances().front().id;
        durableState = engine->getPluginInstances().front().lastValidState;
        require(durableState.isNotEmpty(), "Initial flush did not capture plugin state");

        format.instance->editGain(newestGain);
        format.instance->captureMode = mode;
        require(engine->renamePlugin(0, "Preserved chain edit"), "Could not queue a chain change");
        const auto failed = engine->flushSession();
        require(!failed && failed.captureFailed, "Flush did not report the plugin capture failure");
        require(engine->getStateCaptureFailures().contains(id) && engine->getSessionSaveStatus().error.isEmpty(),
            "Capture failure was missing or reported as a storage failure");
        lightHostModern::DiskSessionStorage storage(settings.getFile());
        const auto primary = storage.read(lightHostModern::SessionStorage::Slot::primary);
        String error;
        const auto document = lightHostModern::SessionCodec::decode(primary.bytes, error);
        require(document && document->instances.records.size() == 1
            && document->instances.records.front().lastValidState == durableState
            && document->instances.records.front().customName == "Preserved chain edit",
            "Failed capture did not preserve the last valid state and independent chain changes on disk");
    }

    auto restored = std::make_unique<AudioEngine>(false, true);
    auto& format = installFormat(*restored);
    restored->loadActivePlugins();
    require(format.instance && format.instance->getGain() == durableGain, "The previous valid state did not reload");
    format.instance->editGain(newestGain);
    require(static_cast<bool>(restored->flushSession()) && restored->getStateCaptureFailures().isEmpty()
        && restored->getPluginInstances().front().lastValidState != durableState,
        "A successful capture did not restore normal flushing");
}

void verifyDirtyCaptureDuringFlushRequiresRetry()
{
    const auto directory = File::getSpecialLocation(File::tempDirectory).getChildFile("lhm-dirty-flush-" + Uuid().toString());
    struct Cleanup { File directory; ~Cleanup() { directory.deleteRecursively(); } } cleanup{directory};
    require(directory.createDirectory().wasOk(), "Could not create an isolated dirty-flush directory");
    ApplicationProperties isolatedProperties;
    properties = &isolatedProperties;
    PropertiesFile::Options options;
    options.applicationName = "LightHostModern";
    options.filenameSuffix = ".settings";
    options.folderName = directory.getFullPathName();
    isolatedProperties.setStorageParameters(options);
    auto& settings = *isolatedProperties.getUserSettings();
    settings.setValue("audioSelectionSuspended", true);

    constexpr int durableGain = 2, newestGain = 4;
    const auto readPrimaryGain = [&] {
        lightHostModern::DiskSessionStorage storage(settings.getFile());
        const auto primary = storage.read(lightHostModern::SessionStorage::Slot::primary);
        String error;
        const auto document = lightHostModern::SessionCodec::decode(primary.bytes, error);
        require(document && document->instances.records.size() == 1, "Could not decode the persisted session");
        MemoryBlock state;
        require(lightHostModern::decodePluginState(document->instances.records.front().lastValidState, state)
            && state.getSize() == sizeof(int), "Could not decode the persisted plugin state");
        int saved = 0;
        std::memcpy(&saved, state.getData(), sizeof(saved));
        return saved;
    };

    {
        auto engine = std::make_unique<AudioEngine>(false, true);
        auto& format = installFormat(*engine);
        engine->getKnownPluginList().addType(fixtureDescription());
        require(engine->addKnownPluginByIndex(0) && format.instance, "Could not load the dirty-capture fixture");
        format.instance->editGain(durableGain);
        require(static_cast<bool>(engine->flushSession()), "Could not flush the initial plugin state");

        format.instance->staleCaptureGain = durableGain;
        format.instance->dirtyTargetGain = newestGain;
        format.instance->captureMode = SlowStatePlugin::CaptureMode::dirtyDuringCapture;

        const auto firstFlush = engine->flushSession();
        require(!firstFlush && firstFlush.captureFailed, "Flush reported success while newer plugin state was pending");
        require(engine->getStateCaptureFailures().isEmpty() && engine->getSessionSaveStatus().error.isEmpty(),
            "Incomplete capture was misclassified as a capture exception or storage failure");
        require(readPrimaryGain() == durableGain, "Incomplete capture did not keep the prior durable session readable");

        format.instance->captureMode = SlowStatePlugin::CaptureMode::normal;
        const auto secondFlush = engine->flushSession();
        require(static_cast<bool>(secondFlush), "Second explicit flush did not succeed after the plugin stabilized");
        require(readPrimaryGain() == newestGain, "Second explicit flush did not persist the latest plugin state");
    }

    auto restored = std::make_unique<AudioEngine>(false, true);
    auto& format = installFormat(*restored);
    restored->loadActivePlugins();
    require(format.instance && format.instance->getGain() == newestGain, "Reopening did not restore the flushed latest state");
}
}

ApplicationProperties& getAppProperties() { return *properties; }
void lightHostModernLog(const String&) {}
void setLightHostModernCrashContext(const String&) {}
void clearLightHostModernCrashContext() {}

int main()
{
    ScopedJuceInitialiser_GUI juce;
    scenarios::Runner tests;
    tests.run("slow automatic plugin capture stays pending while the device is attached and saves the latest edit after close", verifyDeferredAutosave);
    tests.run("an unsolicited driver restart republishes Chain routing for a changed input mask", verifyDriverRestartRemapsChain);
    tests.run("a throwing state capture fails flush and preserves the recoverable session",
        [] { verifyCaptureFailurePreservesSession(SlowStatePlugin::CaptureMode::throws); });
    tests.run("an oversized state capture fails flush and preserves the recoverable session",
        [] { verifyCaptureFailurePreservesSession(SlowStatePlugin::CaptureMode::oversized); });
    tests.run("a dirty notification during in-process capture makes flush incomplete until a retry persists the latest state",
        verifyDirtyCaptureDuringFlushRequiresRetry);
    return tests.result();
}
