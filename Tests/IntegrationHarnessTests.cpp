#include "Harness/IntegrationHarness.h"
#include "BoundedInput.h"
#include "IpcPipe.h"
#include "RuntimeProfile.h"
#include "UpdateContract.h"
#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <shellapi.h>
#include <winioctl.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace lightHostModern::tests::harness;

namespace
{
std::filesystem::path currentTestExecutable()
{
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    buffer.resize(length);
    return std::filesystem::path(std::move(buffer));
}

std::wstring uniqueTestPipeName(std::wstring_view suffix)
{
    static std::atomic<unsigned> sequence{0};
    return LR"(\\.\pipe\LightHostModern-harness-test-)"
        + std::to_wstring(GetCurrentProcessId())
        + L"-" + std::to_wstring(++sequence)
        + L"-" + std::wstring(suffix);
}

struct TempWorkspace
{
    std::filesystem::path path;

    TempWorkspace()
    {
        const juce::Uuid uuid;
        path = std::filesystem::temp_directory_path()
            / (L"lhm-harness-unit-" + std::wstring(uuid.toString().toWideCharPointer()));
        std::filesystem::create_directories(path);
    }

    ~TempWorkspace()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

struct LocalPipeServerHandle
{
    HANDLE handle = INVALID_HANDLE_VALUE;
    explicit LocalPipeServerHandle(HANDLE h = INVALID_HANDLE_VALUE) noexcept : handle(h) {}
    ~LocalPipeServerHandle()
    {
        if (handle != INVALID_HANDLE_VALUE && handle != nullptr)
            CloseHandle(handle);
    }
    LocalPipeServerHandle(const LocalPipeServerHandle&) = delete;
    LocalPipeServerHandle& operator=(const LocalPipeServerHandle&) = delete;
};

int runFakeHost(const std::vector<std::wstring>& args)
{
    bool exitEarly = false;
    bool ignoreQuit = false;
    for (const auto& arg : args)
    {
        if (arg == L"--exit-early")
            exitEarly = true;
        else if (arg == L"--ignore-quit")
            ignoreQuit = true;
    }

    if (exitEarly)
        return 42;

    const auto profile = lightHostModern::RuntimeProfile::parse(
        args,
        std::filesystem::path(lightHostModern::RuntimeProfile::environment(L"LOCALAPPDATA")));
    if (!profile.test)
        return 43;

    profile.createDirectories();
    const auto pipeName = profile.pipeName();
    const auto session = juce::Uuid().toString();

    auto* info = new juce::DynamicObject();
    info->setProperty("profile", juce::String(profile.name.c_str()));
    info->setProperty("pipe", juce::String(pipeName.c_str()));
    info->setProperty("pid", static_cast<int>(GetCurrentProcessId()));
    info->setProperty("audioInitiallySuspended", true);
    const auto metaFile = profile.directory / L"profile.json";
    juce::File(juce::String(metaFile.c_str())).replaceWithText(juce::JSON::toString(juce::var(info), true));

    bool running = true;
    while (running)
    {
        lightHostModern::ipc::Handle pipe(CreateNamedPipeW(
            pipeName.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            4,
            64 * 1024,
            64 * 1024,
            1000,
            nullptr));
        if (!pipe)
            return 44;

        if (lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 15000).connect() != ERROR_SUCCESS)
            continue;

        std::string rawRequest;
        if (lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).read(rawRequest) != ERROR_SUCCESS)
        {
            DisconnectNamedPipe(pipe.get());
            continue;
        }

        const auto requestJson = lightHostModern::parseBoundedJson(
            juce::String::fromUTF8(rawRequest.data(), static_cast<int>(rawRequest.size())));
        const auto command = requestJson["command"].toString();
        const int version = static_cast<int>(requestJson["version"]);
        const auto id = requestJson["id"].toString();

        auto* reply = new juce::DynamicObject();
        reply->setProperty("version", version);
        reply->setProperty("id", id);
        reply->setProperty("hostSession", session);
        reply->setProperty("status", "ok");

        if (command == "snapshot")
        {
            auto* diagnostics = new juce::DynamicObject();
            diagnostics->setProperty("sampleRate", juce::var());
            diagnostics->setProperty("recoveryState", "suspended");
            reply->setProperty("diagnostics", juce::var(diagnostics));
            reply->setProperty("hostPid", static_cast<int>(GetCurrentProcessId()));
        }
        else if (command == "quit-host" && !ignoreQuit)
        {
            running = false;
        }

