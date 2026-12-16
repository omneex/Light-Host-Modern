#include "UiProcessLifetime.h"
#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>
#include <shellapi.h>
#include <atomic>
#include <optional>
#include <string>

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
    if (role == L"signal" && wargc == 3)
    {
        Handle close(OpenEventW(EVENT_MODIFY_STATE, FALSE, wargv[2]));
        if (!close)
            return 90;
        SetEvent(close.get());
        return 0;
    }
    if (role == L"wait")
    {
        Sleep(INFINITE);
        return 91;
    }
    return 92;
}

std::wstring uniqueEventName()
{
    static std::atomic<unsigned> sequence{0};
    return L"Local\\LightHostModern-LifetimeTest-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++sequence);
}

HANDLE launchChild(const std::wstring& arguments)
{
    const auto path = executablePath();
    std::wstring command = L"\"" + path + L"\" " + arguments;
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    REQUIRE(CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                           nullptr, nullptr, &startup, &child) != FALSE);
    CloseHandle(child.hThread);
    return child.hProcess;
}

struct ProcessCleanup
{
    HANDLE process = nullptr;
    ~ProcessCleanup()
    {
        if (process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT)
        {
            TerminateProcess(process, 0);
            WaitForSingleObject(process, 3000);
        }
    }
};
}

int main(int argc, char** argv)
{
    if (const auto childExit = tryRunChildMode())
        return *childExit;
    return Catch::Session().run(argc, argv);
}

TEST_CASE("Normal child close event preserves host without invoking shutdown", "[ui][lifetime]")
{
    lightHostModern::UiProcessLifetime lifetime(uniqueEventName());
    Handle notified(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    auto process = launchChild(L"--child-mode=signal \"" + lifetime.eventName() + L"\"");
    ProcessCleanup guard{process};
    lifetime.monitor(process, [&] { SetEvent(notified.get()); });
    REQUIRE(WaitForSingleObject(process, 5000) == WAIT_OBJECT_0);
    REQUIRE(!lifetime.running());
    REQUIRE(!lifetime.endedUnexpectedly());
    REQUIRE(WaitForSingleObject(notified.get(), 150) == WAIT_TIMEOUT);
}

TEST_CASE("Abrupt UI exit invokes shutdown regardless of exit code", "[ui][lifetime]")
{
    for (DWORD exitCode : {0UL, 1UL, 0xC0000005UL})
    {
        Handle notified(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        lightHostModern::UiProcessLifetime lifetime(uniqueEventName());
        auto process = launchChild(L"--child-mode=wait");
        ProcessCleanup guard{process};
        lifetime.monitor(process, [&] { SetEvent(notified.get()); });
        REQUIRE(lifetime.running());
        REQUIRE(TerminateProcess(process, exitCode) != FALSE);
        REQUIRE(WaitForSingleObject(notified.get(), 5000) == WAIT_OBJECT_0);
        REQUIRE(lifetime.endedUnexpectedly());
    }
}

TEST_CASE("Destroying monitor neither kills child nor invokes late callback", "[ui][lifetime]")
{
    Handle notified(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    Handle child(launchChild(L"--child-mode=wait"));
    ProcessCleanup guard{child.get()};
    {
        lightHostModern::UiProcessLifetime lifetime(uniqueEventName());
        HANDLE duplicate = nullptr;
        REQUIRE(DuplicateHandle(GetCurrentProcess(), child.get(), GetCurrentProcess(), &duplicate,
                                0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE);
        lifetime.monitor(duplicate, [&] { SetEvent(notified.get()); });
    }
    REQUIRE(WaitForSingleObject(child.get(), 0) == WAIT_TIMEOUT);
    TerminateProcess(child.get(), 0);
    REQUIRE(WaitForSingleObject(notified.get(), 150) == WAIT_TIMEOUT);
}

TEST_CASE("Process ID query distinguishes limited-query handles from synchronize-only handles", "[ui][lifetime]")
{
    Handle child(launchChild(L"--child-mode=wait"));
    ProcessCleanup guard{child.get()};
    const auto pid = GetProcessId(child.get());
    for (DWORD access : {DWORD(SYNCHRONIZE), DWORD(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION)})
    {
        lightHostModern::UiProcessLifetime lifetime(uniqueEventName());
        REQUIRE(lifetime.processId() == DWORD{0});
        lifetime.monitor(OpenProcess(access, FALSE, pid), [] {});
        const auto observed = lifetime.processId();
        if (access == SYNCHRONIZE)
            REQUIRE(!observed.has_value());
        else
            REQUIRE(observed == pid);
    }
    TerminateProcess(child.get(), 0);
    REQUIRE(WaitForSingleObject(child.get(), 5000) == WAIT_OBJECT_0);
}
