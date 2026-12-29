#include "IsolatedPlugin.h"
#include "PluginBusLayout.h"
#include "PluginWorkerProtocol.h"
#include "RealtimeAudit.h"
#include "RealtimeHostProcessor.h"
#include "Harness/JuceTestInit.h"
#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cstring>
#include <string>
#include <thread>

LIGHTHOST_REGISTER_JUCE_GUI_LISTENER();

void lightHostModernLog(const juce::String&) {}
void setLightHostModernCrashContext(const juce::String&) {}

using namespace juce;
using namespace lightHostModern;

namespace
{
std::string configuredWorkerPath;

File resolveWorkerExecutable()
{
    if (!configuredWorkerPath.empty())
        return File(String::fromUTF8(configuredWorkerPath.c_str()));

    wchar_t value[32768]{};
    const auto length = GetEnvironmentVariableW(L"LIGHTHOST_WORKER_FIXTURE", value, 32768);
    if (length > 0 && length < 32768)
        return File(String(value));

    return File::getSpecialLocation(File::currentExecutableFile).getSiblingFile("LightHostModernWorkerFixture.exe");
}

struct ScopedHostAllocationCheck
{
    std::uint64_t allocsBefore = 0;
    std::uint64_t freesBefore = 0;

    ScopedHostAllocationCheck()
    {
        REQUIRE(installRealtimeAllocationAudit());
        allocsBefore = realtimeAudit::hostAllocations.load();
        freesBefore = realtimeAudit::hostFrees.load();
    }

    void verifyZero() const
    {
        REQUIRE(realtimeAudit::hostAllocations.load() == allocsBefore);
        REQUIRE(realtimeAudit::hostFrees.load() == freesBefore);
    }
};

template<class Fn>
void await(Fn fn, int ms = 20000)
{
    const auto until = GetTickCount64() + ms;
    while (!fn())
    {
        REQUIRE(GetTickCount64() <= until);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

PluginDescription description(const char* name)
{
    PluginDescription d;
    d.name = name;
    d.pluginFormatName = "LightHostTest";
    d.uniqueId = 1;
    d.fileOrIdentifier = "fixture";
    d.numInputChannels = d.numOutputChannels = 2;
    return d;
}
}

int main(int argc, char** argv)
{
    Catch::Session session;
    auto cli = session.cli()
        | Catch::Clara::Opt(configuredWorkerPath, "worker")["--worker"]("Path to LightHostModernWorkerFixture executable");
    session.cli(cli);
    const int parseResult = session.applyCommandLine(argc, argv);
    if (parseResult != 0)
        return parseResult;
    return session.run();
}

TEST_CASE("Isolated capture barrier enforces absolute deadline and resets cleanly", "[isolated][capture]")
{
    IsolatedCaptureBarrier barrier;
    using Status = IsolatedCaptureBarrier::Status;
    uint64_t now = 100;
    int starts = 0, polls = 0;
    const auto clock = [&] { return now; };
    const auto changing = [&](bool start) {
        starts += start ? 1 : 0;
        ++polls;
        return false;
    };
    REQUIRE(barrier.poll(clock, changing) == Status::waiting);
    for (int attempt = 1; attempt < 30; ++attempt)
    {
        now += 1000;
        REQUIRE(barrier.poll(clock, changing) == Status::waiting);
    }
    REQUIRE(starts == 1);
    REQUIRE(polls == 30);

    now = 30100;
    REQUIRE(barrier.poll(clock, [&](bool) {
        ++polls;
        return true;
    }) == Status::timedOut);
    REQUIRE(polls == 30);

    barrier.reset();
    bool sawStart = false;
    REQUIRE(barrier.poll(clock, [&](bool start) {
        sawStart = start;
        return true;
    }) == Status::ready);
    REQUIRE(sawStart);

    barrier.reset();
    REQUIRE(barrier.poll(clock, [&](bool) {
        now += 30000;
        return true;
    }) == Status::timedOut);
}

TEST_CASE("Isolated gain worker preserves two-block latency, MIDI timestamps, and capture limits", "[isolated]")
{
    const auto workerFile = resolveWorkerExecutable();
    REQUIRE(workerFile.existsAsFile());
    ScopedHostAllocationCheck audit;

    IsolatedPluginSession session(description("gain"), {}, 48000, 128, workerFile, true);
    await([&] { return session.initialized() || session.failure().isNotEmpty(); });
    INFO(session.failure().toStdString());
    REQUIRE(session.failure().isEmpty());

    auto proxy = session.createProxy();
    REQUIRE(proxy != nullptr);
    REQUIRE(proxy->getTotalNumInputChannels() == 2);
    proxy->setRateAndBufferSizeDetails(48000, 128);
    proxy->prepareToPlay(48000, 128);
    await([&] { return session.poll() || session.failure().isNotEmpty(); });
    INFO(session.failure().toStdString());
    REQUIRE(session.failure().isEmpty());
    REQUIRE(proxy->getLatencySamples() == 256);

    AudioBuffer<float> buffer(2, 128);
    MidiBuffer midi;
    midi.ensureSize(worker::midiBytes);
    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < 128; ++i)
            buffer.setSample(c, i, 0.25f);
    midi.addEvent(MidiMessage::noteOn(1, 60, uint8(100)), 7);
    {
        realtimeAudit::Scope scope(realtimeAudit::Origin::host);
        proxy->processBlock(buffer, midi);
    }
    REQUIRE(buffer.getMagnitude(0, 128) == 0);
    Thread::sleep(20);

    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < 128; ++i)
            buffer.setSample(c, i, 0.5f);
    {
        realtimeAudit::Scope scope(realtimeAudit::Origin::host);
        proxy->processBlock(buffer, midi);
    }
    REQUIRE(buffer.getMagnitude(0, 128) == 0);
    Thread::sleep(20);

    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < 128; ++i)
            buffer.setSample(c, i, 0.5f);
    {
        realtimeAudit::Scope scope(realtimeAudit::Origin::host);
        proxy->processBlock(buffer, midi);
    }
    REQUIRE(std::abs(buffer.getSample(0, 20) - 0.5f) < 0.0001f);
    REQUIRE(!midi.isEmpty());
    REQUIRE((*midi.begin()).samplePosition == 7);
    audit.verifyZero();

    const auto ticket = session.requestCapture();
    await([&] { return session.captureFinished(ticket); });
    REQUIRE(session.failure().isEmpty());
    REQUIRE(session.capturedState().isNotEmpty());
    const auto previousState = session.capturedState();

    const auto limited = session.requestCapture(12);
    await([&] { return session.captureFinished(limited); });
    REQUIRE(session.failure().isEmpty());
    REQUIRE(session.captureFailure().isNotEmpty());
    REQUIRE(session.capturedState() == previousState);
}

