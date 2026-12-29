#include "HostTransport.h"
#include "Harness/WinRtTestInit.h"
#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/internal/catch_clara.hpp>

LIGHTHOST_REGISTER_WINRT_LISTENER();

using namespace lightHostModern::ipc;

namespace
{
std::string livePipeOption;

std::string reply(const std::string& wire, const wchar_t* status, const wchar_t* session = L"host-one")
{
    auto response = parseObject(wire);
    response.SetNamedValue(L"status", JsonValue::CreateStringValue(status));
    response.SetNamedValue(L"hostSession", JsonValue::CreateStringValue(session));
    return winrt::to_string(response.Stringify());
}
}

TEST_CASE("Acceptance is followed by status queries with no mutation replay",
          "[late-transport][unit]")
{
    auto state = std::make_shared<ClientState>();
    lightHostModern::tests::CallbackChecks checks;
    int effects = 0;
    int queries = 0;
    std::string operationId;
    state->transport = [&](const auto&, const std::string& wire, DWORD) {
        const auto command = extractString(wire, "command");
        if (command == "hello")
            return reply(wire, L"ok");
        auto result = parseObject(reply(wire, L"operation"));
        if (command == "duplicate-plugin")
        {
            ++effects;
            operationId = extractString(wire, "id");
            result.SetNamedValue(L"operationState", JsonValue::CreateStringValue(L"queued"));
        }
        else
        {
            checks.expect(command == "operation-status", "Transport repeated a mutation");
            checks.expect(extractArray(wire, "args").GetStringAt(0) == winrt::to_hstring(operationId),
                "Lookup lost original request ID");
            ++queries;
            result.SetNamedValue(L"operationState",
                JsonValue::CreateStringValue(queries == 1 ? L"running" : L"completed"));
            result.SetNamedValue(L"result", parseObject(reply(wire, L"ok")));
        }
        return winrt::to_string(result.Stringify());
    };

    const auto result = winrt::to_string(requestAsync(state, L"simulated", "duplicate-plugin:instance").get());
    checks.verify();
    REQUIRE(extractString(result, "status") == "ok");
    REQUIRE(effects == 1);
    REQUIRE(queries == 2);
    REQUIRE(state->pending.empty());
}

TEST_CASE("Lost acknowledgement is reconciled after reconnection",
          "[late-transport][unit]")
{
    auto state = std::make_shared<ClientState>();
    state->hostSession = "host-one";
    lightHostModern::tests::CallbackChecks checks;
    int effects = 0;
    int queries = 0;
    state->transport = [&](const auto&, const std::string& wire, DWORD) {
        const auto command = extractString(wire, "command");
        if (command == "remove-plugin")
        {
            ++effects;
            return std::string{};
        }
        if (command == "operation-status")
        {
            ++queries;
            return reply(wire, L"ok");
        }
        checks.expect(command == "snapshot", "Unexpected automatic mutation replay");
        return reply(wire, L"online");
    };

    REQUIRE(requestAsync(state, L"simulated", "remove-plugin:instance").get().empty());
    requestAsync(state, L"simulated", "snapshot").get();
    checks.verify();
    REQUIRE(effects == 1);
    REQUIRE(queries == 1);
    REQUIRE(state->takeLateResults().size() == 1);
}

TEST_CASE("Restarted host cannot authorize replay of a lost operation",
          "[late-transport][unit]")
{
    auto state = std::make_shared<ClientState>();
    state->hostSession = "host-one";
    lightHostModern::tests::CallbackChecks checks;
    int effects = 0;
    state->transport = [&](const auto&, const std::string& wire, DWORD) {
        const auto command = extractString(wire, "command");
        if (command == "add-known-plugin")
        {
            ++effects;
            return std::string{};
        }
        if (command == "operation-status")
        {
            checks.expect(extractArray(wire, "args").GetStringAt(1) == L"host-one",
                "Lookup used the restarted session");
            auto result = parseObject(reply(wire, L"error", L"host-two"));
            result.SetNamedValue(L"code", JsonValue::CreateStringValue(L"host_restarted"));
            return winrt::to_string(result.Stringify());
        }
        return reply(wire, L"online", L"host-two");
    };

    requestAsync(state, L"simulated", "add-known-plugin:0").get();
    requestAsync(state, L"simulated", "snapshot").get();
    checks.verify();
    const auto late = state->takeLateResults();
    REQUIRE(effects == 1);
    REQUIRE(late.size() == 1);
    REQUIRE(extractString(late.front(), "code") == "host_restarted");
    REQUIRE(state->hostSession == "host-two");
}

TEST_CASE("Quit refusal is terminal and a later user request can succeed",
          "[late-transport][unit]")
{
    lightHostModern::tests::CallbackChecks checks;
    int quits = 0;
    const auto makeTransport = [&] {
        auto state = std::make_shared<ClientState>();
        state->transport = [&](const auto&, const std::string& wire, DWORD) {
            const auto command = extractString(wire, "command");
            if (command == "hello")
                return reply(wire, L"ok");
            checks.expect(command == "quit-host", "Unexpected transport command");
            if (++quits == 1)
            {
                auto failure = parseObject(reply(wire, L"error"));
                failure.SetNamedValue(L"code", JsonValue::CreateStringValue(L"session_capture_failed"));
                return winrt::to_string(failure.Stringify());
            }
            return reply(wire, L"ok");
        };
        return state;
    };

    auto state = makeTransport();
    auto response = winrt::to_string(requestAsync(state, L"simulated", "quit-host").get());
    checks.verify();
    REQUIRE(quitOutcome(*state, response, false) == QuitOutcome::refused);
    REQUIRE(extractString(response, "code") == "session_capture_failed");
    REQUIRE(quits == 1);

    state = makeTransport();
    response = winrt::to_string(requestAsync(state, L"simulated", "quit-host").get());
    checks.verify();
    REQUIRE(quitOutcome(*state, response, false) == QuitOutcome::completed);
    REQUIRE(quits == 2);
}

