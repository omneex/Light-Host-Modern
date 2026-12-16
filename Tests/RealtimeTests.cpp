#include "RealtimeHostProcessor.h"
#include "HostAudioPlayer.h"
#include "RoutingRuntime.h"
#include "Harness/JuceTestInit.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>

LIGHTHOST_REGISTER_JUCE_GUI_LISTENER();

static std::atomic<int> delayRejectionLogs{0};
void lightHostModernLog(const String& message)
{
    if (message.contains("latency") && message.contains("64 MiB"))
        ++delayRejectionLogs;
}
void setLightHostModernCrashContext(const String&) {}
bool installRealtimeAllocationAudit();

namespace
{
struct ScopedHostAllocationCheck
{
    std::uint64_t allocsBefore = 0;
    std::uint64_t freesBefore = 0;

    ScopedHostAllocationCheck()
    {
        REQUIRE(installRealtimeAllocationAudit());
        allocsBefore = lightHostModern::realtimeAudit::hostAllocations.load();
        freesBefore = lightHostModern::realtimeAudit::hostFrees.load();
    }

    void verifyZero() const
    {
        REQUIRE(lightHostModern::realtimeAudit::hostAllocations.load() == allocsBefore);
        REQUIRE(lightHostModern::realtimeAudit::hostFrees.load() == freesBefore);
    }
};

struct ScopedDiagnosticsRestore
{
    RealtimeHostProcessor& host;
    explicit ScopedDiagnosticsRestore(RealtimeHostProcessor& hostIn) noexcept : host(hostIn) {}
    ~ScopedDiagnosticsRestore() { host.setDiagnosticsEnabled(true); }
};

class GainPlugin : public AudioPluginInstance
{
public:
    explicit GainPlugin(int channels)
        : AudioPluginInstance(BusesProperties().withInput("In", AudioChannelSet::discreteChannels(channels), true)
                                               .withOutput("Out", AudioChannelSet::discreteChannels(channels), true)) {}
    explicit GainPlugin(const BusesProperties& buses) : AudioPluginInstance(buses) {}
    int samples = 0;
    int largestBlock = 0;
    std::atomic<bool> hold{false}, entered{false};
    std::atomic<int> preparations{0};
    bool failPreparation = false, failProcessing = false, invalidOutput = false;
    void fillInPluginDescription(PluginDescription&) const override {}
    const String getName() const override { return "Simulated gain"; }
    void prepareToPlay(double, int) override
    {
        preparations.fetch_add(1);
        if (failPreparation) throw std::runtime_error("Simulated prepare failure");
    }
    void releaseResources() override {}
    void processBlock(AudioBuffer<float>& buffer, MidiBuffer&) override
    {
        entered.store(true);
        while (hold.load()) std::this_thread::yield();
        samples += buffer.getNumSamples();
        largestBlock = jmax(largestBlock, buffer.getNumSamples());
        if (failProcessing)
        {
            buffer.applyGain(0, 0, buffer.getNumSamples() / 2, 2.0f);
            throw std::runtime_error("Simulated processing failure");
        }
        buffer.applyGain(2.0f);
        if (invalidOutput) buffer.setSample(0, 0, std::numeric_limits<float>::quiet_NaN());
    }
    bool isBusesLayoutSupported(const BusesLayout&) const override { return true; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return true; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}
    bool hasEditor() const override { return false; }
    AudioProcessorEditor* createEditor() override { return nullptr; }
    void getStateInformation(MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
};

class AsymmetricPlugin final : public GainPlugin
{
public:
    AsymmetricPlugin() : GainPlugin(BusesProperties().withInput("Main", AudioChannelSet::stereo(), true)
        .withInput("Sidechain", AudioChannelSet::mono(), true).withInput("Disabled", AudioChannelSet::stereo(), false)
        .withOutput("Main", AudioChannelSet::mono(), true).withOutput("Auxiliary", AudioChannelSet::stereo(), true)) {}

    std::atomic<bool> layoutFlattened{false};
    std::atomic<bool> sidechainLeak{false};

    void processBlock(AudioBuffer<float>& audio, MidiBuffer&) override
    {
        if (audio.getNumChannels() != 3 || getBusCount(true) != 3 || getBus(true, 2)->isEnabled())
            layoutFlattened.store(true, std::memory_order_relaxed);
        if (audio.getMagnitude(2, 0, audio.getNumSamples()) != 0.0f)
            sidechainLeak.store(true, std::memory_order_relaxed);
        for (int i = 0; i < audio.getNumSamples(); ++i)
        {
            audio.setSample(0, i, audio.getSample(0, i) * 2);
            audio.setSample(1, i, 100);
            audio.setSample(2, i, 100);
        }
    }
};

class MidiProducer final : public GainPlugin
{
public:
    MidiProducer() : GainPlugin(2), payload(60000, 0x01)
    {
        payload.front() = 0xf0;
        payload.back() = 0xf7;
    }
    void processBlock(AudioBuffer<float>&, MidiBuffer& midi) override
    {
        lightHostModern::realtimeAudit::Scope simulatedPlugin(lightHostModern::realtimeAudit::Origin::plugin);
        midi.clear();
        for (int i = 0; i < 40; ++i)
            midi.addEvent(payload.data(), static_cast<int>(payload.size()), i);
    }
    std::vector<uint8> payload;
};

class MidiStorageShrinker final : public GainPlugin
{
public:
    MidiStorageShrinker() : GainPlugin(2) {}
    void processBlock(AudioBuffer<float>&, MidiBuffer& midi) override
    {
        lightHostModern::realtimeAudit::Scope simulatedPlugin(lightHostModern::realtimeAudit::Origin::plugin);
        midi.clear();
        midi.data.minimiseStorageOverheads();
    }
};

#include "PluginBusScenarios.h"

class LatencyQueryPlugin final : public GainPlugin
{
public:
    LatencyQueryPlugin() : GainPlugin(2) { setLatencySamples(17); }
    int latencyOnPrepare = -1;
    void prepareToPlay(double rate, int block) override
    {
        GainPlugin::prepareToPlay(rate, block);
        if (latencyOnPrepare >= 0) setLatencySamples(latencyOnPrepare);
        delay.prepare(2, block, getLatencySamples(), rate);
    }
    void processBlock(AudioBuffer<float>& audio, MidiBuffer&) override
    {
        delay.capture(audio);
        for (int channel = 0; channel < 2; ++channel)
            audio.copyFrom(channel, 0, delay.output(), channel, 0, audio.getNumSamples());
    }
private:
    DryDelay delay;
};

void verifyBusQueryLatency()
{
    for (const bool graph : {false, true})
    for (const bool duringPrepare : {false, true})
    {
        CAPTURE(graph, duringPrepare);
        RealtimeHostProcessor host;
        host.setPlayConfigDetails(2, 2, 48000, 64);
        host.prepareToPlay(48000, 64);
        auto snapshot = std::make_shared<ChainSnapshot>();
        auto slot = std::make_shared<PluginSlot>(PluginDescription{}, std::make_unique<LatencyQueryPlugin>());
        slot->instanceId = "latency";
        snapshot->slots.push_back(slot);
        snapshot->graphMode = graph;
        if (graph)
        {
            snapshot->graph = lightHostModern::RoutingGraph::empty(2, 2);
            lightHostModern::RouteNode node;
            node.id = slot->instanceId;
            node.kind = "plugin";
            node.inputs = node.outputs = 2;
            snapshot->graph.nodes.push_back(node);
            snapshot->graph.edges = {
                {"in", "audio-in", "latency", 0, 0, 2, 2},
                {"wet", "latency", "audio-out", 0, 0, 1, 1},
                {"parallel", "audio-in", "audio-out", 1, 1, 1, 1}};
        }
        host.publishSnapshot(snapshot);
        auto* plugin = static_cast<LatencyQueryPlugin*>(slot->processor.get());
        if (duringPrepare) plugin->latencyOnPrepare = 97;
        else plugin->setLatencySamples(97);

        const auto inspect = [&] {
            RealtimeHostProcessor::ScopedSuspension pause(host);
            slot->release();
            const auto inventory = lightHostModern::pluginBuses::inventory(*plugin);
            REQUIRE(inventory.isObject());
            slot->prepare(48000, 64, 2);
            host.refreshLatencies();
        };
        inspect();
        REQUIRE(slot->getLatencySamples() == 97);
        REQUIRE(host.getStats().chainLatencySamples == 97);
        REQUIRE_FALSE(slot->hasPendingLatency());
        REQUIRE(plugin->preparations.load() == 2);

        const auto routing = snapshot->routing;
        inspect();
        REQUIRE(snapshot->routing == routing);

        AudioBuffer<float> audio(2, 64);
        MidiBuffer midi;
        for (const int bypass : {0, 1, 2})
        {
            CAPTURE(bypass);
            slot->bypassed.store(bypass == 1);
            host.setGlobalBypassed(bypass == 2);
            for (int block = 0; block < 12; ++block)
            {
                audio.clear();
                host.processBlock(audio, midi);
            }
            for (int block = 0; block < 3; ++block)
            {
                audio.clear();
                if (block == 0)
                {
                    audio.setSample(0, 0, 1);
                    audio.setSample(1, 0, 1);
                }
                {
                    lightHostModern::realtimeAudit::Scope audit(lightHostModern::realtimeAudit::Origin::host);
                    host.processBlock(audio, midi);
                }
                for (int channel = 0; channel < 2; ++channel)
                for (int sample = 0; sample < 64; ++sample)
                    REQUIRE(std::abs(audio.getSample(channel, sample) - (block * 64 + sample == 97 ? 1.f : 0.f)) < .0001f);
            }
        }
    }
}

class RestoringGainPlugin final : public GainPlugin
{
public:
    explicit RestoringGainPlugin(std::function<void()> callback)
        : GainPlugin(2), duringRestore(std::move(callback)) {}

