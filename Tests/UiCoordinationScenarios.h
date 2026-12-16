#pragma once
#include "UiCoordination.h"
#include "AudioIntent.h"
#include "Harness/WinRtTestInit.h"
#include <catch2/catch_test_macros.hpp>
#include <future>

inline void runDialogLeaseAndEditRevisionScenario()
{
    using namespace lightHostModern::ui;
    int root = 0;
    int otherRoot = 0;
    {
        DialogLease first(&root), duplicate(&root), other(&otherRoot);
        REQUIRE(static_cast<bool>(first));
        REQUIRE_FALSE(static_cast<bool>(duplicate));
        REQUIRE(static_cast<bool>(other));
    }
    {
        DialogLease renamed(&root);
        REQUIRE(static_cast<bool>(renamed));
    }
    try
    {
        DialogLease failed(&root);
        throw 1;
    }
    catch (int)
    {
    }
    {
        DialogLease retry(&root);
        REQUIRE(static_cast<bool>(retry));
    }

    EditRevision edit;
    edit.changed();
    const auto captured = edit.local;
    edit.changed();
    REQUIRE_FALSE(edit.acknowledge(captured));
    REQUIRE(edit.acknowledge(edit.local));
}

inline void runIntentAdmissionScenario()
{
    using namespace lightHostModern::ui;
    IntentAdmission queue;
    auto running = queue.reserve("buffer", 16);
    running->started = true;
    auto old = queue.reserve("buffer", 16);
    auto structure = queue.reserve("", 16);
    auto last = queue.reserve("buffer", 16);
    REQUIRE_FALSE(old->superseded);
    REQUIRE_FALSE(running->superseded);

    auto replacement = queue.reserve("buffer", 16);
    REQUIRE(last->superseded);
    REQUIRE_FALSE(old->superseded);

    queue.release(running);
    REQUIRE(queue.ready(old));
    queue.release(old);
    REQUIRE(queue.ready(structure));
    queue.release(structure);
    REQUIRE(queue.ready(replacement));
    queue.release(replacement);

    std::vector<IntentAdmission::Ticket> full;
    for (int i = 0; i < 64; ++i)
        full.push_back(queue.reserve("", 16));
    REQUIRE_FALSE(queue.reserve("", 16));

    for (const auto& ticket : full)
        queue.release(ticket);
    REQUIRE(static_cast<bool>(queue.reserve("", 16)));
}

inline void runGainDeltasScenario()
{
    using namespace lightHostModern::ui;
    GainDeltas gains;
    gains.change(L"one", 0, .5);
    const auto first = gains.batch();
    gains.change(L"one", 0, .75);
    gains.acknowledge(first);
    REQUIRE(gains.batch().size() == 1);
    REQUIRE(gains.batch().front().gain == .75);

    gains.clear();
    gains.change(L"mixer8", 127, .25);
    REQUIRE(gains.batch().size() == 1);

    gains.clear();
    for (int mixer = 0; mixer < 9; ++mixer)
    {
        for (uint32_t lane = 0; lane < 128; ++lane)
            gains.change(L"mixer" + std::to_wstring(mixer), lane, .5);
    }
    const auto batch = gains.batch();
    REQUIRE(batch.size() == 1024);
    gains.acknowledge(batch);
    REQUIRE(gains.batch().size() == 128);
    gains.clear();
    REQUIRE(gains.empty());
}

