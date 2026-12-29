#include "IpcOperation.h"
#include "IpcPipe.h"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>

TEST_CASE("IPC operation and lifetime gate semantics", "[ipc][unit]")
{
    using namespace lightHostModern::ipc;
    using namespace std::chrono_literals;

    auto operation = std::make_shared<Operation<int>>();
    auto late = [operation] { operation->execute([] { return 42; }); };
    REQUIRE_FALSE(operation->waitFor(1ms).has_value());
    late();
    REQUIRE(operation->waitFor(1ms) == 42);

    int calls = 0;
    operation->execute([&] { ++calls; return 7; });
    REQUIRE(calls == 0);

    auto cancelled = std::make_shared<Operation<int>>();
    cancelled->cancelPending();
    cancelled->execute([&] { ++calls; return 1; });
    REQUIRE(calls == 0);
    REQUIRE_FALSE(cancelled->waitFor(1ms).has_value());

    struct Owner { int calls = 0; } owner;
    auto gate = std::make_shared<LifetimeGate<Owner>>(owner);
    auto queued = [gate] { gate->invoke([](Owner& target) { ++target.calls; }); };
    queued();
    gate->close();
    queued();
    REQUIRE(owner.calls == 1);

    auto running = std::make_shared<Operation<int>>();
    std::promise<void> started, finish;
    auto ready = finish.get_future();
    std::thread worker([&] {
        running->execute([&] {
            started.set_value();
            ready.wait();
            return 9;
        });
    });
    started.get_future().wait();
    running->cancelPending();
    finish.set_value();
    worker.join();
    REQUIRE(running->waitFor(10ms) == 9);

    Operation<int> throwing;
    throwing.execute([]() -> int { throw std::runtime_error("command failed"); });
    REQUIRE_THROWS_AS(throwing.waitFor(1ms), std::runtime_error);
}

TEST_CASE("Named pipe overlapped message transport and cancellation", "[ipc][unit]")
{
    using namespace lightHostModern::ipc;
    using namespace std::chrono_literals;

    const auto name = L"\\\\.\\pipe\\LightHostModern-test-" + std::to_wstring(GetCurrentProcessId()) + L"-transport";
    Handle server(CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 4096, 4096, 1000, nullptr));
    REQUIRE(static_cast<bool>(server));

    StopEvent stop;
    auto connect = std::async(std::launch::async, [&] { return PipeIo(server.get(), stop.get(), 2000).connect(); });
    Handle client(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED, nullptr));
    REQUIRE(static_cast<bool>(client));
    REQUIRE(connect.get() == ERROR_SUCCESS);

    DWORD mode = PIPE_READMODE_MESSAGE;
    REQUIRE(SetNamedPipeHandleState(client.get(), &mode, nullptr, nullptr) != FALSE);

    std::string payload(300000, 'x');
    payload += u8" — português 日本語 🎵";
    auto send = std::async(std::launch::async, [&] { return PipeIo(client.get(), nullptr, 2000).write(payload); });
    std::string received;
    REQUIRE(PipeIo(server.get(), stop.get(), 2000).read(received) == ERROR_SUCCESS);
    REQUIRE(send.get() == ERROR_SUCCESS);
    REQUIRE(received == payload);

    REQUIRE(PipeIo(client.get(), nullptr, 100).write(std::string(maxMessageBytes + 1, 'x')) == ERROR_BUFFER_OVERFLOW);
    REQUIRE(PipeIo(server.get(), stop.get(), 20).read(received) == ERROR_TIMEOUT);

    auto pending = std::async(std::launch::async, [&] { return PipeIo(server.get(), stop.get(), 10000).read(received); });
    stop.signal();
    REQUIRE(pending.wait_for(1s) == std::future_status::ready);
    REQUIRE(pending.get() == ERROR_OPERATION_ABORTED);

    DisconnectNamedPipe(server.get());
    REQUIRE(PipeIo(client.get(), nullptr, 100).read(received) != ERROR_SUCCESS);

    StopEvent connectStop;
    auto idle = std::async(std::launch::async, [&] { return PipeIo(server.get(), connectStop.get(), 10000).connect(); });
    connectStop.signal();
    REQUIRE(idle.wait_for(1s) == std::future_status::ready);
    REQUIRE(idle.get() == ERROR_OPERATION_ABORTED);
}
