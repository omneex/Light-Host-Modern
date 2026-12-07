#pragma once
#include "HostConnection.h"
#include "Harness/WinRtTestInit.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <future>

namespace lightHostModern::tests
{
struct StateTestPeer
{
    int count = 100;
    int manifests = 0;
    int pages = 0;
    int nameLength = 0;
    bool expireOnce = false;
    bool duplicate = false;
    bool malformed = false;
    std::string session = "session-one";

    std::string reply(const std::string& request)
    {
        using namespace lightHostModern::ipc;
        auto result = JsonObject::Parse(winrt::to_hstring(request));
        auto command = winrt::to_string(result.GetNamedString(L"command"));
        result.SetNamedValue(L"hostSession", JsonValue::CreateStringValue(winrt::to_hstring(session)));
        result.SetNamedValue(L"status", JsonValue::CreateStringValue(L"ok"));
        if (command == "snapshot-manifest")
        {
            ++manifests;
            result.SetNamedValue(L"snapshotId", JsonValue::CreateStringValue(winrt::to_hstring(manifests)));
            result.SetNamedValue(L"eventSequence", JsonValue::CreateNumberValue(manifests));
            JsonObject counts;
            counts.SetNamedValue(L"activePlugins", JsonValue::CreateNumberValue(count));
            counts.SetNamedValue(L"knownPluginList", JsonValue::CreateNumberValue(count));
            result.SetNamedValue(L"collections", counts);
        }
        else if (command == "snapshot-page")
        {
            ++pages;
            auto options = result.GetNamedArray(L"args").GetObjectAt(0);
            int offset = static_cast<int>(options.GetNamedNumber(L"offset"));
            if (expireOnce && offset == 100)
            {
                expireOnce = false;
                result.SetNamedValue(L"status", JsonValue::CreateStringValue(L"error"));
                result.SetNamedValue(L"code", JsonValue::CreateStringValue(L"stale_snapshot"));
            }
            else
            {
                result.SetNamedValue(L"snapshotId", options.GetNamedValue(L"snapshotId"));
                result.SetNamedValue(L"collection", options.GetNamedValue(L"collection"));
                result.SetNamedValue(L"offset", JsonValue::CreateNumberValue(offset + (malformed ? 1 : 0)));
                result.SetNamedValue(L"total", JsonValue::CreateNumberValue(count));
                JsonArray rows;
                for (int i = offset; i < (std::min)(count, offset + 100); ++i)
                {
                    JsonObject row;
                    auto id = winrt::to_hstring(duplicate ? 1 : i);
                    row.SetNamedValue(L"instanceId", JsonValue::CreateStringValue(id));
                    row.SetNamedValue(L"knownId", JsonValue::CreateStringValue(id));
                    row.SetNamedValue(L"name", JsonValue::CreateStringValue(
                        nameLength ? std::wstring(nameLength, L'x') : L"Réverbération 日本語"));
                    rows.Append(row);
                }
                result.SetNamedValue(L"items", rows);
            }
        }
        else if (command == "events")
        {
            result.SetNamedValue(L"sequence", JsonValue::CreateNumberValue(manifests + 1));
            JsonObject changes;
            changes.SetNamedValue(L"chain", JsonArray());
            result.SetNamedValue(L"changes", changes);
        }
        return winrt::to_string(result.Stringify());
    }
};

struct ScopedHostConnection
{
    std::shared_ptr<lightHostModern::ui::HostConnection> connection =
        std::make_shared<lightHostModern::ui::HostConnection>();

    explicit ScopedHostConnection(StateTestPeer& peer)
    {
        auto transport = [&peer](const std::wstring&, const std::string& request, DWORD) {
            return peer.reply(request);
        };
        connection->commands->transport = transport;
        connection->events->transport = transport;
    }

    ~ScopedHostConnection()
    {
        if (connection)
            connection->close();
    }

    lightHostModern::ui::HostConnection* operator->() const noexcept { return connection.get(); }
};
}