        const auto responseText = juce::JSON::toString(juce::var(reply), true).toStdString();
        if (lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).write(responseText) == ERROR_SUCCESS)
        {
            std::string receipt;
            lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).read(receipt);
        }
        DisconnectNamedPipe(pipe.get());
    }

    return 0;
}

std::optional<int> tryRunChildMode()
{
    int wargc = 0;
    auto** wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv)
        return std::nullopt;

    struct ArgvCleanup
    {
        wchar_t** argv;
        ~ArgvCleanup() { LocalFree(argv); }
    } cleanup{wargv};

    std::wstring role;
    std::vector<std::wstring> allArgs;
    allArgs.reserve(wargc > 1 ? static_cast<size_t>(wargc - 1) : 0);

    constexpr std::wstring_view prefix = L"--child-mode=";
    for (int i = 1; i < wargc; ++i)
    {
        const std::wstring arg = wargv[i];
        if (arg.rfind(prefix, 0) == 0)
            role = arg.substr(prefix.size());
        allArgs.push_back(arg);
    }

    if (role.empty())
        return std::nullopt;

    if (role == L"sleep")
    {
        Sleep(INFINITE);
        return 0;
    }
    if (role == L"fake-host")
        return runFakeHost(allArgs);

    return 95;
}

bool tryCreateJunction(const std::filesystem::path& link, const std::filesystem::path& target)
{
    std::error_code ec;
    if (!std::filesystem::create_directories(link, ec))
        return false;

    const std::wstring targetPath = target.wstring();
    const std::wstring substitute = L"\\??\\" + targetPath;
    struct ReparseHeader
    {
        DWORD tag;
        WORD length;
        WORD reserved;
        WORD substituteOffset;
        WORD substituteLength;
        WORD printOffset;
        WORD printLength;
    };
    const size_t payload = (substitute.size() + targetPath.size() + 2) * sizeof(wchar_t);
    std::vector<unsigned char> bytes(sizeof(ReparseHeader) + payload, 0);
    auto& header = *reinterpret_cast<ReparseHeader*>(bytes.data());
    header.tag = IO_REPARSE_TAG_MOUNT_POINT;
    header.length = static_cast<WORD>(payload + 8);
    header.substituteLength = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
    header.printOffset = header.substituteLength + static_cast<WORD>(sizeof(wchar_t));
    header.printLength = static_cast<WORD>(targetPath.size() * sizeof(wchar_t));
    std::memcpy(bytes.data() + sizeof(ReparseHeader), substitute.c_str(), (substitute.size() + 1) * sizeof(wchar_t));
    std::memcpy(bytes.data() + sizeof(ReparseHeader) + header.printOffset, targetPath.c_str(),
                (targetPath.size() + 1) * sizeof(wchar_t));

    const HANDLE handle = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;

    DWORD returned = 0;
    const BOOL ok = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, bytes.data(),
                                    static_cast<DWORD>(bytes.size()), nullptr, 0, &returned, nullptr);
    CloseHandle(handle);
    return ok != FALSE;
}
}

int main(int argc, char** argv)
{
    try
    {
        if (const auto childExit = tryRunChildMode())
            return *childExit;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "Child mode exception: %s\n", error.what());
        return 96;
    }
    catch (...)
    {
        std::fprintf(stderr, "Child mode unknown exception\n");
        return 97;
    }
    return Catch::Session().run(argc, argv);
}

