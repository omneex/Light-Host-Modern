#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <juce_core/juce_core.h>
#include "Harness/NamedPipeIpcClient.h"
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace lightHostModern::tests::harness
{
struct TestBinaryPaths
{
    std::filesystem::path repoRoot;
    std::filesystem::path buildDir;
    std::wstring configuration = L"Release";

    std::filesystem::path hostExe;
    std::filesystem::path scannerExe;
    std::filesystem::path workerExe;
    std::filesystem::path updateHelperExe;
    std::filesystem::path launcherExe;
    std::filesystem::path winUiExe;
    std::filesystem::path baselineHelperExe;
    std::filesystem::path scenarioPluginVst3;
    std::filesystem::path testToolExe;
};

std::wstring getEnvironmentVariableValue(const wchar_t* name);
std::filesystem::path currentExecutableDirectory();
std::filesystem::path resolveRepoRoot();
std::filesystem::path resolveTestBuildDirectory();
TestBinaryPaths resolveTestBinaryPaths();

struct HostFixtureOptions
{
    std::filesystem::path profileRoot;
    std::filesystem::path hostExecutable;
    bool passNoAudioFlag = true;
    int protocolVersion = defaultProtocolVersion;
    bool autoStart = false;
    bool cleanupOnDestroy = true;
    DWORD startupTimeoutMs = 30000;
};

class IsolatedHostFixture
{
public:
    explicit IsolatedHostFixture(std::wstring_view prefix = L"integration",
                                 HostFixtureOptions options = {});
    ~IsolatedHostFixture() noexcept;

    IsolatedHostFixture(const IsolatedHostFixture&) = delete;
    IsolatedHostFixture& operator=(const IsolatedHostFixture&) = delete;
    IsolatedHostFixture(IsolatedHostFixture&& other) noexcept;
    IsolatedHostFixture& operator=(IsolatedHostFixture&& other) noexcept;

    const std::wstring& profileName() const noexcept { return profileName_; }
    const std::filesystem::path& profileRoot() const noexcept { return profileRoot_; }
    const std::filesystem::path& directory() const noexcept { return directory_; }

    std::filesystem::path settingsFilePath() const;
    std::filesystem::path sessionFilePath() const;
    std::filesystem::path uiSettingsIniPath() const;
    std::filesystem::path profileJsonPath() const;

    const std::wstring& pipeName() const noexcept { return pipeName_; }
    std::wstring eventsPipeName() const { return pipeName_.empty() ? std::wstring{} : (pipeName_ + L"-events"); }
    std::wstring metersPipeName() const { return pipeName_.empty() ? std::wstring{} : (pipeName_ + L"-meters"); }
    const juce::String& hostSession() const noexcept { return hostSession_; }

    bool isRunning() const noexcept;
    DWORD pid() const noexcept { return pid_; }
    uint64_t creationTime() const noexcept { return creationTime_; }
    DWORD lastExitCode() const noexcept { return lastExitCode_; }
    HANDLE processHandle() const noexcept { return process_; }
    HANDLE jobHandle() const noexcept { return job_; }

    void writeLegacySettingsFixture();
    void writeUiSettingsFixture(int count,
                                bool loadedFixture = false,
                                const std::filesystem::path& processorCache = {},
                                bool legacyLoadedFixture = false);
    void markSessionFailed();
    void writeSettingsXml(std::string_view utf8Xml);
    void writeUiIniValue(const std::wstring& section,
                         const std::wstring& key,
                         const std::wstring& value);
    std::wstring readUiIniValue(const std::wstring& section,
                                const std::wstring& key,
                                const std::wstring& fallback = {}) const;

    void start(const std::vector<std::wstring>& extraArgs = {}, DWORD startupTimeoutMs = 30000);
    bool waitForExit(DWORD timeoutMs, DWORD* exitCodeOut = nullptr);
    DWORD stop(DWORD shutdownTimeoutMs = 15000);
    void kill(UINT exitCode = 1);

    juce::var request(const juce::String& command,
                      const juce::Array<juce::var>& args = {},
                      RequestOptions options = {}) const;
    juce::var mutate(const juce::String& command,
                     const juce::Array<juce::var>& args = {},
                     DWORD operationTimeoutMs = 15000,
                     RequestOptions options = {}) const;
    juce::var snapshot(DWORD timeoutMs = 5000) const;

private:
    void resetHandles() noexcept;
    void cleanupStaleUiProcesses() const noexcept;

    HostFixtureOptions options_;
    std::wstring profileName_;
    std::filesystem::path profileRoot_;
    std::filesystem::path directory_;
    std::filesystem::path hostExecutable_;

    HANDLE job_ = nullptr;
    HANDLE process_ = nullptr;
    DWORD pid_ = 0;
    uint64_t creationTime_ = 0;
    DWORD lastExitCode_ = 0;
    std::wstring pipeName_;
    juce::String hostSession_;
};
}