inline void runPagedSnapshotAdoptionScenario()
{
    using namespace lightHostModern::ipc;
    lightHostModern::tests::StateTestPeer peer;
    lightHostModern::tests::ScopedHostConnection connection(peer);

    for (int count : {100, 500, 1000})
    {
        INFO("row count = " << count);
        peer.count = count;
        auto snapshot = winrt::to_string(connection->snapshotAsync().get());
        REQUIRE(connection->connected);
        REQUIRE_FALSE(connection->snapshotNeeded);
        REQUIRE(extractArray(snapshot, "activePlugins").Size() == static_cast<uint32_t>(count));
        REQUIRE(extractArray(snapshot, "knownPluginList").Size() == static_cast<uint32_t>(count));
        REQUIRE(extractArray(snapshot, "activePlugins").GetObjectAt(static_cast<uint32_t>(count - 1)).GetNamedString(L"instanceId")
            == winrt::to_hstring(count - 1));
    }

    peer.count = 3000;
    peer.nameLength = 768;
    const auto large = winrt::to_string(connection->snapshotAsync().get());
    REQUIRE(large.size() > lightHostModern::maximumMessageJsonBytes);
    REQUIRE(connection->connected);
    REQUIRE(parseSnapshotObject(large).HasKey(L"snapshotId"));
    REQUIRE(extractArray(large, "knownPluginList").Size() == 3000);
    REQUIRE_FALSE(parseObject(large).HasKey(L"snapshotId"));

    peer.count = 1000;
    peer.nameLength = 0;
    const auto before = peer.manifests;
    peer.expireOnce = true;
    connection->snapshotAsync().get();
    REQUIRE(peer.manifests == before + 2);
    REQUIRE(connection->connected);

    const auto valid = connection->snapshotJson;
    peer.duplicate = true;
    const auto error = winrt::to_string(connection->snapshotAsync().get());
    REQUIRE(extractString(error, "code") == "invalid_snapshot");
    REQUIRE(connection->snapshotJson == valid);
    REQUIRE_FALSE(connection->connected);
    REQUIRE(connection->snapshotNeeded);

    peer.duplicate = false;
    peer.malformed = true;
    REQUIRE(extractString(winrt::to_string(connection->snapshotAsync().get()), "code") == "invalid_snapshot");
    REQUIRE(connection->snapshotJson == valid);
}

inline void runEventSessionLifecycleScenario()
{
    lightHostModern::tests::StateTestPeer peer;
    lightHostModern::tests::ScopedHostConnection connection(peer);

    connection->snapshotAsync().get();
    connection->pollEventsAsync().get();
    REQUIRE(connection->snapshotNeeded);

    peer.session = "session-two";
    connection->pollEventsAsync().get();
    REQUIRE_FALSE(connection->connected);
    REQUIRE(connection->snapshotNeeded);

    connection->snapshotAsync().get();
    REQUIRE(connection->session == peer.session);
    REQUIRE(connection->connected);
}