TEST_CASE("NamedPipeIpcClient handles chunked Unicode payloads, version envelopes, receipts, and transient reconnects",
          "[harness][ipc][unit]")
{
    const auto pipeName = uniqueTestPipeName(L"chunked");
    std::atomic<int> receivedReceipts{0};
    std::string bigPayload(24 * 1024, 'a');
    bigPayload += u8" \u2014 portugu\u00eas \u65e5\u672c\u8a9e";

    // Delay pipe creation slightly on first connection attempt to cover ERROR_FILE_NOT_FOUND retries.
    std::thread server([&] {
        Sleep(60);
        for (int requestIndex = 0; requestIndex < 3; ++requestIndex)
        {
            lightHostModern::ipc::Handle pipe(CreateNamedPipeW(
                pipeName.c_str(),
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                1,
                64 * 1024,
                64 * 1024,
                1000,
                nullptr));
            if (!pipe)
                return;
            if (lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).connect() != ERROR_SUCCESS)
                return;

            std::string rawRequest;
            if (lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).read(rawRequest) != ERROR_SUCCESS)
                return;

            const auto req = lightHostModern::parseBoundedJson(
                juce::String::fromUTF8(rawRequest.data(), static_cast<int>(rawRequest.size())));
            auto* obj = new juce::DynamicObject();
            obj->setProperty("version", req["version"]);
            obj->setProperty("id", req["id"]);
            obj->setProperty("hostSession", "session-xyz");
            obj->setProperty("status", "ok");
            obj->setProperty("command", req["command"]);
            obj->setProperty("payload", juce::String::fromUTF8(bigPayload.data(), static_cast<int>(bigPayload.size())));

            const auto response = juce::JSON::toString(juce::var(obj), true).toStdString();
            if (lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).write(response) == ERROR_SUCCESS)
            {
                std::string receipt;
                if (lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).read(receipt) == ERROR_SUCCESS
                    && receipt == "received")
                {
                    ++receivedReceipts;
                }
            }
            DisconnectNamedPipe(pipe.get());
        }
    });

    for (const int version : {5, 4, 3})
    {
        RequestOptions opts;
        opts.protocolVersion = version;
        opts.session = "expected-session";
        opts.timeoutMs = 3000;
        const auto response = sendHostRequest(pipeName, "snapshot", {}, opts);
        REQUIRE(static_cast<int>(response["version"]) == version);
        REQUIRE(response["status"].toString() == "ok");
        REQUIRE(response["hostSession"].toString() == "session-xyz");
        const auto actualPayload = response["payload"].toString().toStdString();
        REQUIRE(actualPayload == bigPayload);
    }

    server.join();
    REQUIRE(receivedReceipts.load() == 3);

    const NamedPipeIpcClient wrapper(pipeName, "sess-1", 4);
    REQUIRE(wrapper.pipeName() == pipeName);
    REQUIRE(wrapper.eventsPipeName() == pipeName + L"-events");
    REQUIRE(wrapper.metersPipeName() == pipeName + L"-meters");
    REQUIRE(wrapper.session() == "sess-1");
    REQUIRE(wrapper.protocolVersion() == 4);
}