TEST_CASE("Isolated capture barrier preserves revision ordering, persistence recovery, and forced capture", "[isolated][capture]")
{
    const auto workerFile = resolveWorkerExecutable();
    REQUIRE(workerFile.existsAsFile());
    ScopedHostAllocationCheck audit;

    const auto prefix = "Local\\LightHostModernCaptureTest-" + Uuid().toString();
    ipc::Handle captured(CreateEventW(nullptr, TRUE, FALSE, (prefix + "-captured").toWideCharPointer()));
    ipc::Handle resume(CreateEventW(nullptr, TRUE, FALSE, (prefix + "-resume").toWideCharPointer()));
    REQUIRE(bool(captured));
    REQUIRE(bool(resume));

    auto fixture = description("capture-barrier");
    fixture.fileOrIdentifier = prefix;
    IsolatedPluginSession session(fixture, {}, 48000, 128, workerFile, true);
    await([&] { return session.initialized() || session.failure().isNotEmpty(); });
    INFO(session.failure().toStdString());
    REQUIRE(session.initialized());

    auto slot = std::make_shared<PluginSlot>(fixture, session.createProxy());
    slot->prepare(48000, 128, 2);
    await([&] { return session.poll(); });
    slot->stateDirty.exchange(false);
    const auto captureRevision = slot->stateRevision.load();
    const auto ticket = session.requestCapture();
    REQUIRE(WaitForSingleObject(captured.get(), 5000) == WAIT_OBJECT_0);

    // Persistence is still held by the test. Audio must run and publish B.
    const auto before = static_cast<int64>(session.diagnostics()["processedBlocks"]);
    AudioBuffer<float> audio(2, 128);
    audio.clear();
    MidiBuffer midi;
    {
        realtimeAudit::Scope scope(realtimeAudit::Origin::host);
        slot->processor->processBlock(audio, midi);
    }
    audit.verifyZero();
    await([&] { return static_cast<int64>(session.diagnostics()["processedBlocks"]) > before; }, 3000);
    session.poll();
    REQUIRE(slot->stateDirty.exchange(false));
    REQUIRE(!session.captureFinished(ticket));

    SetEvent(resume.get());
    await([&] { return session.captureFinished(ticket); });
    const auto first = session.captureResult();
    REQUIRE(first.ticket == ticket);
    REQUIRE(first.error.isEmpty());
    REQUIRE(slot->stateChangedSince(captureRevision));
    REQUIRE(first.revision < session.stateRevision());

    MemoryBlock bytes;
    REQUIRE(bytes.fromBase64Encoding(first.state));
    REQUIRE(bytes.getSize() == sizeof(float));
    float gain = 0;
    std::memcpy(&gain, bytes.getData(), sizeof(gain));
    REQUIRE(gain == 2.0f);

    const auto nextRevision = slot->stateRevision.load();
    const auto next = session.requestCapture();
    await([&] { return session.captureFinished(next); });
    const auto second = session.captureResult();
    REQUIRE(second.ticket == next);
    REQUIRE(second.error.isEmpty());
    REQUIRE(second.revision == session.stateRevision());
    REQUIRE(!slot->stateChangedSince(nextRevision));
    REQUIRE(bytes.fromBase64Encoding(second.state));
    REQUIRE(bytes.getSize() == sizeof(float));
    std::memcpy(&gain, bytes.getData(), sizeof(gain));
    REQUIRE(gain == 3.0f);

    const auto limited = session.requestCapture(12);
    await([&] { return session.captureFinished(limited); });
    REQUIRE(session.failure().isEmpty());
    REQUIRE(session.captureResult().ticket == limited);
    REQUIRE(session.captureResult().error.isNotEmpty());
    REQUIRE(session.capturedState() == second.state);

    session.requestCapture();
    const auto forced = session.requestCapture();
    await([&] { return session.captureFinished(forced); });
    REQUIRE(session.captureResult().ticket == forced);
    REQUIRE(session.captureResult().error.isEmpty());
    REQUIRE(session.captureResult().state == second.state);

    IsolatedPluginSession restored(description("gain"), second.state, 48000, 128, workerFile, true);
    await([&] { return restored.initialized() || restored.failure().isNotEmpty(); });
    REQUIRE(restored.initialized());
    const auto saved = restored.requestCapture();
    await([&] { return restored.captureFinished(saved); });
    REQUIRE(restored.capturedState() == second.state);
}

