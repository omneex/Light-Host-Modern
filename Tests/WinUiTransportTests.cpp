#include "HostTransport.h"
#include "Harness/WinRtTestInit.h"
#include <catch2/catch_test_macros.hpp>
#include <future>
#include <stdexcept>
#include <vector>
#include "WinUiStateScenarios.h"
#include "UiCoordinationScenarios.h"

LIGHTHOST_REGISTER_WINRT_LISTENER();

using namespace lightHostModern::ipc;

TEST_CASE("Windows JSON parser decodes Unicode, exponents, nested delimiters, and typed arrays",
          "[winui-transport][json][unit]")
{
    const auto document =
        R"({"diagnostics":{"deviceName":"\u65e5\u672c [x] } : \"z\"","cpuUsagePercent":1e-3},"activePlugins":[{"name":"[a]}"}],"flags":[true,false]})";
    const auto expectedDeviceName = winrt::to_string(L"\u65e5\u672c [x] } : \"z\"");
    const std::vector<bool> expectedFlags{true, false};

    REQUIRE(extractString(document, "deviceName") == expectedDeviceName);
    REQUIRE(extractNumber(document, "cpuUsagePercent") == 0.001);
    REQUIRE(extractArray(document, "activePlugins").Size() == 1);
    REQUIRE(extractBoolArray(document, "flags") == expectedFlags);
    REQUIRE(extractString("{malformed", "status", "fallback") == "fallback");

    auto ids = extractArray(encodeRequest("swap-plugin-with:first:second", L"test"), "args");
    REQUIRE(ids.Size() == 2);
    REQUIRE(ids.GetStringAt(0) == L"first");
    REQUIRE(ids.GetStringAt(1) == L"second");
}

TEST_CASE("Async named-pipe transport enforces FIFO order, large responses, timeout, and cancellation",
          "[winui-transport][pipe][unit]")
{
    const auto name = L"\\\\.\\pipe\\LightHostModern-ui-test-" + std::to_wstring(GetCurrentProcessId());
    Handle server(CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 1, 4096, 4096, 1000, nullptr));
    REQUIRE(static_cast<bool>(server));

    auto state = std::make_shared<ClientState>();
    state->hostSession = "fake-session";

    std::promise<void> cancellationReady;
    std::future<void> worker;

    struct Cleanup
    {
        Handle& server;
        std::shared_ptr<ClientState>& state;
        std::future<void>& worker;

        ~Cleanup()
        {
            if (state)
                state->close();
            if (server)
                CancelIoEx(server.get(), nullptr);
            if (worker.valid())
            {
                try { worker.get(); } catch (...) {}
            }
        }
    } cleanup{server, state, worker};

    worker = std::async(std::launch::async, [&] {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        auto workerRequire = [](bool condition, const char* message) {
            if (!condition)
                throw std::runtime_error(message);
        };
        const char* commands[] = {"set-input-channel", "snapshot", "remove-plugin", "operation-status", "snapshot"};
        for (int i = 0; i < 5; ++i)
        {
            PipeIo io(server.get(), nullptr, 5000);
            workerRequire(io.connect() == ERROR_SUCCESS, "accept UI transport");
            std::string request;
            workerRequire(io.read(request) == ERROR_SUCCESS, "read versioned UI request");
            workerRequire(extractString(request, "command") == commands[i],
                "commands must arrive in FIFO order without automatic mutation resend");
            workerRequire(extractNumber(request, "version") == protocolVersion, "request version");
            if (i == 2 || i == 4)
            {
                if (i == 2)
                {
                    workerRequire(extractArray(request, "args").GetStringAt(0) == L"0123456789abcdef0123456789abcdef",
                        "mutation retains instance ID");
                }
                if (i == 4)
                    cancellationReady.set_value();
                std::string receipt;
                workerRequire(io.read(receipt) != ERROR_SUCCESS,
                    "timed out or cancelled client must disconnect without resending");
                DisconnectNamedPipe(server.get());
                continue;
            }
            if (i == 0)
            {
                auto args = extractArray(request, "args");
                workerRequire(args.GetNumberAt(0) == 31 && args.GetBooleanAt(1), "typed UI command arguments");
            }
            auto response = parseObject(request);
            response.SetNamedValue(L"status", JsonValue::CreateStringValue(L"ok"));
            response.SetNamedValue(L"hostSession", JsonValue::CreateStringValue(L"fake-session"));
            response.SetNamedValue(L"large", JsonValue::CreateStringValue(std::wstring(300000, L'x')));
            workerRequire(io.write(winrt::to_string(response.Stringify())) == ERROR_SUCCESS, "large response");
            std::string receipt;
            workerRequire(io.read(receipt) == ERROR_SUCCESS && receipt == "received",
                "client must acknowledge complete response");
            DisconnectNamedPipe(server.get());
        }
    });

    auto first = requestAsync(state, name, "set-input-channel:31:1");
    auto second = requestAsync(state, name, "snapshot");
    REQUIRE(extractString(winrt::to_string(first.get()), "status") == "ok");
    REQUIRE(extractString(winrt::to_string(second.get()), "large").size() == 300000);
    REQUIRE(requestAsync(state, name, "remove-plugin:0123456789abcdef0123456789abcdef", 100).get().empty());

    auto pending = requestAsync(state, name, "snapshot");
    REQUIRE(cancellationReady.get_future().wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    state->close();
    REQUIRE(pending.get().empty());

    worker.get();
    REQUIRE(requestAsync(state, name, "snapshot").get().empty());
}

TEST_CASE("Paged snapshots adopt 100/500/1000 rows, oversized catalogs, and reject stale or corrupt pages",
          "[winui-transport][state][unit]")
{
    runPagedSnapshotAdoptionScenario();
}

TEST_CASE("Structural events and host restarts invalidate stale sessions until snapshot reconnect",
          "[winui-transport][state][unit]")
{
    runEventSessionLifecycleScenario();
}

TEST_CASE("Meter transport stays independent of blocked control commands and stops on close",
          "[winui-transport][meters][unit]")
{
    runIndependentMeterTransportScenario();
}

TEST_CASE("Command queue enforces capacity while blocked and releases reservations on shutdown",
          "[winui-transport][queue][unit]")
{
    runBoundedCommandQueueScenario();
}

TEST_CASE("DialogLease enforces per-window modal exclusivity and EditRevision retains newer edits",
          "[winui-transport][ui-coordination][unit]")
{
    runDialogLeaseAndEditRevisionScenario();
}

TEST_CASE("IntentAdmission coalesces within unsent segments around barriers and bounds capacity",
          "[winui-transport][ui-coordination][unit]")
{
    runIntentAdmissionScenario();
}

TEST_CASE("GainDeltas preserves in-flight updates, batches at 1024 lanes, and clears on profile transition",
          "[winui-transport][ui-coordination][unit]")
{
    runGainDeltasScenario();
}

TEST_CASE("Audio intents stay bound to their device and backend across selection changes",
          "[winui-transport][ui-coordination][unit]")
{
    runAudioIntentDeviceGuardScenario();
}

TEST_CASE("Queued request deadlines include FIFO wait time without leaking capacity",
          "[winui-transport][queue][unit]")
{
    runQueuedDeadlineScenario();
}
