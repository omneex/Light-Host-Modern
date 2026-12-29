#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <fstream>
#include <sstream>
using namespace lightHostModern::tests::harness;
namespace
{
void writeResetFile(const std::filesystem::path &path, const char *text)
{
    std::ofstream stream(path, std::ios::binary);
    stream << text;
    REQUIRE(stream.good());
}
void resetUtility(const std::filesystem::path &directory)
{
    const auto script = resolveTestBinaryPaths().repoRoot / L"Utilities" / L"Reset Settings.ps1";
    wchar_t systemDirectory[MAX_PATH]{};
    REQUIRE(GetSystemDirectoryW(systemDirectory, MAX_PATH) != 0);
    const auto powershell = std::filesystem::path(systemDirectory) / L"WindowsPowerShell/v1.0/powershell.exe";
    std::wstring line = L"\"" + powershell.wstring() + L"\" -NoProfile -ExecutionPolicy Bypass -File \"" +
                        script.wstring() + L"\" -SettingsDirectory \"" + directory.wstring() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process{};
    REQUIRE(CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                           &startup, &process));
    CloseHandle(process.hThread);
    const auto wait = WaitForSingleObject(process.hProcess, 30000);
    if (wait != WAIT_OBJECT_0)
    {
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 5000);
    }
    DWORD exitCode = 1;
    GetExitCodeProcess(process.hProcess, &exitCode);
    CloseHandle(process.hProcess);
    REQUIRE(wait == WAIT_OBJECT_0);
    REQUIRE(exitCode == 0);
}
void checkResetSnapshot(const juce::var &snapshot)
{
    REQUIRE_FALSE(static_cast<bool>(snapshot["audioSelection"]["driverAvailable"]));
    REQUIRE(snapshot["diagnostics"]["recoveryState"].toString() == "suspended");
    REQUIRE(static_cast<bool>(snapshot["operating"]["catalogWritable"]));
    REQUIRE(static_cast<bool>(snapshot["operating"]["writable"]));
    auto *profiles = snapshot["operating"]["profiles"].getArray();
    REQUIRE(profiles != nullptr);
    REQUIRE(profiles->size() == 2);
    for (const auto &profile : *profiles)
        REQUIRE(static_cast<bool>(profile["isDefault"]));
}
} // namespace
TEST_CASE("Factory reset preserves exports and clears pending recovery", "[integration][settings-reset]")
{
    HostFixtureOptions options;
    options.passNoAudioFlag = false;
    IsolatedHostFixture host(L"settings-reset", options);
    host.start();
    auto snapshot = host.snapshot();
    REQUIRE_FALSE(static_cast<bool>(snapshot["audioSelection"]["driverAvailable"]));
    REQUIRE(snapshot["diagnostics"]["recoveryState"].toString() == "suspended");
    for (const auto *name : {"Profile before reset", "Profile creating backup"})
    {
        snapshot = host.snapshot();
        auto request = makeJsonObject({{"action", "create"},
                                       {"name", name},
                                       {"includeAudio", false},
                                       {"revision", snapshot["chainVersion"].toString()},
                                       {"profileId", snapshot["operating"]["activeProfile"]},
                                       {"generation", snapshot["operating"]["generation"].toString()}});
        REQUIRE(host.mutate("operating-command", makeJsonArray({request}))["status"].toString() == "ok");
    }
    host.stop();
    const auto backup = std::filesystem::path(host.settingsFilePath().wstring() + L".profiles.xml.bak");
    REQUIRE(std::filesystem::exists(backup));
    const auto marker = std::filesystem::path(host.settingsFilePath().wstring() + L".factory-reset");
    const auto exported = host.directory() / L"My exported profile.xml";
    const auto recovery = host.directory() / L"chain-edit-recovery-00000000000000000000000000000001.json";
    writeResetFile(exported, "preserve exported document");
    writeResetFile(recovery, "{\"old\":\"pending graph\"}");
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        CAPTURE(attempt);
        if (attempt == 0)
            writeResetFile(marker, "test");
        else
            resetUtility(host.directory());
        host.start();
        checkResetSnapshot(host.snapshot());
        REQUIRE_FALSE(std::filesystem::exists(recovery));
        REQUIRE_FALSE(std::filesystem::exists(marker));
        std::ifstream in(exported, std::ios::binary);
        std::ostringstream contents;
        contents << in.rdbuf();
        REQUIRE(contents.str() == "preserve exported document");
        host.stop();
    }
}