TEST_CASE("NamedPipeIpcClient enforces the 4 MiB guard, envelope validation, and timeout errors",
          "[harness][ipc][unit]")
{
    const auto nonExistentPipe = uniqueTestPipeName(L"missing");
    REQUIRE_THROWS_AS(PipeConnection::connect(nonExistentPipe, 60), PipeTimeoutError);

    const auto guardPipe = uniqueTestPipeName(L"guard");
    std::thread oversizedServer([&] {
        lightHostModern::ipc::Handle pipe(CreateNamedPipeW(
            guardPipe.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1,
            64 * 1024,
            64 * 1024,
            1000,
            nullptr));
        if (!pipe || lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).connect() != ERROR_SUCCESS)
            return;

        std::string req;
        lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).read(req);

        std::string oversized(maxIpcResponseBytes + 128, 'x');
        lightHostModern::ipc::PipeIo io(pipe.get(), nullptr, 5000);
        DWORD written = 0;
        OVERLAPPED op{};
        lightHostModern::ipc::Handle ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        op.hEvent = ev.get();
        if (!WriteFile(pipe.get(), oversized.data(), static_cast<DWORD>(oversized.size()), &written, &op))
        {
            if (GetLastError() == ERROR_IO_PENDING)
            {
                WaitForSingleObject(ev.get(), 5000);
                GetOverlappedResult(pipe.get(), &op, &written, FALSE);
            }
        }
        std::string clientClosed;
        lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 2000).read(clientClosed);
        DisconnectNamedPipe(pipe.get());
    });

    {
        auto conn = PipeConnection::connect(guardPipe, 3000);
        conn.writeMessage("{\"version\":5,\"id\":\"1\",\"hostSession\":\"\",\"command\":\"hello\",\"args\":[]}");
        REQUIRE_THROWS_AS(conn.readMessage(3000, maxIpcResponseBytes), MessageTooLargeError);
    }
    oversizedServer.join();

    const auto mismatchPipe = uniqueTestPipeName(L"mismatch");
    std::thread mismatchServer([&] {
        for (int i = 0; i < 2; ++i)
        {
            lightHostModern::ipc::Handle pipe(CreateNamedPipeW(
                mismatchPipe.c_str(),
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                1,
                4096,
                4096,
                1000,
                nullptr));
            if (!pipe || lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).connect() != ERROR_SUCCESS)
                return;
            std::string raw;
            lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).read(raw);
            const std::string reply = i == 0
                ? R"({"version":5,"id":"wrong-id","hostSession":"s","status":"ok"})"
                : R"({"version":4,"id":"expected-id","hostSession":"s","status":"ok"})";
            lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).write(reply);
            std::string receipt;
            lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 1000).read(receipt);
            DisconnectNamedPipe(pipe.get());
        }
    });

    RequestOptions opts;
    opts.requestId = "expected-id";
    opts.timeoutMs = 2000;
    REQUIRE_THROWS_AS(sendHostRequest(mismatchPipe, "hello", {}, opts), ProtocolMismatchError);
    opts.verifyEnvelope = false;
    const auto relaxed = sendHostRequest(mismatchPipe, "hello", {}, opts);
    REQUIRE(static_cast<int>(relaxed["version"]) == 4);
    mismatchServer.join();

    const auto silentPipe = uniqueTestPipeName(L"silent");
    lightHostModern::ipc::StopEvent stopSilent;
    std::thread silentServer([&] {
        lightHostModern::ipc::Handle pipe(CreateNamedPipeW(
            silentPipe.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1,
            4096,
            4096,
            1000,
            nullptr));
        if (!pipe || lightHostModern::ipc::PipeIo(pipe.get(), stopSilent.get(), 5000).connect() != ERROR_SUCCESS)
            return;
        std::string raw;
        lightHostModern::ipc::PipeIo(pipe.get(), stopSilent.get(), 5000).read(raw);
        WaitForSingleObject(stopSilent.get(), 5000);
        DisconnectNamedPipe(pipe.get());
    });

    {
        auto conn = PipeConnection::connect(silentPipe, 2000);
        conn.writeMessage("ping", 1000);
        REQUIRE_THROWS_AS(conn.readMessage(80), PipeTimeoutError);
    }
    stopSilent.signal();
    silentServer.join();
}