TEST_CASE("Isolated capture write failure retains last valid state without killing worker", "[isolated][capture]")
{
    const auto workerFile = resolveWorkerExecutable();
    REQUIRE(workerFile.existsAsFile());

    MemoryBlock bytes;
    const float gain = 2;
    bytes.append(&gain, sizeof(gain));
    IsolatedPluginSession session(description("capture-write-failure"), bytes.toBase64Encoding(), 48000, 128, workerFile, true);
    await([&] { return session.initialized() || session.failure().isNotEmpty(); });
    REQUIRE(session.initialized());

    const auto ticket = session.requestCapture();
    await([&] { return session.captureFinished(ticket); });
    REQUIRE(session.failure().isEmpty());
    REQUIRE(session.captureResult().ticket == ticket);
    REQUIRE(session.captureResult().error == "Cannot write captured state");
    REQUIRE(session.capturedState() == bytes.toBase64Encoding());
}

TEST_CASE("Isolated large 4 MiB state capture preserves exact bytes", "[isolated][capture]")
{
    const auto workerFile = resolveWorkerExecutable();
    REQUIRE(workerFile.existsAsFile());

    IsolatedPluginSession session(description("large-state"), {}, 48000, 128, workerFile, true);
    await([&] { return session.initialized() || session.failure().isNotEmpty(); });
    REQUIRE(session.initialized());

    const auto ticket = session.requestCapture();
    await([&] { return session.captureFinished(ticket); });
    const auto result = session.captureResult();
    MemoryBlock state;
    REQUIRE(session.failure().isEmpty());
    REQUIRE(result.error.isEmpty());
    REQUIRE(state.fromBase64Encoding(result.state));
    REQUIRE(state.getSize() == 4u * 1024 * 1024);
    const auto* raw = static_cast<const unsigned char*>(state.getData());
    REQUIRE(std::all_of(raw, raw + state.getSize(), [](unsigned char value) { return value == 0x5a; }));
}