inline void runAudioIntentDeviceGuardScenario()
{
    const char* beforeJson = R"({"hostSession":"host","audioSelection":{"generation":"1","preferenceKey":"pair-a","editable":{"backend":"WASAPI","input":"in","output":"out-a"}}})";
    const char* changedJson = R"({"hostSession":"host","audioSelection":{"generation":"2","preferenceKey":"pair-b","editable":{"backend":"WASAPI","input":"in","output":"out-b"}}})";
    const auto before = lightHostModern::ipc::parseObject(beforeJson);
    auto changed = lightHostModern::ipc::parseObject(changedJson);

    for (const auto* field : {L"inputChannels", L"outputChannels", L"sampleRate", L"bufferSize", L"monoInputs", L"monoOutput"})
    {
        lightHostModern::ipc::JsonObject intent;
        intent.SetNamedValue(L"field", lightHostModern::ipc::JsonValue::CreateStringValue(field));
        lightHostModern::ui::stampAudioIntent(intent, before);
        REQUIRE(lightHostModern::ui::audioIntentMatchesDevice(intent, before));
        REQUIRE_FALSE(lightHostModern::ui::audioIntentMatchesDevice(intent, changed));
    }

    lightHostModern::ipc::JsonObject deviceIntent;
    deviceIntent.SetNamedValue(L"field", lightHostModern::ipc::JsonValue::CreateStringValue(L"input"));
    lightHostModern::ui::stampAudioIntent(deviceIntent, before);
    REQUIRE(lightHostModern::ui::audioIntentMatchesDevice(deviceIntent, changed));

    changed.GetNamedObject(L"audioSelection").GetNamedObject(L"editable").SetNamedValue(
        L"backend", lightHostModern::ipc::JsonValue::CreateStringValue(L"ASIO"));
    REQUIRE_FALSE(lightHostModern::ui::audioIntentMatchesDevice(deviceIntent, changed));
}

inline void runQueuedDeadlineScenario()
{
    using namespace lightHostModern::ipc;
    auto state = std::make_shared<ClientState>();
    state->hostSession = "deadline-host";

    lightHostModern::tests::CallbackChecks checks;
    std::promise<void> entered, release;
    auto ready = release.get_future();
    bool releaseSet = false;
    int sent = 0;
    winrt::Windows::Foundation::IAsyncOperation<winrt::hstring> first{nullptr};

    struct Cleanup
    {
        std::shared_ptr<ClientState>& state;
        std::promise<void>& release;
        bool& releaseSet;
        winrt::Windows::Foundation::IAsyncOperation<winrt::hstring>& first;

        ~Cleanup()
        {
            if (state)
                state->close();
            if (!releaseSet)
            {
                releaseSet = true;
                release.set_value();
            }
            if (first)
            {
                try { first.get(); } catch (...) {}
            }
        }
    } cleanup{state, release, releaseSet, first};

    state->transport = [&](const auto&, const std::string& wire, DWORD) {
        const auto command = extractString(wire, "command");
        checks.expect(command == "snapshot", "An expired queued mutation must never reach the host");
        if (++sent == 1)
        {
            entered.set_value();
            ready.wait();
        }
        auto response = parseObject(wire);
        response.SetNamedValue(L"status", JsonValue::CreateStringValue(L"ok"));
        response.SetNamedValue(L"hostSession", JsonValue::CreateStringValue(L"deadline-host"));
        return winrt::to_string(response.Stringify());
    };

    first = requestAsync(state, L"fake", "snapshot", 5000);
    REQUIRE(entered.get_future().wait_for(std::chrono::seconds(2)) == std::future_status::ready);

    const auto began = GetTickCount64();
    const auto expired = winrt::to_string(requestAsync(state, L"fake", "remove-plugin:instance", 60).get());
    const bool timedOut = extractString(expired, "code") == "queue_timeout" && GetTickCount64() - began < 1000;
    auto next = requestAsync(state, L"fake", "snapshot", 2000);

    releaseSet = true;
    release.set_value();
    first.get();
    first = nullptr;
    const auto result = winrt::to_string(next.get());

    checks.verify();
    REQUIRE(timedOut);
    REQUIRE(extractString(result, "status") == "ok");
    REQUIRE(sent == 2);
    REQUIRE(state->pending.empty());
    REQUIRE(state->queuedRequests == 0);
    REQUIRE(state->queuedBytes == 0);
}