TEST_CASE("waitHostOperation and PendingMessageRead support async polling, completion, and cancellation",
          "[harness][ipc][unit]")
{
    auto directResult = waitHostOperation(LR"(\\.\pipe\unused)", makeJsonObject({{"status", "ok"}, {"value", 42}}));
    REQUIRE(directResult["status"].toString() == "ok");
    REQUIRE(static_cast<int>(directResult["value"]) == 42);

    const auto opPipe = uniqueTestPipeName(L"op");
    std::atomic<int> polls{0};
    std::thread opServer([&] {
        for (int i = 0; i < 3; ++i)
        {
            lightHostModern::ipc::Handle pipe(CreateNamedPipeW(
                opPipe.c_str(),
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                1,
                8192,
                8192,
                1000,
                nullptr));
            if (!pipe || lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).connect() != ERROR_SUCCESS)
                return;
            std::string raw;
            lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).read(raw);
            const auto req = lightHostModern::parseBoundedJson(juce::String::fromUTF8(raw.data(), static_cast<int>(raw.size())));
            REQUIRE(req["command"].toString() == "operation-status");
            const int pollCount = ++polls;

            auto* obj = new juce::DynamicObject();
            obj->setProperty("version", 5);
            obj->setProperty("id", req["id"]);
            obj->setProperty("hostSession", "s1");
            obj->setProperty("status", "operation");
            obj->setProperty("operationId", "op-1");
            obj->setProperty("operationState", pollCount < 2 ? "running" : "completed");
            if (pollCount >= 2)
                obj->setProperty("result", makeJsonObject({{"status", "ok"}, {"done", true}}));

            lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).write(juce::JSON::toString(juce::var(obj), true).toStdString());
            std::string receipt;
            lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 2000).read(receipt);
            DisconnectNamedPipe(pipe.get());
        }
    });

    const auto accepted = makeJsonObject({
        {"status", "operation"},
        {"operationId", "op-1"},
        {"operationState", "running"},
        {"hostSession", "s1"},
    });
    const auto completed = waitHostOperation(opPipe, accepted, 5000);
    REQUIRE(completed["status"].toString() == "ok");
    REQUIRE(static_cast<bool>(completed["done"]));
    REQUIRE(polls.load() == 2);

    const auto foreverPending = makeJsonObject({
        {"status", "operation"},
        {"operationId", "op-pending"},
        {"operationState", "running"},
        {"hostSession", "s1"},
    });
    // Force an immediate polling timeout on still-running operation.
    polls.store(0);
    REQUIRE_THROWS_AS(waitHostOperation(opPipe, foreverPending, 10), PipeTimeoutError);
    opServer.join();

    // Test PendingMessageRead completion + receipt and abandoned cancellation.
    const auto pushPipe = uniqueTestPipeName(L"push");
    std::string pushReceipt;
    std::thread pushServer([&] {
        lightHostModern::ipc::Handle pipe(CreateNamedPipeW(
            pushPipe.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1,
            8192,
            8192,
            1000,
            nullptr));
        if (!pipe || lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).connect() != ERROR_SUCCESS)
            return;

        std::string trigger;
        lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).read(trigger);
        Sleep(80);
        const std::string filler(20000, 'Z');
        const auto pushed = makeJsonObject({{"status", "ok"}, {"sequence", 7}, {"pad", juce::String(filler)}});
        lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).write(juce::JSON::toString(pushed, true).toStdString());
        lightHostModern::ipc::PipeIo(pipe.get(), nullptr, 5000).read(pushReceipt);
        DisconnectNamedPipe(pipe.get());
    });

    {
        auto conn = PipeConnection::connect(pushPipe, 2000);
        conn.writeMessage("subscribe");
        auto pending = startPendingRead(std::move(conn));
        REQUIRE(pending.isActive());
        const auto pushedJson = pending.completeJson(5000, true);
        REQUIRE_FALSE(pending.isActive());
        REQUIRE(static_cast<int>(pushedJson["sequence"]) == 7);
    }
    pushServer.join();
    REQUIRE(pushReceipt == "received");

    const auto abandonedPipe = uniqueTestPipeName(L"abandoned");
    lightHostModern::ipc::StopEvent stopAbandoned;
    std::thread abandonedServer([&] {
        lightHostModern::ipc::Handle pipe(CreateNamedPipeW(
            abandonedPipe.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1,
            4096,
            4096,
            1000,
            nullptr));
        if (!pipe || lightHostModern::ipc::PipeIo(pipe.get(), stopAbandoned.get(), 5000).connect() != ERROR_SUCCESS)
            return;
        WaitForSingleObject(stopAbandoned.get(), 5000);
        DisconnectNamedPipe(pipe.get());
    });

    {
        auto conn = PipeConnection::connect(abandonedPipe, 2000);
        auto pending = startPendingRead(std::move(conn));
        REQUIRE(pending.isActive());
    }
    stopAbandoned.signal();
    abandonedServer.join();
}