TEST_CASE("Delayed quit uses the original request after the connection drops",
          "[late-transport][unit]")
{
    auto state = std::make_shared<ClientState>();
    state->hostSession = "host-one";
    lightHostModern::tests::CallbackChecks checks;
    int quits = 0;
    int queries = 0;
    std::string originalId;
    state->transport = [&](const auto&, const std::string& wire, DWORD) {
        const auto command = extractString(wire, "command");
        if (command == "hello")
            return reply(wire, L"ok");
        if (command == "quit-host")
        {
            ++quits;
            originalId = extractString(wire, "id");
            auto pending = parseObject(reply(wire, L"operation"));
            pending.SetNamedValue(L"operationState", JsonValue::CreateStringValue(L"queued"));
            return winrt::to_string(pending.Stringify());
        }
        checks.expect(command == "operation-status"
            && extractArray(wire, "args").GetStringAt(0) == winrt::to_hstring(originalId),
            "Quit lookup lost its original ID");
        if (++queries == 1)
            return std::string{};
        auto result = parseObject(reply(wire, L"operation"));
        result.SetNamedValue(L"operationState",
            JsonValue::CreateStringValue(queries == 2 ? L"running" : L"completed"));
        result.SetNamedValue(L"result", parseObject(reply(wire, L"ok")));
        return winrt::to_string(result.Stringify());
    };

    auto response = winrt::to_string(requestAsync(state, L"simulated", "quit-host").get());
    checks.verify();
    REQUIRE(quitOutcome(*state, response, false) == QuitOutcome::pending);

    requestAsync(state, L"simulated", "hello").get();
    checks.verify();
    REQUIRE(quitOutcome(*state, response, false) == QuitOutcome::pending);

    requestAsync(state, L"simulated", "hello").get();
    checks.verify();
    REQUIRE(quitOutcome(*state, response, false) == QuitOutcome::completed);
    REQUIRE(quits == 1);
    REQUIRE(queries == 3);
}

TEST_CASE("Disconnect confirms quit only with a terminal result or a known host exit",
          "[late-transport][unit]")
{
    auto state = std::make_shared<ClientState>();
    std::string response;
    REQUIRE(quitOutcome(*state, response, false) == QuitOutcome::refused);

    state->pending.push_back({"quit", "host-one"});
    REQUIRE(quitOutcome(*state, response, false) == QuitOutcome::pending);
    REQUIRE(quitOutcome(*state, response, true) == QuitOutcome::completed);

    response = transportError("host_restarted", "The host changed");
    REQUIRE(quitOutcome(*state, response, true) == QuitOutcome::refused);
}

TEST_CASE("Update snapshot must match its pipe server PID and creation identity",
          "[late-transport][unit]")
{
    const auto pid = GetCurrentProcessId();
    const auto creation = lightHostModern::processCreationTime(GetCurrentProcess());
    const PipePeer peer(pid, creation, nullptr);
    REQUIRE(creation > 0);
    REQUIRE(matchesReportedPeer(peer, pid, std::to_string(creation)));
    REQUIRE_FALSE(matchesReportedPeer(peer, pid + 1, std::to_string(creation)));
    REQUIRE_FALSE(matchesReportedPeer(peer, pid, std::to_string(creation + 1)));
    REQUIRE_FALSE(matchesReportedPeer(peer, pid, ""));

    const PipePeer refreshed(pid, creation, nullptr);
    const PipePeer different(pid, creation + 1, nullptr);
    REQUIRE(samePeer(peer, refreshed));
    REQUIRE_FALSE(samePeer(peer, different));
}

TEST_CASE("Genuine host snapshot and guarded hello match the connected pipe peer",
          "[.live-pipe][late-transport]")
{
    REQUIRE_FALSE(livePipeOption.empty());
    const std::wstring pipe = winrt::to_hstring(livePipeOption).c_str();
    auto state = std::make_shared<ClientState>();
    std::shared_ptr<const PipePeer> peer;
    const auto snapshot = winrt::to_string(requestAsync(state, pipe, "snapshot-manifest", 5000, {}, &peer).get());
    REQUIRE(peer);
    REQUIRE(matchesReportedPeer(*peer, extractNumber(snapshot, "hostPid"), extractString(snapshot, "hostCreated")));

    const auto replyPayload = winrt::to_string(requestAsync(state, pipe, "hello", 5000, peer).get());
    REQUIRE(extractString(replyPayload, "status") == "ok");
    REQUIRE(extractString(replyPayload, "hostSession") == extractString(snapshot, "hostSession"));

    const auto wrong = std::make_shared<const PipePeer>(peer->pid, peer->created + 1, nullptr);
    const auto rejected = winrt::to_string(requestAsync(state, pipe, "hello", 5000, wrong).get());
    REQUIRE(extractString(rejected, "code") == "process_mismatch");
}

int main(int argc, char* argv[])
{
    Catch::Session session;
    auto cli = session.cli()
        | Catch::Clara::Opt(livePipeOption, "pipe-name")
            ["--pipe"]
            ("Named pipe for the opt-in live-pipe peer identity test");
    session.cli(cli);

    const int parseResult = session.applyCommandLine(argc, argv);
    if (parseResult != 0)
        return parseResult;

    if (!livePipeOption.empty()
        && session.configData().testsOrTags.empty()
        && !session.configData().listTests
        && !session.configData().listTags
        && !session.configData().showHelp)
    {
        session.configData().testsOrTags.emplace_back("[.live-pipe]");
    }

    return session.run();
}