TEST_CASE("Serial isolated workers accumulate pipeline latency accurately", "[isolated]")
{
    const auto workerFile = resolveWorkerExecutable();
    REQUIRE(workerFile.existsAsFile());
    ScopedHostAllocationCheck audit;

    IsolatedPluginSession first(description("gain"), {}, 48000, 128, workerFile, true);
    IsolatedPluginSession second(description("gain"), {}, 48000, 128, workerFile, true);
    await([&] { return first.initialized() && second.initialized(); });

    auto a = first.createProxy();
    auto b = second.createProxy();
    for (auto* proxy : {a.get(), b.get()})
    {
        proxy->setRateAndBufferSizeDetails(48000, 128);
        proxy->prepareToPlay(48000, 128);
    }
    bool preparedA = false, preparedB = false;
    await([&] {
        preparedA = first.poll() || preparedA;
        preparedB = second.poll() || preparedB;
        return preparedA && preparedB;
    });
    REQUIRE(a->getLatencySamples() + b->getLatencySamples() == 512);

    AudioBuffer<float> audio(2, 128);
    MidiBuffer midi;
    for (int block = 0; block < 7; ++block)
    {
        audio.clear();
        if (block == 0)
            audio.setSample(0, 7, 0.25f);
        {
            realtimeAudit::Scope scope(realtimeAudit::Origin::host);
            a->processBlock(audio, midi);
            b->processBlock(audio, midi);
        }
        if (block == 4)
            REQUIRE(std::abs(audio.getSample(0, 7) - 1.0f) < 0.0001f);
        else
            REQUIRE(audio.getMagnitude(0, 128) == 0);
        Thread::sleep(20);
    }
    audit.verifyZero();
}

TEST_CASE("Tiny 64-sample callbacks preserve four-block scheduling margin", "[isolated]")
{
    const auto workerFile = resolveWorkerExecutable();
    REQUIRE(workerFile.existsAsFile());
    ScopedHostAllocationCheck audit;

    IsolatedPluginSession session(description("gain"), {}, 48000, 64, workerFile, true);
    await([&] { return session.initialized(); });
    auto proxy = session.createProxy();
    proxy->setRateAndBufferSizeDetails(48000, 64);
    proxy->prepareToPlay(48000, 64);
    await([&] { return session.poll(); });
    REQUIRE(proxy->getLatencySamples() == 256);

    AudioBuffer<float> audio(2, 64);
    MidiBuffer midi;
    for (int block = 0; block < 8; ++block)
    {
        for (int c = 0; c < 2; ++c)
            FloatVectorOperations::fill(audio.getWritePointer(c), 0.25f, 64);
        {
            realtimeAudit::Scope scope(realtimeAudit::Origin::host);
            proxy->processBlock(audio, midi);
        }
        if (block < 4)
            REQUIRE(audio.getMagnitude(0, 64) == 0);
        else
            REQUIRE(std::abs(audio.getSample(0, 20) - 0.5f) < 0.0001f);
        Thread::sleep(20);
    }
    audit.verifyZero();
}

TEST_CASE("Isolated worker bus configuration persists across restart", "[isolated]")
{
    const auto workerFile = resolveWorkerExecutable();
    REQUIRE(workerFile.existsAsFile());

    IsolatedPluginSession session(description("sidechain"), {}, 48000, 128, workerFile, true);
    await([&] { return session.initialized() || session.failure().isNotEmpty(); });
    INFO(session.failure().toStdString());
    REQUIRE(session.initialized());

    auto proxy = session.createProxy();
    REQUIRE(proxy->getBus(true, 0)->getCurrentLayout() == AudioChannelSet::stereo());
    proxy->setRateAndBufferSizeDetails(48000, 128);
    proxy->prepareToPlay(48000, 128);

    // Deliberately change layout before the initial mapping is acknowledged.
    auto inventory = session.busInventory();
    AudioProcessor::BusesLayout layout;
    REQUIRE(pluginBuses::decode(inventory["layout"], layout));
    layout.inputBuses.set(2, AudioChannelSet::stereo());
    REQUIRE(session.configureBuses(pluginBuses::encode(layout), inventory["layout"]));
    await([&] { return session.layoutChanged() || session.failure().isNotEmpty(); });
    INFO(session.failure().toStdString());
    REQUIRE(session.failure().isEmpty());

    proxy = session.createProxy();
    REQUIRE(proxy->getTotalNumInputChannels() == 5);
    REQUIRE(proxy->getBus(true, 2)->isEnabled());
    REQUIRE(!session.layoutChanged());
    proxy->setRateAndBufferSizeDetails(48000, 128);
    proxy->prepareToPlay(48000, 128);
    await([&] { return session.poll() || session.failure().isNotEmpty(); });
    INFO(session.failure().toStdString());
    REQUIRE(session.failure().isEmpty());

    auto persisted = pluginBuses::encode(proxy->getBusesLayout());
    IsolatedPluginSession restored(description("sidechain"), {}, 48000, 128, workerFile, true, persisted);
    await([&] { return restored.initialized() || restored.failure().isNotEmpty(); });
    INFO(restored.failure().toStdString());
    REQUIRE(restored.initialized());
    REQUIRE(restored.createProxy()->getTotalNumInputChannels() == 5);
}