TEST_CASE("ProcessInspect enumerates processes, matches profile boundaries, and enforces creation-time guards",
          "[harness][process][unit]")
{
    const auto self = inspectProcess(GetCurrentProcessId());
    REQUIRE(self.has_value());
    REQUIRE(self->pid == GetCurrentProcessId());
    REQUIRE(self->creationTime != 0);
    REQUIRE_FALSE(self->exeName.empty());
    REQUIRE_FALSE(self->executablePath.empty());
    REQUIRE_FALSE(self->commandLine.empty());

    const auto selfExe = currentTestExecutable();
    const auto profileName = L"harness-probe-" + std::to_wstring(GetCurrentProcessId());

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    REQUIRE(job != nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    REQUIRE(SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) != FALSE);

    std::wstring cmd = lightHostModern::update::quoteArgument(selfExe.wstring())
        + L" --child-mode=sleep --test-profile=" + profileName;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION proc{};
    REQUIRE(CreateProcessW(selfExe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                           CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup, &proc) != FALSE);

    struct JobCleanup
    {
        HANDLE job;
        HANDLE process;
        ~JobCleanup()
        {
            if (job)
            {
                TerminateJobObject(job, 1);
                CloseHandle(job);
            }
            if (process)
                CloseHandle(process);
        }
    } cleanup{job, proc.hProcess};

    REQUIRE(AssignProcessToJobObject(job, proc.hProcess) != FALSE);
    REQUIRE(ResumeThread(proc.hThread) != static_cast<DWORD>(-1));
    CloseHandle(proc.hThread);

    const DWORD childPid = proc.dwProcessId;
    const uint64_t childCreation = queryProcessCreationTime(proc.hProcess);
    REQUIRE(childCreation != 0);

    const auto jobPids = queryJobProcessIds(job);
    REQUIRE(std::find(jobPids.begin(), jobPids.end(), childPid) != jobPids.end());
    REQUIRE(isProcessRunning(childPid, childCreation));
    REQUIRE_FALSE(isProcessRunning(childPid, childCreation + 1));

    const auto exactMatches = findProfileProcesses(profileName, selfExe.filename().wstring());
    REQUIRE(exactMatches.size() == 1);
    REQUIRE(exactMatches[0].pid == childPid);

    const auto prefixOnlyMatches = findProfileProcesses(L"harness-probe", selfExe.filename().wstring());
    REQUIRE(prefixOnlyMatches.empty());

    REQUIRE_FALSE(terminateVerifiedProcess(childPid, childCreation + 1, selfExe, 1000));
    REQUIRE(isProcessRunning(childPid, childCreation));

    REQUIRE(terminateVerifiedProcess(childPid, childCreation, selfExe, 5000));
    REQUIRE_FALSE(isProcessRunning(childPid));
}

