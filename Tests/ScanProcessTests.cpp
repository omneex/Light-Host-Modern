#include "ScanProcess.h"
#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>
#include <shellapi.h>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>

using lightHostModern::ipc::Handle;

namespace
{
std::wstring executablePath()
{
    wchar_t path[32768]{};
    GetModuleFileNameW(nullptr, path, 32768);
    return path;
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

    if (wargc < 2)
        return std::nullopt;

    const std::wstring arg1 = wargv[1];
    constexpr const wchar_t prefix[] = L"--child-mode=";
    if (arg1.rfind(prefix, 0) != 0)
        return std::nullopt;

    const std::wstring role = arg1.substr(std::wcslen(prefix));
    if (role == L"hang")
    {
        Sleep(INFINITE);
        return 0;
    }
    if (wargc == 3 && (role == L"productive" || role == L"productive-long"))
    {
        const int steps = role == L"productive-long" ? 1250 : 15;
        for (int i = 0; i < steps; ++i)
        {
            std::ofstream file{std::filesystem::path(wargv[2])};
            file << i;
            file.close();
            Sleep(50);
        }
        return 0;
    }
    if (role == L"crash")
    {
        TerminateProcess(GetCurrentProcess(), 44);
        return 44;
    }
    if (wargc == 3 && role == L"owner")
    {
        const auto result = lightHostModern::scan::run(
            executablePath(),
            L"--child-mode=tree " + lightHostModern::scan::quoteArgument(wargv[2]),
            [] { return false; },
            10000);
        return result.outcome == lightHostModern::scan::Exit::success ? 0 : 92;
    }
    if (wargc == 3 && role == L"tree")
    {
        auto command = lightHostModern::scan::quoteArgument(executablePath()) + L" --child-mode=hang";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &startup, &child))
            return 93;
        Handle process(child.hProcess), thread(child.hThread);
        {
            std::ofstream marker{std::filesystem::path(wargv[2])};
            marker << GetCurrentProcessId() << ' ' << child.dwProcessId;
        }
        Sleep(INFINITE);
        return 0;
    }
    if (role == L"probe")
    {
        BOOL contained = FALSE;
        if (!IsProcessInJob(GetCurrentProcess(), nullptr, &contained) || !contained)
            return 90;
        const std::wstring expected = L"Unicode \u65e5\u672c \\\"quoted\\\" \\";
        return (wargc == 3 && std::wstring(wargv[2]) == expected) ? 0 : 91;
    }
    return 94;
}

std::filesystem::path uniqueProgressFile()
{
    static std::atomic<unsigned> sequence{0};
    return std::filesystem::temp_directory_path()
        / (L"LightHostModern-progress-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++sequence));
}
}

int main(int argc, char** argv)
{
    if (const auto childExit = tryRunChildMode())
        return *childExit;
    return Catch::Session().run(argc, argv);
}

TEST_CASE("Worker runs in job object and round-trips Unicode and quoted arguments", "[scanner][process]")
{
    using namespace lightHostModern::scan;
    const auto executable = executablePath();
    const std::wstring payload = L"Unicode \u65e5\u672c \\\"quoted\\\" \\";
    const auto result = run(executable, L"--child-mode=probe " + quoteArgument(payload), [] { return false; }, 3000);
    REQUIRE(result.outcome == Exit::success);
}