TEST_CASE("Plugin-initiated dynamic channel changes propagate from worker", "[isolated]")
{
    const auto workerFile = resolveWorkerExecutable();
    REQUIRE(workerFile.existsAsFile());

    IsolatedPluginSession session(description("dynamic-channels"), {}, 48000, 128, workerFile, true);
    await([&] { return session.initialized() || session.failure().isNotEmpty(); });
    INFO(session.failure().toStdString());
    REQUIRE(session.initialized());

    auto proxy = session.createProxy();
    proxy->setRateAndBufferSizeDetails(48000, 128);
    proxy->prepareToPlay(48000, 128);
    await([&] { return session.poll(); });

    AudioBuffer<float> audio(2, 128);
    audio.clear();
    MidiBuffer midi;
    proxy->processBlock(audio, midi);
    await([&] { return session.layoutChanged() || session.failure().isNotEmpty(); });
    INFO(session.failure().toStdString());
    REQUIRE(session.failure().isEmpty());

    proxy = session.createProxy();
    REQUIRE(proxy->getTotalNumInputChannels() == 1);
    REQUIRE(proxy->getMainBusNumOutputChannels() == 1);
    proxy->setRateAndBufferSizeDetails(48000, 128);
    proxy->prepareToPlay(48000, 128);
    await([&] { return session.poll() || session.failure().isNotEmpty(); });
    INFO(session.failure().toStdString());
    REQUIRE(session.failure().isEmpty());
}

TEST_CASE("Sidechain, mono, and instrument layouts align fragmented callbacks", "[isolated]")
{
    const auto workerFile = resolveWorkerExecutable();
    REQUIRE(workerFile.existsAsFile());
    ScopedHostAllocationCheck audit;

    for (const auto* layout : {"sidechain", "mono", "instrument"})
    {
        auto d = description(layout);
        if (d.name == "mono")
            d.numInputChannels = d.numOutputChannels = 1;
        if (d.name == "instrument")
            d.numInputChannels = 0;

        IsolatedPluginSession session(d, {}, 48000, 128, workerFile, true);
        await([&] { return session.initialized() || session.failure().isNotEmpty(); });
        INFO(session.failure().toStdString());
        REQUIRE(session.initialized());

        auto proxy = session.createProxy();
        if (d.name == "sidechain")
        {
            REQUIRE(proxy->getBusCount(true) == 3);
            REQUIRE(!proxy->getBus(true, 2)->isEnabled());
            REQUIRE(proxy->getTotalNumInputChannels() == 3);
            REQUIRE(proxy->getBusCount(false) == 2);
        }
        else
        {
            REQUIRE(proxy->getTotalNumInputChannels() == d.numInputChannels);
        }
        proxy->setRateAndBufferSizeDetails(48000, 128);
        proxy->prepareToPlay(48000, 128);
        await([&] { return session.poll(); });

        const int channels = jmax(1, jmax(proxy->getTotalNumInputChannels(), proxy->getTotalNumOutputChannels()));
        AudioBuffer<float> audio(channels, 32);
        MidiBuffer midi;
        for (int part = 0; part < 16; ++part)
        {
            for (int c = 0; c < channels; ++c)
                FloatVectorOperations::fill(audio.getWritePointer(c), 0.25f, 32);
            {
                realtimeAudit::Scope scope(realtimeAudit::Origin::host);
                proxy->processBlock(audio, midi);
            }
            if (part < 8)
                REQUIRE(audio.getMagnitude(0, 32) == 0);
            else
                REQUIRE(std::abs(audio.getSample(0, 16) - 0.5f) < 0.0001f);
            if (part % 4 == 3)
                Thread::sleep(20);
        }
    }
    audit.verifyZero();
}