    void setStateInformation(const void* data, int size) override
    {
        REQUIRE(size == static_cast<int>(sizeof(uint8)));
        duringRestore();
        gain = *static_cast<const uint8*>(data);
    }
    void processBlock(AudioBuffer<float>& audio, MidiBuffer&) override { audio.applyGain(gain); }

private:
    std::function<void()> duringRestore;
    float gain = 1.0f;
};

void verifyStartupRouting()
{
    enum class Route { disconnected, connected, rejected };
    for (const auto route : {Route::disconnected, Route::connected, Route::rejected})
    {
        CAPTURE(static_cast<int>(route));
        auto host = std::make_unique<RealtimeHostProcessor>();
        host->setPlayConfigDetails(2, 2, 48000, 64);
        host->prepareToPlay(48000, 64);
        AudioBuffer<float> audio(2, 64);
        MidiBuffer midi;
        const auto processInput = [&] {
            for (int channel = 0; channel < audio.getNumChannels(); ++channel)
                FloatVectorOperations::fill(audio.getWritePointer(channel), 0.25f, audio.getNumSamples());
            host->processBlock(audio, midi);
        };
        const auto requireSilence = [&](const char* message) {
            INFO(message);
            for (int block = 0; block < 8; ++block)
            {
                processInput();
                REQUIRE(audio.getMagnitude(0, audio.getNumSamples()) == 0.0f);
            }
        };

        auto plugin = std::make_unique<RestoringGainPlugin>([&] {
            // Deliver device callbacks before the simulated restore returns, without a timing race.
            requireSilence("Startup passed input while restoring plugin state");
        });
        const uint8 savedGain = 3;
        plugin->setStateInformation(&savedGain, sizeof(savedGain));

        auto chain = std::make_shared<ChainSnapshot>();
        chain->graphMode = true;
        chain->graph = lightHostModern::RoutingGraph::empty(2, 2);
        auto slot = std::make_shared<PluginSlot>(PluginDescription{}, std::move(plugin));
        slot->instanceId = "gain";
        chain->slots.push_back(slot);
        lightHostModern::RouteNode node;
        node.id = slot->instanceId;
        chain->graph.nodes.push_back(node);
        chain->graph.edges.push_back({"in", "audio-in", "gain", 0, 0, 2, 2});
        if (route != Route::disconnected)
            chain->graph.edges.push_back({"out", "gain", "audio-out", 0, 0, 2, 2});

        if (route == Route::rejected)
        {
            auto invalid = std::make_shared<ChainSnapshot>(*chain);
            invalid->graph.edges.back().to = "missing-output";
            host->setGlobalBypassed(true);
            host->publishSnapshot(invalid);
            REQUIRE(invalid->routingError.isNotEmpty());
            requireSilence("Global bypass passed input after startup routing failed");
            host->setGlobalBypassed(false);
        }

        host->publishSnapshot(chain);
        REQUIRE(chain->routing != nullptr);
        if (route == Route::disconnected)
        {
            requireSilence("Disconnected Chain passed input after restore");
            continue;
        }
        for (int block = 0; block < 8; ++block)
            processInput(); // Allow the resume fade to settle.
        for (int channel = 0; channel < audio.getNumChannels(); ++channel)
            for (int sample = 0; sample < audio.getNumSamples(); ++sample)
                REQUIRE(audio.getSample(channel, sample) == 0.25f * savedGain);

        if (route == Route::connected)
        {
            // If an audible Chain loses its compiled routing, input metering must stay active
            // while output meters advance with silence instead of freezing at the last output level.
            REQUIRE(host->getOutputMeters().aggregate.peak > 0.5f);
            REQUIRE(host->getMeterPeaks().second > 0.5f);
            {
                RealtimeHostProcessor::ScopedSuspension pause(*host);
                chain->graph.edges.back().to = "missing-output";
                host->refreshLatencies(true);
            }
            REQUIRE(chain->routing == nullptr);
            REQUIRE(chain->routingError.isNotEmpty());
            for (int block = 0; block < 64; ++block)
            {
                for (int channel = 0; channel < audio.getNumChannels(); ++channel)
                    FloatVectorOperations::fill(audio.getWritePointer(channel), 0.5f, audio.getNumSamples());
                host->processBlock(audio, midi);
                REQUIRE(audio.getMagnitude(0, audio.getNumSamples()) == 0.0f);
            }
            REQUIRE(std::abs(host->getInputMeters().aggregate.peak - 0.5f) < 0.0001f);
            REQUIRE(std::abs(host->getMeterPeaks().first - 0.5f) < 0.0001f);
            REQUIRE(host->getOutputMeters().aggregate.peak == 0.0f);
            REQUIRE(host->getMeterPeaks().second == 0.0f);
            REQUIRE(host->getStats().outputLevel == 0.0f);
        }
    }
}

void verifyChainFaultContainment(bool throws, bool bypass)
{
    CAPTURE(throws, bypass);
    constexpr int blockSize = 64;
    auto host = std::make_unique<RealtimeHostProcessor>();
    host->setPlayConfigDetails(3, 3, 48000, blockSize);
    host->prepareToPlay(48000, blockSize);

    auto chain = std::make_shared<ChainSnapshot>();
    auto plugin = std::make_unique<GainPlugin>(2);
    auto* processor = plugin.get();
    auto slot = std::make_shared<PluginSlot>(PluginDescription{}, std::move(plugin));
    slot->instanceId = "fault";
    chain->slots.push_back(slot);
    chain->graphMode = true;
    chain->graph = lightHostModern::RoutingGraph::empty(3, 3);
    lightHostModern::RouteNode node;
    node.id = slot->instanceId;
    node.kind = "plugin";
    node.inputs = node.outputs = 2;
    chain->graph.nodes.push_back(node);
    chain->graph.edges = {
        {"wet-in", "audio-in", "fault", 0, 0, 2, 2},
        {"wet-out", "fault", "audio-out", 0, 0, 2, 2},
        {"parallel", "audio-in", "audio-out", 2, 2, 1, 1}};
    host->publishSnapshot(chain);

    AudioBuffer<float> audio(3, blockSize);
    MidiBuffer midi;
    const auto process = [&] {
        for (int channel = 0; channel < 3; ++channel)
            FloatVectorOperations::fill(audio.getWritePointer(channel), 0.125f * (channel + 1), blockSize);
        host->processBlock(audio, midi);
    };
    const auto checkParallelRoute = [&] {
        for (int sample = 0; sample < blockSize; ++sample)
            REQUIRE(audio.getSample(2, sample) == 0.375f);
    };

    for (int block = 0; block < 8; ++block)
        process(); // Let the host's resume fade settle.
    checkParallelRoute();
    REQUIRE(audio.getSample(0, 0) == 0.25f);
    REQUIRE(audio.getSample(1, 0) == 0.5f);

    const auto failures = host->getStats().processFailures;
    const auto processedSamples = processor->samples;
    processor->failProcessing = throws;
    processor->invalidOutput = !throws;
    slot->bypassed.store(bypass);
    process();
    checkParallelRoute();
    for (int channel = 0; channel < 2; ++channel)
        for (int sample = 0; sample < blockSize; ++sample)
            REQUIRE(audio.getSample(channel, sample) == 0.0f);
    REQUIRE(slot->processDisabled.load());
    REQUIRE(slot->processFailed.load());
    REQUIRE(host->getStats().processFailures == failures + 1);

    process();
    checkParallelRoute();
    REQUIRE(processor->samples == processedSamples + blockSize);
    REQUIRE(audio.getMagnitude(0, 0, blockSize) == 0.0f);
    REQUIRE(audio.getMagnitude(1, 0, blockSize) == 0.0f);
    REQUIRE(host->getStats().processFailures == failures + 1);
}

class MaskDevice final : public AudioIODevice
{
public:
    MaskDevice() : AudioIODevice("Signal", "MaskTest") {}
    StringArray getInputChannelNames() override { return {"Input 1", "Input 2"}; }
    StringArray getOutputChannelNames() override { return {"Output 1", "Output 2"}; }
    Array<double> getAvailableSampleRates() override { return {48000.0}; }
    Array<int> getAvailableBufferSizes() override { return {64}; }
    int getDefaultBufferSize() override { return 64; }
    int getCurrentBufferSizeSamples() override { return 64; }
    double getCurrentSampleRate() override { return 48000.0; }
    int getCurrentBitDepth() override { return 32; }
    int getOutputLatencyInSamples() override { return 0; }
    int getInputLatencyInSamples() override { return 0; }
    BigInteger getActiveInputChannels() const override { return BigInteger(1 << input); }
    BigInteger getActiveOutputChannels() const override { return BigInteger(1 << output); }
    bool isOpen() override { return true; }
    bool isPlaying() override { return callback != nullptr; }
    String getLastError() override { return {}; }
    String open(const BigInteger&, const BigInteger&, double, int) override { return {}; }
    void close() override { stop(); }
    void start(AudioIODeviceCallback* receiver) override
    {
        callback = receiver;
        callback->audioDeviceAboutToStart(this);
    }
    void stop() override
    {
        if (auto* receiver = std::exchange(callback, nullptr))
            receiver->audioDeviceStopped();
    }
    std::array<float, 64> render(float signal)
    {
        std::array<float, 64> in, out;
        in.fill(signal);
        out.fill(-1.0f);
        const float* inputs[] = {in.data()};
        float* outputs[] = {out.data()};
        callback->audioDeviceIOCallbackWithContext(inputs, 1, outputs, 1, static_cast<int>(in.size()), {});
        return out;
    }

