#include "HostTransport.h"
#include "ScenarioRunner.h"

using namespace lightHostModern::ipc;

static std::string reply(const std::string& wire, const wchar_t* status, const wchar_t* session = L"host-one")
{
    auto response = parseObject(wire);
    response.SetNamedValue(L"status", JsonValue::CreateStringValue(status));
    response.SetNamedValue(L"hostSession", JsonValue::CreateStringValue(session));
    return winrt::to_string(response.Stringify());
}

int main(int argc, char** argv)
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    scenarios::Runner tests;
    using scenarios::require;
    if (argc == 2)
    {
        tests.run("A genuine host snapshot and guarded hello use the connected peer", [&] {
            const std::wstring pipe = winrt::to_hstring(argv[1]).c_str();
            auto state = std::make_shared<ClientState>();
            std::shared_ptr<const PipePeer> peer;
            const auto snapshot = winrt::to_string(requestAsync(state, pipe, "snapshot-manifest", 5000, {}, &peer).get());
            require(peer && matchesReportedPeer(*peer, extractNumber(snapshot, "hostPid"), extractString(snapshot, "hostCreated")),
                "Snapshot did not match the connected host");
            const auto reply = winrt::to_string(requestAsync(state, pipe, "hello", 5000, peer).get());
            require(extractString(reply, "status") == "ok"
                && extractString(reply, "hostSession") == extractString(snapshot, "hostSession"), "Guarded hello lost the original host");
            const auto wrong = std::make_shared<const PipePeer>(peer->pid, peer->created + 1, nullptr);
            const auto rejected = winrt::to_string(requestAsync(state, pipe, "hello", 5000, wrong).get());
            require(extractString(rejected, "code") == "process_mismatch", "A stale creation identity allowed a guarded request");
        });
        return tests.result();
    }
    tests.run("acceptance is followed by status queries, with no mutation replay", [] {
        auto state = std::make_shared<ClientState>();
        int effects = 0, queries = 0;
        std::string operationId;
        state->transport = [&](const auto&, const std::string& wire, DWORD) {
            const auto command = extractString(wire, "command");
            if (command == "hello") return reply(wire, L"ok");
            auto result = parseObject(reply(wire, L"operation"));
            if (command == "duplicate-plugin")
            {
                ++effects; operationId = extractString(wire, "id");
                result.SetNamedValue(L"operationState", JsonValue::CreateStringValue(L"queued"));
            }
            else
            {
                require(command == "operation-status", "Transport repeated a mutation");
                require(extractArray(wire, "args").GetStringAt(0) == winrt::to_hstring(operationId), "Lookup lost original request ID");
                ++queries;
                result.SetNamedValue(L"operationState", JsonValue::CreateStringValue(queries == 1 ? L"running" : L"completed"));
                result.SetNamedValue(L"result", parseObject(reply(wire, L"ok")));
            }
            return winrt::to_string(result.Stringify());
        };
        auto result = winrt::to_string(requestAsync(state, L"simulated", "duplicate-plugin:instance").get());
        require(extractString(result, "status") == "ok" && effects == 1 && queries == 2, "Late operation did not complete exactly once");
        require(state->pending.empty(), "Completed request remained pending");
    });
    tests.run("lost acknowledgement is reconciled after reconnection", [] {
        auto state = std::make_shared<ClientState>();
        state->hostSession = "host-one";
        int effects = 0, queries = 0;
        state->transport = [&](const auto&, const std::string& wire, DWORD) {
            const auto command = extractString(wire, "command");
            if (command == "remove-plugin") { ++effects; return std::string{}; }
            if (command == "operation-status") { ++queries; return reply(wire, L"ok"); }
            require(command == "snapshot", "Unexpected automatic mutation replay");
            return reply(wire, L"online");
        };
        require(requestAsync(state, L"simulated", "remove-plugin:instance").get().empty(), "Unknown result fabricated success");
        requestAsync(state, L"simulated", "snapshot").get();
        require(effects == 1 && queries == 1 && state->takeLateResults().size() == 1, "Pending operation was not reconciled");
    });
    tests.run("a restarted host cannot authorize replay of a lost operation", [] {
        auto state = std::make_shared<ClientState>();
        state->hostSession = "host-one";
        int effects = 0;
        state->transport = [&](const auto&, const std::string& wire, DWORD) {
            const auto command = extractString(wire, "command");
            if (command == "add-known-plugin") { ++effects; return std::string{}; }
            if (command == "operation-status")
            {
                require(extractArray(wire, "args").GetStringAt(1) == L"host-one", "Lookup used the restarted session");
                auto result = parseObject(reply(wire, L"error", L"host-two"));
                result.SetNamedValue(L"code", JsonValue::CreateStringValue(L"host_restarted"));
                return winrt::to_string(result.Stringify());
            }
            return reply(wire, L"online", L"host-two");
        };
        requestAsync(state, L"simulated", "add-known-plugin:0").get();
        requestAsync(state, L"simulated", "snapshot").get();
        const auto late = state->takeLateResults();
        require(effects == 1 && late.size() == 1 && extractString(late.front(), "code") == "host_restarted", "Restart silently repeated an action");
        require(state->hostSession == "host-two", "Snapshot did not establish the new session");
    });
    tests.run("quit refusal is terminal and a later user request can succeed", [] {
        int quits = 0;
        const auto makeTransport = [&] {
            auto state = std::make_shared<ClientState>();
            state->transport = [&](const auto&, const std::string& wire, DWORD) {
                const auto command = extractString(wire, "command");
                if (command == "hello") return reply(wire, L"ok");
                require(command == "quit-host", "Unexpected transport command");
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
        require(quitOutcome(*state, response, false) == QuitOutcome::refused
            && extractString(response, "code") == "session_capture_failed" && quits == 1,
            "A refused quit was treated as a close");
        state = makeTransport();
        response = winrt::to_string(requestAsync(state, L"simulated", "quit-host").get());
        require(quitOutcome(*state, response, false) == QuitOutcome::completed && quits == 2,
            "A successful manual retry did not confirm quit");
    });
    tests.run("delayed quit uses the original request after the connection drops", [] {
        auto state = std::make_shared<ClientState>();
        state->hostSession = "host-one";
        int quits = 0, queries = 0;
        std::string originalId;
        state->transport = [&](const auto&, const std::string& wire, DWORD) {
            const auto command = extractString(wire, "command");
            if (command == "hello") return reply(wire, L"ok");
            if (command == "quit-host")
            {
                ++quits;
                originalId = extractString(wire, "id");
                auto pending = parseObject(reply(wire, L"operation"));
                pending.SetNamedValue(L"operationState", JsonValue::CreateStringValue(L"queued"));
                return winrt::to_string(pending.Stringify());
            }
            require(command == "operation-status"
                && extractArray(wire, "args").GetStringAt(0) == winrt::to_hstring(originalId), "Quit lookup lost its original ID");
            if (++queries == 1) return std::string{};
            auto result = parseObject(reply(wire, L"operation"));
            result.SetNamedValue(L"operationState", JsonValue::CreateStringValue(queries == 2 ? L"running" : L"completed"));
            result.SetNamedValue(L"result", parseObject(reply(wire, L"ok")));
            return winrt::to_string(result.Stringify());
        };
        auto response = winrt::to_string(requestAsync(state, L"simulated", "quit-host").get());
        require(quitOutcome(*state, response, false) == QuitOutcome::pending, "A lost result closed the window prematurely");
        requestAsync(state, L"simulated", "hello").get();
        require(quitOutcome(*state, response, false) == QuitOutcome::pending, "A running quit was treated as terminal");
        requestAsync(state, L"simulated", "hello").get();
        require(quitOutcome(*state, response, false) == QuitOutcome::completed && quits == 1 && queries == 3,
            "Reconciliation did not complete the original quit exactly once");
    });
    tests.run("a disconnect confirms quit only with a terminal result or a known host exit", [] {
        auto state = std::make_shared<ClientState>();
        std::string response;
        require(quitOutcome(*state, response, false) == QuitOutcome::refused, "Unsent quit was treated as pending");
        state->pending.push_back({"quit", "host-one"});
        require(quitOutcome(*state, response, false) == QuitOutcome::pending, "Disconnect fabricated completion");
        require(quitOutcome(*state, response, true) == QuitOutcome::completed, "Known host exit did not confirm shutdown");
        response = transportError("host_restarted", "The host changed");
        require(quitOutcome(*state, response, true) == QuitOutcome::refused, "An old process exit overrode a new host's reply");
    });
    tests.run("an update snapshot must match its pipe server PID and creation identity", [] {
        const auto pid = GetCurrentProcessId();
        const auto creation = lightHostModern::processCreationTime(GetCurrentProcess());
        const PipePeer peer(pid, creation, nullptr);
        require(creation > 0 && matchesReportedPeer(peer, pid, std::to_string(creation))
            && !matchesReportedPeer(peer, pid + 1, std::to_string(creation))
            && !matchesReportedPeer(peer, pid, std::to_string(creation + 1))
            && !matchesReportedPeer(peer, pid, ""), "An unbound snapshot could authorize the update");
        const PipePeer refreshed(pid, creation, nullptr), different(pid, creation + 1, nullptr);
        require(samePeer(peer, refreshed) && !samePeer(peer, different), "A new process was mistaken for the original peer");
    });
    return tests.result();
}