TEST_CASE("Worker descendant processes terminate on session shutdown", "[isolated]")
{
    const auto workerFile = resolveWorkerExecutable();
    REQUIRE(workerFile.existsAsFile());

    std::unique_ptr<ipc::Handle> descendant;
    {
        IsolatedPluginSession session(description("descendant"), {}, 48000, 128, workerFile, true);
        await([&] { return session.initialized() || session.failure().isNotEmpty(); });
        REQUIRE(session.initialized());
        const auto ticket = session.requestCapture();
        await([&] { return session.captureFinished(ticket); });
        MemoryBlock data;
        REQUIRE(data.fromBase64Encoding(session.capturedState()));
        REQUIRE(data.getSize() == sizeof(DWORD));
        DWORD pid = 0;
        std::memcpy(&pid, data.getData(), sizeof(pid));
        descendant = std::make_unique<ipc::Handle>(OpenProcess(SYNCHRONIZE, FALSE, pid));
        REQUIRE(bool(*descendant));
        REQUIRE(WaitForSingleObject(descendant->get(), 0) == WAIT_TIMEOUT);
    }
    REQUIRE(WaitForSingleObject(descendant->get(), 5000) == WAIT_OBJECT_0);
}

TEST_CASE("Dynamic latency changes propagate from isolated worker", "[isolated]")
{
    const auto workerFile = resolveWorkerExecutable();
    REQUIRE(workerFile.existsAsFile());

    IsolatedPluginSession session(description("dynamic-latency"), {}, 48000, 128, workerFile, true);
    await([&] { return session.initialized(); });
    auto proxy = session.createProxy();
    proxy->setRateAndBufferSizeDetails(48000, 128);
    proxy->prepareToPlay(48000, 128);
    await([&] { return session.poll(); });

    AudioBuffer<float> audio(2, 128);
    audio.clear();
    MidiBuffer midi;
    proxy->processBlock(audio, midi);
    await([&] {
        session.poll();
        return proxy->getLatencySamples() == 320;
    });
}

TEST_CASE("Startup crashes and hangs are contained without blocking caller", "[isolated]")
{
    const auto workerFile = resolveWorkerExecutable();
    REQUIRE(workerFile.existsAsFile());

    for (const auto* failure : {"crash-create", "hang-create", "crash-prepare", "hang-prepare", "crash-restore", "hang-restore"})
    {
        INFO("failure mode: " << failure);
        MemoryBlock state;
        const float gain = 3;
        state.append(&gain, sizeof(gain));
        const auto started = GetTickCount64();
        IsolatedPluginSession session(description(failure), state.toBase64Encoding(), 48000, 128, workerFile, true);
        REQUIRE(GetTickCount64() - started < 500);
        await([&] { return session.failure().isNotEmpty(); });
        REQUIRE(!session.initialized());
    }
}

TEST_CASE("Runtime process, audio, editor, and capture faults are contained without blocking audio", "[isolated]")
{
    const auto workerFile = resolveWorkerExecutable();
    REQUIRE(workerFile.existsAsFile());

    for (const auto* failure : {"crash-process", "hang-process", "invalid-audio", "crash-editor", "hang-editor", "crash-capture", "hang-capture"})
    {
        INFO("failure mode: " << failure);
        IsolatedPluginSession session(description(failure), {}, 48000, 128, workerFile, true);
        await([&] { return session.initialized() || session.failure().isNotEmpty(); });
        REQUIRE(session.initialized());

        auto proxy = session.createProxy();
        proxy->setRateAndBufferSizeDetails(48000, 128);
        proxy->prepareToPlay(48000, 128);
        await([&] { return session.poll(); });

        if (String(failure).contains("editor"))
            session.showEditor();
        else if (String(failure).contains("capture"))
            session.requestCapture();
        else
        {
            AudioBuffer<float> audio(2, 128);
            audio.clear();
            MidiBuffer midi;
            proxy->processBlock(audio, midi);
        }
        await([&] { return session.failure().isNotEmpty(); });

        AudioBuffer<float> audio(2, 128);
        audio.clear();
        MidiBuffer midi;
        const auto start = GetTickCount64();
        for (int i = 0; i < 100; ++i)
            proxy->processBlock(audio, midi);
        REQUIRE(GetTickCount64() - start < 500);
    }
}