    int input = 0, output = 0;

private:
    AudioIODeviceCallback* callback = nullptr;
};

void verifyDeviceChannelMaskChange(bool changeInput, bool bypass)
{
    CAPTURE(changeInput, bypass);
    auto host = std::make_unique<RealtimeHostProcessor>();
    HostAudioPlayer player;
    MaskDevice device;
    player.setProcessor(host.get());
    device.start(&player);
    host->setGlobalBypassed(bypass);

    const auto publish = [&](bool valid) {
        auto snapshot = std::make_shared<ChainSnapshot>();
        snapshot->inputChannels = snapshot->outputChannels = 1;
        snapshot->graphMode = true;
        snapshot->physicalChannels = {{device.input}, {device.output}};
        snapshot->graph = lightHostModern::RoutingGraph::empty(2, 2);
        snapshot->graph.edges = {{"wire", "audio-in", valid ? "audio-out" : "missing", device.input, device.output, 1, 1}};
        host->publishSnapshot(snapshot);
        REQUIRE((snapshot->routing != nullptr) == valid);
    };
    const auto expectSignal = [&](float signal, const char* message) {
        INFO(message);
        const auto out = device.render(0.25f);
        REQUIRE(std::all_of(out.begin(), out.end(), [=](float sample) { return sample == signal; }));
    };
    const auto settle = [&] {
        for (int block = 0; block < 12; ++block)
            device.render(0.25f);
    };

    publish(true);
    settle();
    expectSignal(0.25f, "Original channel map did not pass signal");
    device.stop();
    if (changeInput) device.input = 1;
    else device.output = 1;
    device.start(&player);

    for (int block = 0; block < 12; ++block)
        expectSignal(0.0f, changeInput ? "Old graph passed signal after changing the active input"
                                      : "Old graph passed signal after changing the active output");
    publish(false);
    expectSignal(0.0f, "Rejected channel map passed signal");
    publish(true);
    settle();
    expectSignal(0.25f, "Replacement channel map did not pass signal");
    device.stop();
}

void verifyRejectedGlobalDelay(bool duringRefresh)
{
    constexpr int channels = 64, blockSize = 64;
    constexpr double rate = 48000;
    RealtimeHostProcessor host;
    host.setPlayConfigDetails(channels, channels, rate, blockSize);
    host.prepareToPlay(rate, blockSize);

    const auto makeSlot = [](const String& id, int latency) {
        auto plugin = std::make_unique<GainPlugin>(2);
        plugin->setLatencySamples(latency);
        auto slot = std::make_shared<PluginSlot>(PluginDescription{}, std::move(plugin));
        slot->instanceId = id;
        return slot;
    };
    const auto appendSlot = [](ChainSnapshot& snapshot, const std::shared_ptr<PluginSlot>& slot) {
        snapshot.slots.push_back(slot);
        lightHostModern::RouteNode node;
        node.id = slot->instanceId;
        node.kind = "plugin";
        node.inputs = node.outputs = 2;
        snapshot.graph.nodes.push_back(node);
        auto& output = snapshot.graph.edges.back();
        output.to = node.id;
        snapshot.graph.edges.push_back({"out-" + node.id, node.id, "audio-out", 0, 0, 2, 2});
    };
    const auto makeGraph = [channels, &makeSlot, &appendSlot](const String& id, int latency) {
        auto snapshot = std::make_shared<ChainSnapshot>();
        snapshot->graphMode = true;
        snapshot->graph = lightHostModern::RoutingGraph::empty(channels, channels);
        snapshot->graph.edges = {{"in", "audio-in", "audio-out", 0, 0, 2, 2}};
        appendSlot(*snapshot, makeSlot(id, latency));
        return snapshot;
    };

    const auto active = makeGraph("gain", 17);
    const auto second = makeSlot("second", 0);
    if (duringRefresh) appendSlot(*active, second);
    const auto first = active->slots.front();
    host.publishSnapshot(active);
    const auto routing = active->routing;
    REQUIRE(routing != nullptr);
    REQUIRE(host.getLatencySamples() == 17);

    AudioBuffer<float> audio(channels, blockSize);
    MidiBuffer midi;
    const auto verifyAudio = [&](float expected) {
        for (int block = 0; block < 8; ++block)
        {
            audio.clear();
            FloatVectorOperations::fill(audio.getWritePointer(0), .25f, blockSize);
            host.processBlock(audio, midi);
        }
        REQUIRE(std::abs(audio.getSample(0, blockSize - 1) - expected) < .0001f);
    };

    const float wetOutput = duringRefresh ? 1.f : .5f;
    verifyAudio(wetOutput);
    // 300,000 samples fit a stereo plugin delay and exceed the 64 MiB global delay budget at 64 channels.
    constexpr int oversizedLatency = 300000;
    const auto logs = delayRejectionLogs.load();
    if (duringRefresh)
    {
        first->processor->setLatencySamples(oversizedLatency / 2);
        second->processor->setLatencySamples(oversizedLatency / 2);
        host.refreshLatencies();
        host.refreshLatencies();
    }
    else
    {
        const auto candidate = makeGraph("oversized", oversizedLatency);
        appendSlot(*candidate, first);
        REQUIRE_THROWS_AS(host.publishSnapshot(candidate), std::length_error);
    }

    verifyAudio(wetOutput);
    REQUIRE(delayRejectionLogs.load() == logs + 1);
    if (duringRefresh)
    {
        host.refreshLatencies(true);
        REQUIRE(delayRejectionLogs.load() == logs + 2);
    }
    REQUIRE(host.getActiveSnapshot() == active);
    REQUIRE(active->routing == routing);
    REQUIRE(active->totalLatencySamples == 17);
    REQUIRE(first->getLatencySamples() == 17);
    REQUIRE(second->getLatencySamples() == 0);
    REQUIRE(host.getLatencySamples() == 17);

    host.setGlobalBypassed(true);
    verifyAudio(.25f);
    audio.clear();
    host.processBlock(audio, midi);
    audio.clear();
    audio.setSample(0, 0, 1.f);
    host.processBlock(audio, midi);
    for (int sample = 0; sample < blockSize; ++sample)
        REQUIRE(std::abs(audio.getSample(0, sample) - (sample == 17 ? 1.f : 0.f)) < .0001f);

    host.setGlobalBypassed(false);
    if (duringRefresh)
    {
        // Only the first request changes. The second request should now fit.
        first->processor->setLatencySamples(17);
        host.refreshLatencies();
        REQUIRE(first->getLatencySamples() == 17);
        REQUIRE(second->getLatencySamples() == oversizedLatency / 2);
        REQUIRE(host.getLatencySamples() == 17 + oversizedLatency / 2);
        second->processor->setLatencySamples(14);
        host.refreshLatencies();
        REQUIRE(second->getLatencySamples() == 14);
    }
    else
    {
        const auto replacement = makeGraph("replacement", 31);
        host.publishSnapshot(replacement);
        REQUIRE(host.getActiveSnapshot() == replacement);
    }
    REQUIRE(host.getLatencySamples() == 31);
    verifyAudio(wetOutput);

    if (duringRefresh)
    {
        first->processor->setLatencySamples(oversizedLatency / 2);
        second->processor->setLatencySamples(oversizedLatency / 2);
        host.refreshLatencies();
        REQUIRE(host.getLatencySamples() == 31);
        host.setPlayConfigDetails(2, 2, rate, blockSize);
        host.prepareToPlay(rate, blockSize);
        host.refreshLatencies();
        REQUIRE(host.getLatencySamples() == oversizedLatency);
        audio.setSize(2, blockSize);
        verifyAudio(wetOutput);
    }
}
}

TEST_CASE("Release CRT realtime allocation audit installs cleanly", "[realtime][unit]")
{
    REQUIRE(installRealtimeAllocationAudit());
}

TEST_CASE("Global latency budget rejection preserves active graph and recovers on valid retry", "[realtime][unit]")
{
    SECTION("publishSnapshot")
    {
        verifyRejectedGlobalDelay(false);
    }

    SECTION("refreshLatencies")
    {
        verifyRejectedGlobalDelay(true);
    }
}

TEST_CASE("Device channel mask change silences stale routing until replacement compiles", "[realtime][unit]")
{
    for (const bool bypass : {false, true})
        for (const bool changeInput : {true, false})
            verifyDeviceChannelMaskChange(changeInput, bypass);
}

TEST_CASE("Startup routing silences input during restore, rejects invalid graphs, and advances meters on routing loss",
    "[realtime][unit]")
{
    verifyStartupRouting();
}

TEST_CASE("Restoring a muted profile silences the first block and live mute still ramps", "[realtime][unit]")
{
    auto host = std::make_unique<RealtimeHostProcessor>();
    constexpr int samples = 512;
    AudioBuffer<float> audio(2, samples);
    MidiBuffer midi;
    const auto processSignal = [&] {
        for (int channel = 0; channel < audio.getNumChannels(); ++channel)
            FloatVectorOperations::fill(audio.getWritePointer(channel), 0.5f, samples);
        host->processBlock(audio, midi);
    };

    SECTION("startup restore precedes audio preparation")
    {
        host->restoreGlobalControls(true, false);
        host->prepareToPlay(48000, 64);
        host->publishSnapshot(std::make_shared<ChainSnapshot>());
    }
    SECTION("a running callback has already processed unmuted audio")
    {
        host->prepareToPlay(48000, 64);
        host->publishSnapshot(std::make_shared<ChainSnapshot>());
        processSignal();
        REQUIRE(audio.getSample(0, samples - 1) == 0.5f);
        host->restoreGlobalControls(true, false);
    }

    processSignal();
    REQUIRE(audio.getMagnitude(0, samples) == 0.0f);
    REQUIRE(audio.getMagnitude(1, samples) == 0.0f);

    REQUIRE(host->setGlobalMuted(false));
    processSignal();
    REQUIRE(audio.getSample(0, 0) > 0.0f);
    REQUIRE(audio.getSample(0, 0) < 0.5f);
    REQUIRE(audio.getSample(0, samples - 1) == 0.5f);

    REQUIRE(host->setGlobalMuted(true));
    processSignal();
    REQUIRE(audio.getSample(0, 0) > 0.0f);
    REQUIRE(audio.getSample(0, samples - 1) == 0.0f);
}

TEST_CASE("Bus inventory queries reconcile latency without repreparing or misaligning bypass impulses", "[realtime][unit]")
{
    verifyBusQueryLatency();
}

TEST_CASE("Chain fault containment isolates throwing and NaN-producing plugins without interrupting parallel routes",
    "[realtime][unit]")
{
    for (bool throws : {true, false})
        for (bool bypass : {false, true})
            verifyChainFaultContainment(throws, bypass);
}

TEST_CASE("DryDelay rejects invalid latencies without allocating and reuses history on latency reduction", "[realtime][unit]")
{
    // Malicious latency and invalid samples must never reach buffers or the device.
    for (int latency : {-1, std::numeric_limits<int>::max(), 480001})
    {
        CAPTURE(latency);
        DryDelay dry;
        REQUIRE_THROWS_AS(dry.prepare(2, 64, latency, 48000), std::exception);
        REQUIRE(dry.allocatedSamples() == 0);
    }

    DryDelay history;
    history.prepare(2, 64, 17, 48000);
    AudioBuffer<float> constant(2, 64);
    for (int ch = 0; ch < 2; ++ch)
        FloatVectorOperations::fill(constant.getWritePointer(ch), 0.25f, 64);
    for (int i = 0; i < 6; ++i)
        history.capture(constant);
    REQUIRE(history.prepare(2, 64, 9, 48000));
    for (int i = 0; i < 6; ++i)
    {
        history.capture(constant);
        for (int sample = 0; sample < 64; ++sample)
            REQUIRE(std::abs(history.output().getSample(0, sample) - 0.25f) < 0.00001f);
    }
    REQUIRE(history.allocatedSamples() < 2000);
}

TEST_CASE("Invalid plugin output samples are contained and diagnosed in List and Chain modes", "[realtime][unit]")
{
    for (bool graphMode : {false, true})
    {
        CAPTURE(graphMode);
        auto host = std::make_unique<RealtimeHostProcessor>();
        host->setPlayConfigDetails(2, 2, 48000, 64);
        host->prepareToPlay(48000, 64);

        auto chain = std::make_shared<ChainSnapshot>();
        auto plugin = std::make_unique<GainPlugin>(2);
        plugin->invalidOutput = true;
        auto slot = std::make_shared<PluginSlot>(PluginDescription{}, std::move(plugin));
        slot->instanceId = "invalid";
        slot->bypassed.store(true);
        chain->slots.push_back(slot);
        chain->graphMode = graphMode;
        if (graphMode)
        {
            chain->graph = lightHostModern::RoutingGraph::empty(2, 2);
            lightHostModern::RouteNode node;
            node.id = "invalid";
            node.kind = "plugin";
            node.inputs = node.outputs = 2;
            chain->graph.nodes.push_back(node);
            chain->graph.edges = {
                {"first", "audio-in", "invalid", 0, 0, 2, 2},
                {"last", "invalid", "audio-out", 0, 0, 2, 2}};
        }

        host->publishSnapshot(chain);
        AudioBuffer<float> audio(2, 64);
        MidiBuffer midi;
        for (int block = 0; block < 10; ++block)
        {
            for (int c = 0; c < 2; ++c)
                FloatVectorOperations::fill(audio.getWritePointer(c), .25f, 64);
            host->processBlock(audio, midi);
            for (int c = 0; c < 2; ++c)
                for (int n = 0; n < 64; ++n)
                    REQUIRE(std::isfinite(audio.getSample(c, n)));
        }
        REQUIRE(slot->processFailed.load());
        REQUIRE(host->getStats().processFailures > 0);
    }
}

TEST_CASE("Mixer-only graphs omit MIDI buffers and dynamic multi-pair mixers sum accurately without host allocations",
    "[realtime][unit]")
{
    ScopedHostAllocationCheck audit;

    {
        ChainSnapshot snapshot;
        snapshot.sampleRate = 48000;
        snapshot.blockSize = 64;
        snapshot.graph = lightHostModern::RoutingGraph::empty(2, 2);
        for (int n = 0; n < 126; ++n)
        {
            lightHostModern::RouteNode node;
            node.id = "mix" + String(n);
            node.kind = "mixer";
            node.inputs = node.outputs = 2;
            node.gains = {1};
            node.muted = {false};
            snapshot.graph.nodes.push_back(node);
        }
        const auto runtime = RoutingRuntime::compile(snapshot);
        size_t midiBytes = 0;
        for (const auto& node : runtime->nodes)
            midiBytes += node->midi.data.getAllocatedCapacity();
        REQUIRE(midiBytes == 0);
    }

    // Variable mixer inputs sum once; every output pair receives that stereo mix.
    for (int pairs : {1, 5, 128})
    {
        CAPTURE(pairs);
        ChainSnapshot snapshot;
        snapshot.sampleRate = 48000;
        snapshot.blockSize = 64;
        snapshot.graph = lightHostModern::RoutingGraph::empty(2, 4);
        lightHostModern::RouteNode mix;
        mix.id = "mix";
        mix.kind = "mixer";
        mix.inputs = pairs * 2;
        mix.outputs = 4;
        mix.gains.assign(pairs, .5f);
        mix.muted.assign(pairs, false);
        snapshot.graph.nodes.push_back(mix);
        for (int i = 0; i < pairs; ++i)
            snapshot.graph.edges.push_back({"in" + String(i), "audio-in", "mix", 0, i * 2, 2, 2});
        snapshot.graph.edges.push_back({"out0", "mix", "audio-out", 0, 0, 2, 2});
        snapshot.graph.edges.push_back({"out1", "mix", "audio-out", 2, 2, 2, 2});

        auto routing = RoutingRuntime::compile(snapshot);
        AudioBuffer<float> audio(4, 64);
        audio.clear();
        FloatVectorOperations::fill(audio.getWritePointer(0), .1f, 64);
        FloatVectorOperations::fill(audio.getWritePointer(1), .2f, 64);
        std::atomic<uint64> failures{0};
        {
            lightHostModern::realtimeAudit::Scope scope(lightHostModern::realtimeAudit::Origin::host);
            routing->process(audio, 2, 4, failures);
        }
        for (int c = 0; c < 4; ++c)
            for (int sample = 0; sample < 64; ++sample)
                REQUIRE(std::abs(audio.getSample(c, sample) - pairs * (c % 2 ? .1f : .05f)) < .0001f);
    }

    audit.verifyZero();
}

TEST_CASE("Input mono sums cleanly with smooth toggling, dry preservation, and phase cancellation", "[realtime][unit]")
{
    ScopedHostAllocationCheck audit;

    // Regression tests for the reviewed mono PR: unity sum, smooth toggle,
    // real stereo, mono plugin routing and dry paths use the same matrix.
    for (int pluginChannels : {0, 1, 2})
    {
        CAPTURE(pluginChannels);
        auto mono = std::make_unique<RealtimeHostProcessor>();
        mono->setPlayConfigDetails(2, 2, 48000, 64);
        mono->prepareToPlay(48000, 64);
        auto chain = std::make_shared<ChainSnapshot>();
        if (pluginChannels)
            chain->slots.push_back(std::make_shared<PluginSlot>(PluginDescription{}, std::make_unique<GainPlugin>(pluginChannels)));
        mono->publishSnapshot(chain);
        AudioBuffer<float> audio(2, 64);
        MidiBuffer midi;
        mono->prepareMidiBuffer(midi);
        const auto fill = [&](float l, float r) {
            for (int i = 0; i < 64; ++i)
            {
                audio.setSample(0, i, l);
                audio.setSample(1, i, r);
            }
        };

        for (int i = 0; i < 10; ++i)
        {
            fill(.25f, .5f);
            mono->processBlock(audio, midi);
        }
        const auto previous = audio.getSample(0, 63);
        mono->setMonoInputs(true);
        fill(.25f, .5f);
        mono->processBlock(audio, midi);
        REQUIRE(std::abs(audio.getSample(0, 0) - previous) < .01f);

        for (int i = 0; i < 10; ++i)
        {
            fill(.25f, .5f);
            mono->processBlock(audio, midi);
        }
        const auto expected = pluginChannels ? 1.5f : .75f;
        REQUIRE(std::abs(audio.getSample(0, 63) - expected) < .0001f);
        REQUIRE(std::abs(audio.getSample(1, 63) - expected) < .0001f);

        mono->setGlobalBypassed(true);
        for (int i = 0; i < 10; ++i)
        {
            fill(.25f, .5f);
            mono->processBlock(audio, midi);
        }
        REQUIRE(std::abs(audio.getSample(0, 63) - .75f) < .0001f);
        REQUIRE(std::abs(audio.getSample(1, 63) - .75f) < .0001f);

        mono->setGlobalBypassed(false);
        mono->setMonoInputs(false);
        for (int i = 0; i < 10; ++i)
        {
            fill(.25f, .5f);
            mono->processBlock(audio, midi);
        }
        REQUIRE(std::abs(audio.getSample(0, 63) - (pluginChannels ? .5f : .25f)) < .0001f);
        if (pluginChannels != 1)
            REQUIRE(std::abs(audio.getSample(1, 63) - (pluginChannels ? 1.f : .5f)) < .0001f);

        mono->setMonoInputs(true);
        for (int i = 0; i < 10; ++i)
        {
            fill(.5f, -.5f);
            mono->processBlock(audio, midi);
        }
        REQUIRE(audio.getMagnitude(0, 64) < .0001f);
    }

    audit.verifyZero();
}

TEST_CASE("Physical main output mono averages cleanly, meters accurately, and composes with input mono and mute",
    "[realtime][unit]")
{
    ScopedHostAllocationCheck audit;

    // Physical main outputs must never be inferred from two packed channels.
    for (const auto mask : {0, 1, 2, 3, 5, 10, 12, 15})
    for (const auto rate : {48000.0, 96000.0})
    {
        CAPTURE(mask, rate);
        auto output = std::make_unique<RealtimeHostProcessor>();
        BigInteger physical(mask);
        const int outputs = physical.countNumberOfSetBits();
        output->setPlayConfigDetails(4, outputs, rate, 64);
        output->configureOutputChannels(physical);
        output->prepareToPlay(rate, 64);
        output->publishSnapshot(std::make_shared<ChainSnapshot>());

        AudioBuffer<float> audio(4, 513);
        MidiBuffer events;
        output->prepareMidiBuffer(events);
        const auto process = [&] {
            for (int ch = 0; ch < 4; ++ch)
                FloatVectorOperations::fill(audio.getWritePointer(ch), .2f * (ch + 1), 513);
            output->processBlock(audio, events);
        };
        process();
        process();
        output->setMonoOutput(true);
        process();
        REQUIRE(std::abs(audio.getSample(0, 0) - .2f) < .002f);
        process();
        for (int ch = 0; ch < 4; ++ch)
        {
            const auto expected = (mask & 3) == 3 && ch < 2 ? .3f : .2f * (ch + 1);
            REQUIRE(std::abs(audio.getSample(ch, 512) - expected) < .0001f);
        }

        ScopedDiagnosticsRestore restore(*output);
        output->setDiagnosticsEnabled(false);
        for (int i = 0; i < 20; ++i)
            process(); // Expire presentation peak retention.
        const auto expectedPeak = outputs == 0 ? 0.0f : (mask & 3) == 3 && outputs == 2 ? .3f : .2f * outputs;
        REQUIRE(std::abs(output->getMeterPeaks().second - expectedPeak) < .0001f);
        output->setDiagnosticsEnabled(true);

        output->setMonoOutput(false);
        process();
        process();
        REQUIRE(std::abs(audio.getSample(0, 512) - .2f) < .0001f);
        REQUIRE(std::abs(audio.getSample(1, 512) - .4f) < .0001f);

        output->setMonoOutput(true);
        output->setGlobalMuted(true);
        process();
        process();
        REQUIRE(audio.getMagnitude(0, 513) == 0);
    }

    for (int pluginChannels : {0, 1, 2})
    for (bool inputMono : {false, true})
    for (bool outputMono : {false, true})
    {
        CAPTURE(pluginChannels, inputMono, outputMono);
        auto output = std::make_unique<RealtimeHostProcessor>();
        output->prepareToPlay(48000, 32);
        auto chain = std::make_shared<ChainSnapshot>();
        if (pluginChannels)
            chain->slots.push_back(std::make_shared<PluginSlot>(PluginDescription(), std::make_unique<GainPlugin>(pluginChannels)));
        output->publishSnapshot(chain);
        output->setMonoInputs(inputMono);
        output->setMonoOutput(outputMono);

        AudioBuffer<float> audio(2, 512);
        MidiBuffer events;
        output->prepareMidiBuffer(events);
        const auto process = [&](float left, float right) {
            FloatVectorOperations::fill(audio.getWritePointer(0), left, 512);
            FloatVectorOperations::fill(audio.getWritePointer(1), right, 512);
            output->processBlock(audio, events);
        };
        process(.2f, .6f);
        process(.2f, .6f);
        const float left = (inputMono ? .8f : .2f) * (pluginChannels ? 2.f : 1.f);
        const float right = pluginChannels == 1 && !inputMono ? 0.f : (inputMono ? .8f : .6f) * (pluginChannels ? 2.f : 1.f);
        REQUIRE(std::abs(audio.getSample(0, 511) - (outputMono ? (left + right) * .5f : left)) < .0001f);
        REQUIRE(std::abs(audio.getSample(1, 511) - (outputMono ? (left + right) * .5f : right)) < .0001f);

        output->setGlobalBypassed(true);
        process(.2f, .6f);
        process(.2f, .6f);
        REQUIRE(std::abs(audio.getSample(0, 511) - (inputMono ? .8f : outputMono ? .4f : .2f)) < .0001f);

        output->setMonoInputs(false);
        output->setMonoOutput(true);
        process(.5f, -.5f);
        process(.5f, -.5f);
        REQUIRE(audio.getMagnitude(0, 512) < .0001f);

        process(.5f, .5f);
        process(.5f, .5f);
        REQUIRE(std::abs(audio.getSample(0, 511) - .5f) < .0001f);
    }

    audit.verifyZero();
}

TEST_CASE("Large segmented blocks preserve channel matrix, MIDI offsets, bypass, suspension, and global controls",
    "[realtime][unit]")
{
    ScopedHostAllocationCheck audit;

    for (int pluginChannels : {2, 32, 64, 256})
    for (int hostChannels : {2, 32, 64, 256})
    {
        CAPTURE(pluginChannels, hostChannels);
        auto host = std::make_unique<RealtimeHostProcessor>();
        REQUIRE_FALSE(host->isGlobalMuted());
        REQUIRE_FALSE(host->isGlobalBypassed());
        host->setPlayConfigDetails(hostChannels, hostChannels, 48000, 64);
        host->prepareToPlay(48000, 64);

        auto plugin = std::make_unique<GainPlugin>(pluginChannels);
        auto* gain = plugin.get();
        auto slot = std::make_shared<PluginSlot>(PluginDescription(), std::move(plugin));
        auto chain = std::make_shared<ChainSnapshot>();
        chain->inputChannels = chain->outputChannels = hostChannels;
        chain->slots.push_back(slot);
        host->publishSnapshot(chain);

        AudioBuffer<float> audio(hostChannels, 1001);
        MidiBuffer midi;
        midi.ensureSize(1024 * 1024);
        auto fill = [&] {
            for (int c = 0; c < hostChannels; ++c)
                FloatVectorOperations::fill(audio.getWritePointer(c), 0.25f, 1001);
        };
        fill();
        host->processBlock(audio, midi); // Complete the resume ramp.
        fill();
        for (int offset : {0, 63, 64, 511, 1000})
            midi.addEvent(MidiMessage::noteOn(1, 60, (uint8) 100), offset);
        host->processBlock(audio, midi);

        REQUIRE(gain->samples == 2002);
        REQUIRE(gain->largestBlock == 64);
        REQUIRE(midi.getNumEvents() == 5);
        int index = 0;
        const int expected[]{0, 63, 64, 511, 1000};
        for (const auto event : midi)
            REQUIRE(event.samplePosition == expected[index++]);
        for (int c = 0; c < hostChannels; ++c)
            REQUIRE(std::abs(audio.getSample(c, 1000) - (c < pluginChannels ? 0.5f : 0.0f)) < 0.0001f);

        slot->bypassed.store(true);
        fill();
        host->processBlock(audio, midi);
        REQUIRE(gain->samples == 3003);
        REQUIRE(std::abs(audio.getSample(0, 1000) - 0.25f) < 0.0001f);
        {
            RealtimeHostProcessor::ScopedSuspension suspension(*host);
            fill();
            host->processBlock(audio, midi);
            REQUIRE(audio.getMagnitude(0, 1001) == 0.0f);
            REQUIRE(gain->samples == 3003);
        }

        slot->bypassed.store(false);
        host->setGlobalBypassed(true);
        fill();
        host->processBlock(audio, midi);
        for (int c = 0; c < hostChannels; ++c)
            REQUIRE(std::abs(audio.getSample(c, 1000) - 0.25f) < 0.0001f);

        host->setGlobalMuted(true);
        fill();
        host->processBlock(audio, midi);
        REQUIRE(audio.getMagnitude(256, 745) == 0.0f);
        REQUIRE(gain->samples == 5005);

        host->setGlobalBypassed(false);
        fill();
        host->processBlock(audio, midi);
        REQUIRE(audio.getMagnitude(0, 1001) == 0.0f);
        REQUIRE(gain->samples == 6006);

        host->setGlobalMuted(false);
        fill();
        host->processBlock(audio, midi);
        REQUIRE(std::abs(audio.getSample(0, 1000) - 0.5f) < 0.0001f);
        REQUIRE(gain->samples == 7007);
    }

    audit.verifyZero();
}

TEST_CASE("Meters track live RMS, peaks, persistent clipping, channel reset, mute isolation, and release reset",
    "[realtime][unit]")
{
    ScopedHostAllocationCheck audit;

    auto measured = std::make_unique<RealtimeHostProcessor>();
    measured->prepareToPlay(48000, 64);
    auto measuredChain = std::make_shared<ChainSnapshot>();
    measuredChain->slots.push_back(std::make_shared<PluginSlot>(PluginDescription(), std::make_unique<GainPlugin>(2)));
    measured->publishSnapshot(measuredChain);

    AudioBuffer<float> audio(2, 14400);
    MidiBuffer events;
    const auto fill = [&] {
        FloatVectorOperations::fill(audio.getWritePointer(0), .75f, 14400);
        FloatVectorOperations::fill(audio.getWritePointer(1), .25f, 14400);
    };
    fill();
    measured->processBlock(audio, events);
    fill();
    measured->processBlock(audio, events);

    REQUIRE(measured->getInputMeters().aggregate.rms == .75f);
    REQUIRE(measured->getOutputMeters().aggregate.rms == 1.5f);
    REQUIRE(measured->getMeterPeaks() == std::make_pair(.75f, 1.5f));
    REQUIRE_FALSE(measured->getInputMeters().aggregate.clipped);
    REQUIRE(measured->getOutputMeters().channels[0].clipped);
    REQUIRE_FALSE(measured->getOutputMeters().channels[1].clipped);

    measured->setGlobalBypassed(true);
    fill();
    measured->processBlock(audio, events);
    fill();
    measured->processBlock(audio, events);
    REQUIRE(measured->getOutputMeters().aggregate.rms == .75f);

    measured->setGlobalMuted(true);
    fill();
    measured->processBlock(audio, events);
    fill();
    measured->processBlock(audio, events);
    REQUIRE(measured->getOutputMeters().aggregate.rms < 1e-6f);
    REQUIRE(measured->getOutputMeters().aggregate.peak == 0);
    REQUIRE(measured->getInputMeters().aggregate.rms == .75f);
    REQUIRE(measured->getOutputMeters().aggregate.clipped);

    measured->resetClipping(false, true, 0);
    REQUIRE_FALSE(measured->getOutputMeters().aggregate.clipped);
    const auto stats = measured->getStats();
    REQUIRE(stats.processedBlocks == 6);
    REQUIRE(stats.processedSamples == 86400);
    REQUIRE(measured->getMeterPeaks() == std::make_pair(.75f, 0.0f));

    measured->releaseResources();
    REQUIRE(measured->getMeterPeaks() == std::make_pair(0.0f, 0.0f));

    audit.verifyZero();
}

TEST_CASE("Oversized layouts are rejected, latency and dry history work across blocks, and reconfiguration never races callbacks",
    "[realtime][unit]")
{
    auto host = std::make_unique<RealtimeHostProcessor>();
    auto chain = std::make_shared<ChainSnapshot>();
    auto slot = std::make_shared<PluginSlot>(PluginDescription(), std::make_unique<GainPlugin>(2));
    slot->outputChannels = 257;
    chain->slots.push_back(slot);
    REQUIRE_THROWS_AS(host->publishSnapshot(chain), std::invalid_argument);
    REQUIRE(host->getActiveSnapshot() == nullptr);

    slot->outputChannels = 2;
    host->prepareToPlay(48000, 64);
    host->publishSnapshot(chain);
    auto* gain = static_cast<GainPlugin*>(slot->processor.get());
    gain->setLatencySamples(17);
    host->refreshLatencies();
    REQUIRE(host->getStats().chainLatencySamples == 17);

    AudioBuffer<float> impulse(2, 64);
    impulse.clear();
    impulse.setSample(0, 63, 1.0f);
    slot->captureDry(impulse);
    impulse.clear();
    slot->captureDry(impulse);
    slot->processBypass(impulse);
    REQUIRE(impulse.getSample(0, 16) == 1.0f);
    REQUIRE(impulse.getMagnitude(1, 0, 64) == 0.0f);

    MidiBuffer midi;
    host->setGlobalBypassed(true);
    for (int i = 0; i < 8; ++i)
    {
        impulse.clear();
        host->processBlock(impulse, midi);
    }
    impulse.clear();
    impulse.setSample(0, 63, 1.0f);
    host->processBlock(impulse, midi);
    impulse.clear();
    host->processBlock(impulse, midi);
    REQUIRE(std::abs(impulse.getSample(0, 16) - 1.0f) < 0.0001f);

    host->setGlobalMuted(true);
    gain->hold.store(true);
    gain->entered.store(false);
    std::thread callback([&] { host->processBlock(impulse, midi); });
    while (!gain->entered.load()) std::this_thread::yield();

    const int before = gain->preparations.load();
    std::atomic<bool> started{false};
    std::thread control([&] {
        started.store(true);
        host->prepareToPlay(96000, 128);
    });
    while (!started.load()) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const bool preparedDuringCallback = gain->preparations.load() != before;
    gain->hold.store(false);
    callback.join();
    control.join();
    REQUIRE_FALSE(preparedDuringCallback);
    REQUIRE(gain->preparations.load() == before + 1);
    REQUIRE(host->isGlobalMuted());
    REQUIRE(host->isGlobalBypassed());

    gain->failPreparation = true;
    host->prepareToPlay(48000, 1024);
    REQUIRE_FALSE(slot->prepared);
    REQUIRE(slot->processFailed.load());
    const int processedBeforeFailure = gain->samples;
    host->processBlock(impulse, midi);
    REQUIRE(gain->samples == processedBeforeFailure);
}

TEST_CASE("Asymmetric plugin bus layouts keep sidechain silent and isolate auxiliary outputs", "[realtime][unit]")
{
    ScopedHostAllocationCheck audit;

    auto asymmetricHost = std::make_unique<RealtimeHostProcessor>();
    asymmetricHost->prepareToPlay(48000, 64);
    auto buses = std::make_shared<ChainSnapshot>();
    auto plugin = std::make_unique<AsymmetricPlugin>();
    auto* asymmetric = plugin.get();
    buses->slots.push_back(std::make_shared<PluginSlot>(PluginDescription(), std::move(plugin)));
    asymmetricHost->publishSnapshot(buses);

    AudioBuffer<float> audio(2, 512);
    MidiBuffer events;
    for (int ch = 0; ch < 2; ++ch)
        FloatVectorOperations::fill(audio.getWritePointer(ch), 0.25f, 512);
    asymmetricHost->processBlock(audio, events);

    REQUIRE_FALSE(asymmetric->layoutFlattened.load());
    REQUIRE_FALSE(asymmetric->sidechainLeak.load());
    REQUIRE(audio.getSample(0, 511) == 0.5f);
    REQUIRE(audio.getMagnitude(1, 0, 512) == 0.0f);

    audit.verifyZero();
}

TEST_CASE("Bounded MIDI preserves complete prefixes, tracks plugin allocations, and survives plugin MIDI shrinking without host allocations",
    "[realtime][unit]")
{
    ScopedHostAllocationCheck audit;

    {
        auto midiHost = std::make_unique<RealtimeHostProcessor>();
        midiHost->prepareToPlay(48000, 64);
        auto producers = std::make_shared<ChainSnapshot>();
        producers->slots.push_back(std::make_shared<PluginSlot>(PluginDescription(), std::make_unique<MidiProducer>()));
        midiHost->publishSnapshot(producers);

        AudioBuffer<float> audio(2, 128);
        audio.clear();
        MidiBuffer events;
        midiHost->prepareMidiBuffer(events);
        midiHost->processBlock(audio, events);

        const int retained = lightHostModern::midiCapacityBytes / 60006;
        REQUIRE(events.getNumEvents() == retained);
        for (const auto event : events)
        {
            REQUIRE(event.numBytes == 60000);
            REQUIRE(event.data[0] == 0xf0);
            REQUIRE(event.data[59999] == 0xf7);
        }
        const auto stats = midiHost->getStats();
        REQUIRE(stats.midiOverflow == 80 - static_cast<uint64>(retained));
        REQUIRE(stats.pluginAllocations > 0);
    }
    audit.verifyZero();

    {
        auto shrinkHost = std::make_unique<RealtimeHostProcessor>();
        shrinkHost->prepareToPlay(48000, 64);
        auto shrinking = std::make_shared<ChainSnapshot>();
        shrinking->slots.push_back(std::make_shared<PluginSlot>(PluginDescription(), std::make_unique<MidiStorageShrinker>()));
        shrinkHost->publishSnapshot(shrinking);

        AudioBuffer<float> audio(2, 512);
        audio.clear();
        MidiBuffer events;
        shrinkHost->prepareMidiBuffer(events);
        for (int offset = 0; offset < 512; offset += 64)
            events.addEvent(MidiMessage::noteOn(1, 60, uint8(100)), offset);
        shrinkHost->processBlock(audio, events);
        audit.verifyZero();
        shrinkHost->collectRetiredSnapshots(); // Storage repair happens on the controller.
    }
}

TEST_CASE("Disabling diagnostics pauses callback counters while preserving processing and dashboard peaks",
    "[realtime][unit]")
{
    auto diagnosticsHost = std::make_unique<RealtimeHostProcessor>();
    ScopedDiagnosticsRestore restore(*diagnosticsHost);
    diagnosticsHost->prepareToPlay(48000, 64);

    auto chain = std::make_shared<ChainSnapshot>();
    auto processor = std::make_unique<GainPlugin>(2);
    auto* processed = processor.get();
    chain->slots.push_back(std::make_shared<PluginSlot>(PluginDescription(), std::move(processor)));
    diagnosticsHost->publishSnapshot(chain);

    AudioBuffer<float> audio(2, 64);
    MidiBuffer events;
    diagnosticsHost->prepareMidiBuffer(events);
    const auto process = [&] {
        for (int ch = 0; ch < 2; ++ch)
            FloatVectorOperations::fill(audio.getWritePointer(ch), 0.25f, 64);
        diagnosticsHost->processBlock(audio, events);
    };

    process();
    const auto before = diagnosticsHost->getStats();
    diagnosticsHost->setDiagnosticsEnabled(false);
    for (int i = 0; i < 10; ++i)
        process();
    const auto paused = diagnosticsHost->getStats();
    REQUIRE(paused.processedBlocks == before.processedBlocks);
    REQUIRE(paused.processedSamples == before.processedSamples);
    REQUIRE(processed->samples == 11 * 64);
    REQUIRE(audio.getMagnitude(0, 64) == 0.5f);
    REQUIRE(diagnosticsHost->getMeterPeaks() == std::pair<float, float>{0.25f, 0.5f});

    diagnosticsHost->setDiagnosticsEnabled(true);
    process();
    REQUIRE(diagnosticsHost->getStats().processedBlocks == before.processedBlocks + 1);
}

TEST_CASE("Dynamic plugin bus changes preserve saved port identities, round-trip layouts, and handle mono/stereo conversions",
    "[realtime][unit]")
{
    ScopedHostAllocationCheck audit;
    verifyPluginBusChanges();
    audit.verifyZero();
}