TEST_CASE("Productive worker outlives inactivity timeout while total timeout remains distinct", "[scanner][process]")
{
    using namespace lightHostModern::scan;
    const auto executable = executablePath();
    const auto progressFile = uniqueProgressFile();
    struct ProgressCleanup
    {
        std::filesystem::path path;
        ~ProgressCleanup()
        {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{progressFile};

    const auto never = [] { return false; };
    uint64_t progress = 0;
    const auto poll = [&] {
        std::ifstream input(progressFile);
        uint64_t current = 0;
        if (input >> current)
            progress = current + 1;
    };

    const auto completed = run(executable, L"--child-mode=productive " + quoteArgument(progressFile.wstring()),
                               never, 200, poll, [&] { return progress; });
    REQUIRE(completed.outcome == Exit::success);

    progress = 0;
    const auto timedOut = run(executable, L"--child-mode=productive " + quoteArgument(progressFile.wstring()),
                              never, 200, poll, [&] { return progress; }, 350);
    REQUIRE(timedOut.outcome == Exit::totalTimeout);
}

TEST_CASE("Worker crash, hang timeout, cancellation, and missing executable report distinct outcomes", "[scanner][process]")
{
    using namespace lightHostModern::scan;
    const auto executable = executablePath();
    const auto never = [] { return false; };

    const auto crash = run(executable, L"--child-mode=crash", never, 3000);
    REQUIRE(crash.outcome == Exit::failed);
    REQUIRE(crash.code == 44);

    REQUIRE(run(executable, L"--child-mode=hang", never, 100).outcome == Exit::timeout);

    std::atomic<bool> cancel{false};
    std::thread timer([&] {
        Sleep(75);
        cancel.store(true);
    });
    const auto cancelled = run(executable, L"--child-mode=hang", [&] { return cancel.load(); }, 3000);
    timer.join();
    REQUIRE(cancelled.outcome == Exit::cancelled);

    REQUIRE(run(executable, L"--child-mode=probe", [] { return true; }).outcome == Exit::cancelled);
    REQUIRE(run(L"C:\\nonexistent-lighthost-scanner.exe", L"", never).outcome == Exit::launchFailed);
}

TEST_CASE("Abrupt owner termination kills worker and its descendants via job object", "[scanner][process]")
{
    using namespace lightHostModern::scan;
    const auto executable = executablePath();
    wchar_t tempFolder[MAX_PATH]{}, markerPath[MAX_PATH]{};
    REQUIRE(GetTempPathW(MAX_PATH, tempFolder) != 0);
    REQUIRE(GetTempFileNameW(tempFolder, L"LHS", 0, markerPath) != 0);
    struct MarkerCleanup
    {
        const wchar_t* path;
        ~MarkerCleanup() { DeleteFileW(path); }
    } markerCleanup{markerPath};

    auto command = quoteArgument(executable) + L" --child-mode=owner " + quoteArgument(markerPath);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION ownerInfo{};
    REQUIRE(CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                           nullptr, nullptr, &startup, &ownerInfo) != FALSE);
    Handle owner(ownerInfo.hProcess), ownerThread(ownerInfo.hThread);
    struct OwnerCleanup
    {
        HANDLE process;
        ~OwnerCleanup()
        {
            TerminateProcess(process, 99);
            WaitForSingleObject(process, 1000);
        }
    } ownerCleanup{owner.get()};

    DWORD workerId = 0, descendantId = 0;
    const auto readyDeadline = GetTickCount64() + 3000;
    while (GetTickCount64() < readyDeadline)
    {
        std::ifstream marker{std::filesystem::path(markerPath)};
        if (marker >> workerId >> descendantId)
            break;
        Sleep(10);
    }
    REQUIRE(workerId != 0);
    REQUIRE(descendantId != 0);

    Handle workerProcess(OpenProcess(SYNCHRONIZE, FALSE, workerId));
    Handle descendantProcess(OpenProcess(SYNCHRONIZE, FALSE, descendantId));
    REQUIRE(bool(workerProcess));
    REQUIRE(bool(descendantProcess));
    REQUIRE(WaitForSingleObject(workerProcess.get(), 0) == WAIT_TIMEOUT);
    REQUIRE(WaitForSingleObject(descendantProcess.get(), 0) == WAIT_TIMEOUT);

    REQUIRE(TerminateProcess(owner.get(), 77) != FALSE);
    REQUIRE(WaitForSingleObject(owner.get(), 3000) == WAIT_OBJECT_0);
    REQUIRE(WaitForSingleObject(workerProcess.get(), 3000) == WAIT_OBJECT_0);
    REQUIRE(WaitForSingleObject(descendantProcess.get(), 3000) == WAIT_OBJECT_0);
}

TEST_CASE("Productive worker survives beyond 60-second inactivity window", "[.long][watchdog][scanner]")
{
    using namespace lightHostModern::scan;
    const auto executable = executablePath();
    const auto progressFile = uniqueProgressFile();
    struct ProgressCleanup
    {
        std::filesystem::path path;
        ~ProgressCleanup()
        {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{progressFile};

    uint64_t progress = 0;
    const auto poll = [&] {
        std::ifstream input(progressFile);
        uint64_t current = 0;
        if (input >> current)
            progress = current + 1;
    };
    const auto result = run(executable, L"--child-mode=productive-long " + quoteArgument(progressFile.wstring()),
                            [] { return false; }, 60000, poll, [&] { return progress; });
    REQUIRE(result.outcome == Exit::success);
}
