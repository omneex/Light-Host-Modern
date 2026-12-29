#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <fstream>
#include <thread>
using namespace lightHostModern::tests::harness;
namespace
{
void releaseFixture(const std::filesystem::path &path, const char *version)
{
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << "{\"tag_name\":\"" << version
           << "\",\"html_url\":\"https://github.com/omneex/Light-Host-Modern/releases/tag/" << version
           << "\",\"draft\":false,\"prerelease\":false}";
    REQUIRE(stream.good());
}
size_t releaseNotifications(const std::filesystem::path &captures)
{
    size_t count = 0;
    for (const auto &item : std::filesystem::recursive_directory_iterator(captures))
    {
        if (!item.is_regular_file() || item.path().extension() != L".log")
            continue;
        REQUIRE(item.file_size() <= 8 * 1024 * 1024);
        HANDLE file = CreateFileW(item.path().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        REQUIRE(file != INVALID_HANDLE_VALUE);
        std::string text(static_cast<size_t>(item.file_size()), '\0');
        DWORD bytesRead = 0;
        const bool readOk =
            text.empty() || ReadFile(file, text.data(), static_cast<DWORD>(text.size()), &bytesRead, nullptr);
        CloseHandle(file);
        REQUIRE(readOk);
        text.resize(bytesRead);
        const std::string marker = "Windows release notification submitted:";
        for (size_t pos = 0; (pos = text.find(marker, pos)) != std::string::npos; pos += marker.size())
            ++count;
    }
    return count;
}
void releaseNoUi(const IsolatedHostFixture &host)
{
    REQUIRE(findProfileProcesses(host.profileName(), L"LightHostModernWinUI.exe").empty());
}
template <class F> void releaseWait(IsolatedHostFixture &host, F predicate)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (!predicate())
    {
        REQUIRE(host.isRunning());
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}
void releaseStart(IsolatedHostFixture &host)
{
    host.start();
    REQUIRE_FALSE(static_cast<bool>(host.snapshot()["audioSelection"]["processingAvailable"]));
    releaseNoUi(host);
}
void releaseStop(IsolatedHostFixture &host)
{
    const auto start = std::chrono::steady_clock::now();
    REQUIRE(host.stop(5000) == 0);
    REQUIRE(std::chrono::steady_clock::now() - start <= std::chrono::seconds(6));
    releaseNoUi(host);
}
} // namespace
TEST_CASE("Background release checks respect preference and per-run deduplication",
          "[integration][background-release]")
{
    const auto binary = resolveTestBinaryPaths();
    const auto repo = std::filesystem::weakly_canonical(binary.repoRoot);
    const auto hostPath = std::filesystem::weakly_canonical(binary.hostExe);
    const auto build = std::filesystem::weakly_canonical(binary.buildDir);
    const auto isUnder = [&](const std::filesystem::path& root)
    {
        const auto relative = hostPath.lexically_relative(root);
        return !relative.empty() && *relative.begin() != L"..";
    };
    REQUIRE((isUnder(repo) || isUnder(build)));
    REQUIRE(hostPath.filename() == L"LightHostModern.exe");
    const auto profileRoot = repo / L"out/test-profiles";
    REQUIRE_FALSE(pathContainsReparsePoint(profileRoot));
    REQUIRE_FALSE(pathContainsReparsePoint(hostPath));
    HostFixtureOptions options;
    options.profileRoot = profileRoot;
    options.hostExecutable = hostPath;
    IsolatedHostFixture host(L"background-release", options);
    REQUIRE_FALSE(pathContainsReparsePoint(host.directory()));
    const auto fixture = host.directory() / L"Temp/background-release-fixture.json";
    const auto captures = host.directory() / L"Logs/Captures";
    std::filesystem::create_directories(fixture.parent_path());
    std::filesystem::create_directories(captures);
    {
        std::ofstream stream(captures / L"state.txt", std::ios::binary);
        stream << "armed\n\n\n\n";
        REQUIRE(stream.good());
    }
    host.writeUiIniValue(L"Updates", L"NotifyReleasesOnWindows", L"1");
    releaseFixture(fixture, "v99.0.0");
    releaseStart(host);
    releaseWait(host,
                [&]
                {
                    auto v = host.readUiIniValue(L"Updates", L"LastWindowsNotifiedRelease");
                    return (v == L"v99.0.0" || v == L"99.0.0") && releaseNotifications(captures) == 1;
                });
    releaseNoUi(host);
    REQUIRE(host.mutate("notify-release", makeJsonArray({"99.0.0"}))["status"].toString() == "ok");
    REQUIRE(host.mutate("notify-release", makeJsonArray({"v99.0.0"}))["status"].toString() == "ok");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    REQUIRE(releaseNotifications(captures) == 1);
    releaseNoUi(host);
    releaseStop(host);
    releaseStart(host);
    releaseWait(host, [&] { return releaseNotifications(captures) == 2; });
    releaseNoUi(host);
    releaseStop(host);
    host.writeUiIniValue(L"Updates", L"NotifyReleasesOnWindows", L"0");
    releaseFixture(fixture, "v99.0.1");
    releaseStart(host);
    std::this_thread::sleep_for(std::chrono::seconds(3));
    REQUIRE(releaseNotifications(captures) == 2);
    auto value = host.readUiIniValue(L"Updates", L"LastWindowsNotifiedRelease");
    REQUIRE((value != L"v99.0.1" && value != L"99.0.1"));
    host.writeUiIniValue(L"Updates", L"NotifyReleasesOnWindows", L"1");
    releaseWait(host,
                [&]
                {
                    auto v = host.readUiIniValue(L"Updates", L"LastWindowsNotifiedRelease");
                    return (v == L"v99.0.1" || v == L"99.0.1") && releaseNotifications(captures) == 3;
                });
    releaseStop(host);
    releaseFixture(fixture, "v0.0.1");
    releaseStart(host);
    std::this_thread::sleep_for(std::chrono::seconds(3));
    REQUIRE(releaseNotifications(captures) == 3);
    releaseStop(host);
    std::filesystem::rename(fixture, std::filesystem::path(fixture.wstring() + L".used"));
    releaseStart(host);
    std::this_thread::sleep_for(std::chrono::seconds(3));
    REQUIRE(releaseNotifications(captures) == 3);
    releaseStop(host);
}