TEST_CASE("ProcessInspect provides SHA-256, reparse-point checks, and safe zip extraction",
          "[harness][files][unit]")
{
    REQUIRE(sha256Hex("", 0) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    REQUIRE(sha256Hex("abc", 3) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    TempWorkspace temp;
    const auto sampleFile = temp.path / L"sample.txt";
    {
        std::ofstream out(sampleFile, std::ios::binary);
        out << "abc";
    }
    REQUIRE(sha256FileHex(sampleFile) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    REQUIRE(sha256FileHexOrEmpty(temp.path / L"does-not-exist.txt").empty());

    REQUIRE_FALSE(isReparsePoint(sampleFile));
    REQUIRE_FALSE(pathContainsReparsePoint(sampleFile));
    REQUIRE_FALSE(treeContainsReparsePoint(temp.path));

    const auto junctionTarget = temp.path / L"j-target";
    std::filesystem::create_directories(junctionTarget);
    const auto junctionLink = temp.path / L"j-link";
    if (tryCreateJunction(junctionLink, junctionTarget))
    {
        REQUIRE(isReparsePoint(junctionLink));
        REQUIRE(pathContainsReparsePoint(junctionLink / L"nested.txt"));
        REQUIRE(treeContainsReparsePoint(temp.path));
        REQUIRE(RemoveDirectoryW(junctionLink.c_str()) != FALSE);
    }

    const auto validZip = temp.path / L"valid.zip";
    {
        juce::ZipFile::Builder builder;
        const std::string hello = "hello nested";
        builder.addEntry(std::make_unique<juce::MemoryInputStream>(hello.data(), hello.size(), true),
                         6, "dir/sub/hello.txt", juce::Time::getCurrentTime());
        juce::FileOutputStream out(juce::File(juce::String(validZip.c_str())));
        REQUIRE(builder.writeToStream(out, nullptr));
        out.flush();
    }
    const auto extractedDir = temp.path / L"extracted";
    extractZipArchive(validZip, extractedDir);
    std::ifstream extractedInput(extractedDir / L"dir" / L"sub" / L"hello.txt", std::ios::binary);
    std::string extractedContent((std::istreambuf_iterator<char>(extractedInput)), std::istreambuf_iterator<char>());
    REQUIRE(extractedContent == "hello nested");

    const auto traversalZip = temp.path / L"traversal.zip";
    {
        juce::ZipFile::Builder builder;
        const std::string payload = "bad";
        builder.addEntry(std::make_unique<juce::MemoryInputStream>(payload.data(), payload.size(), true),
                         6, "../escape.txt", juce::Time::getCurrentTime());
        juce::FileOutputStream out(juce::File(juce::String(traversalZip.c_str())));
        REQUIRE(builder.writeToStream(out, nullptr));
        out.flush();
    }
    REQUIRE_THROWS(extractZipArchive(traversalZip, temp.path / L"blocked"));
}

TEST_CASE("IsolatedHostFixture manages profile lifecycle, fixture writers, restarts, and Job Object fallback",
          "[harness][fixture][unit]")
{
    REQUIRE_THROWS_AS(IsolatedHostFixture(L""), std::invalid_argument);
    REQUIRE_THROWS_AS(IsolatedHostFixture(std::wstring(32, L'a')), std::invalid_argument);
    REQUIRE_THROWS_AS(IsolatedHostFixture(L"bad.prefix"), std::invalid_argument);

    TempWorkspace temp;
    const auto selfExe = currentTestExecutable();

    {
        HostFixtureOptions opts;
        opts.profileRoot = temp.path / L"profiles";
        opts.hostExecutable = selfExe;
        IsolatedHostFixture early(L"early-exit", opts);
        REQUIRE_THROWS_WITH(early.start({L"--child-mode=fake-host", L"--exit-early"}, 10000),
                            Catch::Matchers::ContainsSubstring("exited before publishing profile.json"));
    }

    std::filesystem::path retainedDirectory;
    {
        HostFixtureOptions opts;
        opts.profileRoot = temp.path / L"profiles";
        opts.hostExecutable = selfExe;
        IsolatedHostFixture host(L"fake-lifecycle", opts);

        REQUIRE(host.profileName().size() <= 64);
        REQUIRE(std::filesystem::is_directory(host.directory()));

        host.writeLegacySettingsFixture();
        REQUIRE(std::filesystem::is_regular_file(host.settingsFilePath()));
        host.writeUiSettingsFixture(2);
        REQUIRE(std::filesystem::is_regular_file(host.settingsFilePath()));
        host.writeUiIniValue(L"Updates", L"NotifyReleasesOnWindows", L"1");
        REQUIRE(host.readUiIniValue(L"Updates", L"NotifyReleasesOnWindows") == L"1");

        host.start({L"--child-mode=fake-host"}, 10000);
        REQUIRE(host.isRunning());
        const DWORD firstPid = host.pid();
        const auto firstSession = host.hostSession();
        REQUIRE(firstPid != 0);
        REQUIRE(firstSession.isNotEmpty());
        REQUIRE(host.eventsPipeName() == host.pipeName() + L"-events");
        REQUIRE(host.metersPipeName() == host.pipeName() + L"-meters");

        const auto jobPids = queryJobProcessIds(host.jobHandle());
        REQUIRE(std::find(jobPids.begin(), jobPids.end(), firstPid) != jobPids.end());

        const auto snap = host.snapshot();
        REQUIRE(snap["status"].toString() == "ok");
        REQUIRE(static_cast<int>(snap["hostPid"]) == static_cast<int>(firstPid));
        REQUIRE(snap["diagnostics"]["recoveryState"].toString() == "suspended");

        REQUIRE(host.stop(5000) == 0);
        REQUIRE_FALSE(host.isRunning());

        // Restart in the same profile; verify fresh PID and fresh hostSession.
        host.start({L"--child-mode=fake-host"}, 10000);
        REQUIRE(host.isRunning());
        REQUIRE(host.pid() != firstPid);
        REQUIRE(host.hostSession() != firstSession);
        REQUIRE(host.stop(5000) == 0);

        retainedDirectory = host.directory();
    }
    REQUIRE_FALSE(std::filesystem::exists(retainedDirectory));

    // Verify destructor gracefully times out and falls back to Job Object kill on unresponsive host.
    DWORD leakedPid = 0;
    uint64_t leakedCreation = 0;
    std::filesystem::path fallbackDir;
    {
        HostFixtureOptions opts;
        opts.profileRoot = temp.path / L"profiles";
        opts.hostExecutable = selfExe;
        IsolatedHostFixture stubborn(L"stubborn-quit", opts);
        stubborn.start({L"--child-mode=fake-host", L"--ignore-quit"}, 10000);
        leakedPid = stubborn.pid();
        leakedCreation = stubborn.creationTime();
        fallbackDir = stubborn.directory();
        REQUIRE(isProcessRunning(leakedPid, leakedCreation));
    }
    REQUIRE_FALSE(isProcessRunning(leakedPid, leakedCreation));
    REQUIRE_FALSE(std::filesystem::exists(fallbackDir));
}
