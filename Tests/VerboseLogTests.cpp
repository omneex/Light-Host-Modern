#include "VerboseLog.h"
#include "ScanProcess.h"
#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>
#include <shellapi.h>
#include <iostream>
#include <optional>
#include <string>

using namespace lightHostModern;

namespace
{
void require(bool ok, const char* reason)
{
    if (!ok)
        throw std::runtime_error(reason);
}

std::wstring executablePath()
{
    wchar_t path[32768]{};
    GetModuleFileNameW(nullptr, path, 32768);
    return path;
}

struct ProfileCleanup
{
    std::filesystem::path directory;
    ~ProfileCleanup()
    {
        verbose::logger().shutdown();
        if (!directory.empty())
        {
            std::error_code ec;
            std::filesystem::remove_all(directory, ec);
        }
    }
};

int runWriterChild()
{
    const auto base = verbose::root();
    require(RuntimeProfile::current().test, "isolated profile required");
    verbose::logger().attach(base, "scanner");
    verbose::log("fixture", "child_event");
    while (verbose::logger().active())
        Sleep(10);
    verbose::logger().shutdown();
    return 0;
}

int runLifecycleChild()
{
    const auto base = verbose::root();
    require(RuntimeProfile::current().test, "isolated profile required");
    ProfileCleanup profileCleanup{RuntimeProfile::current().directory};

    require(verbose::readState().phase == "off", "initially off");
    verbose::arm(true);
    require(verbose::readState().phase == "armed" && !verbose::logger().active(), "arming must not start capture");
    verbose::arm(false);
    require(verbose::readState().phase == "off", "cancel restart scheduling");

    verbose::arm(true);
    verbose::startHost();
    const auto session = verbose::readState().session;
    require(verbose::logger().active() && !session.empty(), "startup capture");
    verbose::log("fixture", "parent_event " + verbose::utf8(RuntimeProfile::environment(L"USERPROFILE")) + "\\fixture");

    const auto executable = executablePath();
    auto command = scan::quoteArgument(executable) + L" --child-mode=writer" + RuntimeProfile::current().arguments();
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    require(CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                           nullptr, nullptr, &startup, &process) != FALSE, "child writer");
    ipc::Handle child(process.hProcess), thread(process.hThread);
    struct ChildCleanup
    {
        HANDLE child;
        ~ChildCleanup()
        {
            if (WaitForSingleObject(child, 0) == WAIT_TIMEOUT)
            {
                verbose::stop();
                WaitForSingleObject(child, 3000);
            }
        }
    } childCleanup{child.get()};

    bool childReady = false;
    for (int i = 0; i < 200 && !childReady; ++i)
    {
        for (const auto& f : std::filesystem::directory_iterator(base / verbose::wide(session)))
        {
            if (f.path().filename().wstring().find(L"-scanner-") != std::wstring::npos)
            {
                std::ifstream log(f.path());
                std::string line;
                while (std::getline(log, line))
                    if (line.find("child_event") != std::string::npos)
                        childReady = true;
            }
        }
        Sleep(10);
    }
    require(childReady, "child logs before stop");

    verbose::stop();
    require(WaitForSingleObject(child.get(), 3000) == WAIT_OBJECT_0, "stop reaches existing child");
    require(!verbose::logger().active() && verbose::readState().phase == "stopped", "stop persisted");
    verbose::log("fixture", "must_not_appear_after_stop");

    bool refused = false;
    try
    {
        verbose::exportText(base / L"invalid.txt", session);
    }
    catch (...)
    {
        refused = true;
    }
    require(refused && verbose::readState().phase == "stopped", "export error preserves capture");
    verbose::startHost();
    require(!verbose::logger().active(), "stopped capture does not restart");

    const auto destination = RuntimeProfile::current().directory / L"diagnostics 日本.txt";
    verbose::exportText(destination, session);
    std::ifstream input(destination, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(input)), {});
    input.close();
    require(content.find("parent_event") != std::string::npos && content.find("child_event") != std::string::npos, "merged processes");
    require(content.find("<USERPROFILE>") != std::string::npos && content.find("must_not_appear_after_stop") == std::string::npos,
            "privacy and stop boundary");

    verbose::complete(session);
    verbose::complete(session);
    require(verbose::readState().phase == "off", "complete is persistent and idempotent");
    require(!std::filesystem::exists(base / verbose::wide(session)), "exported intermediates removed");
    std::filesystem::remove(destination);
    return 0;
}

int runBudgetChild()
{
    const auto base = verbose::root();
    require(RuntimeProfile::current().test, "isolated profile required");
    ProfileCleanup profileCleanup{RuntimeProfile::current().directory};

    verbose::arm(true);
    verbose::startHost();
    const auto limited = verbose::readState();
    HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, (verbose::eventName(limited) + L"-budget").c_str());
    require(mapping != nullptr, "shared capture budget");
    auto* budget = reinterpret_cast<volatile LONG64*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LONG64)));
    require(budget != nullptr, "budget view");
    InterlockedExchange64(budget, 256LL * 1024 * 1024);
    verbose::log("fixture", "budget_limit");
    for (int i = 0; i < 200 && verbose::status().phase != "paused"; ++i)
        Sleep(10);
    require(verbose::status().phase == "paused", "size cap pauses visibly");
    UnmapViewOfFile(const_cast<LONG64*>(budget));
    CloseHandle(mapping);
    verbose::stop();

    const auto destination = RuntimeProfile::current().directory / L"diagnostics 日本.txt";
    verbose::exportText(destination, limited.session);
    verbose::complete(limited.session);
    std::filesystem::remove(destination);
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

    if (wargc < 2)
        return std::nullopt;

    const std::wstring arg1 = wargv[1];
    constexpr const wchar_t prefix[] = L"--child-mode=";
    if (arg1.rfind(prefix, 0) != 0)
        return std::nullopt;

    const std::wstring role = arg1.substr(std::wcslen(prefix));
    try
    {
        if (role == L"writer")
            return runWriterChild();
        if (role == L"lifecycle")
            return runLifecycleChild();
        if (role == L"budget")
            return runBudgetChild();
        return 2;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
}

int main(int argc, char** argv)
{
    if (const auto childExit = tryRunChildMode())
        return *childExit;
    return Catch::Session().run(argc, argv);
}

TEST_CASE("Verbose capture lifecycle, child stop, export, and privacy boundaries", "[diagnostics][verbose-log]")
{
    wchar_t temp[32768]{};
    REQUIRE(GetTempPathW(32768, temp) != 0);
    const auto profile = L"logs-life-" + std::to_wstring(GetCurrentProcessId());
    const auto result = scan::run(
        executablePath(),
        L"--child-mode=lifecycle --test-profile " + profile + L" --profile-root " + scan::quoteArgument(temp),
        [] { return false; },
        30000);
    INFO("child exit code: " << result.code);
    REQUIRE(result.outcome == scan::Exit::success);
}

TEST_CASE("Verbose capture size cap pauses visibly", "[diagnostics][verbose-log]")
{
    wchar_t temp[32768]{};
    REQUIRE(GetTempPathW(32768, temp) != 0);
    const auto profile = L"logs-budget-" + std::to_wstring(GetCurrentProcessId());
    const auto result = scan::run(
        executablePath(),
        L"--child-mode=budget --test-profile " + profile + L" --profile-root " + scan::quoteArgument(temp),
        [] { return false; },
        30000);
    INFO("child exit code: " << result.code);
    REQUIRE(result.outcome == scan::Exit::success);
}