inline void runIndependentMeterTransportScenario()
{
    using namespace lightHostModern::ipc;
    // Slow control traffic must not delay the next visible meter frame.
    auto live = std::make_shared<lightHostModern::ui::HostConnection>();
    live->pipeName = L"isolated";

    lightHostModern::tests::CallbackChecks checks;
    std::promise<void> commandEntered, releaseCommand;
    auto commandRelease = releaseCommand.get_future().share();
    bool released = false;
    winrt::Windows::Foundation::IAsyncOperation<winrt::hstring> blockedCommand{nullptr};
    std::future<std::string> meterRead;

    struct Cleanup
    {
        std::shared_ptr<lightHostModern::ui::HostConnection>& live;
        std::promise<void>& releaseCommand;
        bool& released;
        std::future<std::string>& meterRead;
        winrt::Windows::Foundation::IAsyncOperation<winrt::hstring>& blockedCommand;

        ~Cleanup()
        {
            if (!released)
            {
                released = true;
                releaseCommand.set_value();
            }
            if (live)
                live->close();
            if (meterRead.valid())
            {
                try { meterRead.get(); } catch (...) {}
            }
            if (blockedCommand)
            {
                try { blockedCommand.get(); } catch (...) {}
            }
        }
    } cleanup{live, releaseCommand, released, meterRead, blockedCommand};

    live->commands->transport = [&](const auto&, const auto&, DWORD) {
        commandEntered.set_value();
        commandRelease.wait();
        return std::string{};
    };
    live->meters->transport = [&checks](const std::wstring& pipe, const std::string& request, DWORD timeout) {
        checks.expect(pipe == L"isolated-meters" && timeout <= 150,
            "Meters require their independent, short-deadline endpoint");
        auto response = parseObject(request);
        checks.expect(response.GetNamedString(L"command") == L"meter-levels",
            "Meters must not request full diagnostics");
        response.SetNamedValue(L"hostSession", JsonValue::CreateStringValue(L"meter-test"));
        response.SetNamedValue(L"status", JsonValue::CreateStringValue(L"ok"));
        response.SetNamedValue(L"inputPeak", JsonValue::CreateNumberValue(.75));
        return winrt::to_string(response.Stringify());
    };

    blockedCommand = live->requestAsync("telemetry");
    commandEntered.get_future().wait();
    meterRead = std::async(std::launch::async, [live] {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        return winrt::to_string(live->meterLevelsAsync().get());
    });

    const bool independent = meterRead.wait_for(std::chrono::milliseconds(250)) == std::future_status::ready;
    released = true;
    releaseCommand.set_value();
    blockedCommand.get();
    blockedCommand = nullptr;

    REQUIRE(independent);
    const auto meterPayload = meterRead.get();
    checks.verify();
    REQUIRE(extractNumber(meterPayload, "inputPeak") == .75);

    live->close();
    REQUIRE(WaitForSingleObject(live->meters->stop.get(), 0) == WAIT_OBJECT_0);
}

inline void runBoundedCommandQueueScenario()
{
    using namespace lightHostModern::ipc;
    auto bounded = std::make_shared<ClientState>();
    std::promise<void> entered, release;
    auto released = release.get_future().share();
    bool releaseSet = false;
    winrt::Windows::Foundation::IAsyncOperation<winrt::hstring> first{nullptr};
    std::vector<winrt::Windows::Foundation::IAsyncOperation<winrt::hstring>> queued;

    struct Cleanup
    {
        std::shared_ptr<ClientState>& bounded;
        std::promise<void>& release;
        bool& releaseSet;
        winrt::Windows::Foundation::IAsyncOperation<winrt::hstring>& first;
        std::vector<winrt::Windows::Foundation::IAsyncOperation<winrt::hstring>>& queued;

        ~Cleanup()
        {
            if (bounded)
                bounded->close();
            if (!releaseSet)
            {
                releaseSet = true;
                release.set_value();
            }
            if (first)
            {
                try { first.get(); } catch (...) {}
            }
            for (auto& item : queued)
            {
                if (item)
                {
                    try { item.get(); } catch (...) {}
                }
            }
        }
    } cleanup{bounded, release, releaseSet, first, queued};

    bounded->transport = [&](const std::wstring&, const std::string&, DWORD) {
        entered.set_value();
        released.wait();
        return std::string{};
    };

    first = requestAsync(bounded, L"fake", "snapshot");
    entered.get_future().wait();
    for (size_t i = 1; i < ClientState::maximumQueuedRequests; ++i)
        queued.push_back(requestAsync(bounded, L"fake", "snapshot"));

    REQUIRE(extractString(winrt::to_string(requestAsync(bounded, L"fake", "snapshot").get()), "code") == "transport_capacity");

    bounded->close();
    releaseSet = true;
    release.set_value();
    first.get();
    first = nullptr;
    for (auto& item : queued)
    {
        item.get();
        item = nullptr;
    }

    REQUIRE(bounded->queuedRequests == 0);
    REQUIRE(bounded->queuedBytes == 0);
}
