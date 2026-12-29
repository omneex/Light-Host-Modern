#include "Harness/IsolatedHostFixture.h"
#include "Harness/ProcessInspect.h"
#include "Harness/TestFixtures.h"
#include "BoundedInput.h"
#include "UpdateContract.h"
#include "UpdateWindows.h"
#include <array>
#include <cwctype>
#include <fstream>
#include <stdexcept>
#include <utility>

namespace lightHostModern::tests::harness
{
namespace
{
bool isValidPrefix(std::wstring_view prefix) noexcept
{
    if (prefix.empty() || prefix.size() > 31)
        return false;
    for (const wchar_t c : prefix)
    {
        const bool ok = (c >= L'a' && c <= L'z')
            || (c >= L'A' && c <= L'Z')
            || (c >= L'0' && c <= L'9')
            || c == L'-'
            || c == L'_';
        if (!ok)
            return false;
    }
    return true;
}

bool containsIgnoreCase(std::wstring_view haystack, std::wstring_view needle) noexcept
{
    if (needle.empty() || haystack.size() < needle.size())
        return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i)
    {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j)
        {
            if (std::towlower(haystack[i + j]) != std::towlower(needle[j]))
            {
                match = false;
                break;
            }
        }
        if (match)
            return true;
    }
    return false;
}

std::wstring detectConfigurationFromDir(const std::filesystem::path& exeDir)
{
    const auto folder = exeDir.filename().wstring();
    for (const wchar_t* known : {L"Release", L"Debug", L"RelWithDebInfo", L"MinSizeRel"})
    {
        if (_wcsicmp(folder.c_str(), known) == 0)
            return known;
    }
    return L"Release";
}

std::filesystem::path envPathOrDefault(const wchar_t* envName, const std::filesystem::path& fallback)
{
    const auto env = getEnvironmentVariableValue(envName);
    if (!env.empty())
        return std::filesystem::path(env);
    return fallback;
}

bool isRepoRootCandidate(const std::filesystem::path& dir)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(dir / L"CMakeLists.txt", ec)
        && std::filesystem::is_regular_file(dir / L"Source" / L"HostStartup.cpp", ec);
}

std::filesystem::path canonicalOrNormal(const std::filesystem::path& path)
{
    std::error_code ec;
    auto canonical = std::filesystem::weakly_canonical(path, ec);
    if (!ec && !canonical.empty())
        return canonical;
    return std::filesystem::absolute(path).lexically_normal();
}
}

std::wstring getEnvironmentVariableValue(const wchar_t* name)
{
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0)
        return {};
    std::wstring value(required, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), required);
    if (written == 0 || written >= required)
        return {};
    value.resize(written);
    return value;
}

std::filesystem::path currentExecutableDirectory()
{
    std::wstring path(32768, L'\0');
    const DWORD len = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (len == 0 || len >= path.size())
        return std::filesystem::current_path();
    path.resize(len);
    return std::filesystem::path(std::move(path)).parent_path();
}

std::filesystem::path resolveRepoRoot()
{
    const auto envRoot = getEnvironmentVariableValue(L"LIGHTHOST_REPO_ROOT");
    if (!envRoot.empty())
        return canonicalOrNormal(envRoot);

    const std::filesystem::path sourceRoot(LIGHTHOST_TEST_SOURCE_DIR);
    if (isRepoRootCandidate(sourceRoot))
        return canonicalOrNormal(sourceRoot);

    for (const auto& seed : {currentExecutableDirectory(), std::filesystem::current_path()})
    {
        auto cursor = canonicalOrNormal(seed);
        for (;;)
        {
            if (isRepoRootCandidate(cursor))
                return cursor;
            const auto parent = cursor.parent_path();
            if (parent == cursor)
                break;
            cursor = parent;
        }
    }

    throw std::runtime_error("Could not find the LightHostModern source tree. Set LIGHTHOST_REPO_ROOT to the source directory.");
}

std::filesystem::path resolveTestBuildDirectory()
{
    const auto envBuild = getEnvironmentVariableValue(L"LIGHTHOST_TEST_BUILD_DIR");
    if (!envBuild.empty())
        return canonicalOrNormal(envBuild);

    auto cursor = canonicalOrNormal(currentExecutableDirectory());
    for (int depth = 0; depth < 3; ++depth)
    {
        std::error_code ec;
        if (std::filesystem::is_regular_file(cursor / L"CMakeCache.txt", ec))
            return cursor;
        const auto parent = cursor.parent_path();
        if (parent == cursor)
            break;
        cursor = parent;
    }

    return resolveRepoRoot() / L"out" / L"build" / L"windows-vs2022";
}

TestBinaryPaths resolveTestBinaryPaths()
{
    TestBinaryPaths paths;
    paths.repoRoot = resolveRepoRoot();
    paths.buildDir = resolveTestBuildDirectory();
    paths.configuration = detectConfigurationFromDir(currentExecutableDirectory());

    const auto artefacts = paths.buildDir / L"LightHostModern_artefacts" / paths.configuration;
    paths.hostExe = envPathOrDefault(L"LIGHTHOST_HOST_EXE", artefacts / L"LightHostModern.exe");
    paths.scannerExe = envPathOrDefault(L"LIGHTHOST_SCANNER_EXE", artefacts / L"LightHostModernScanner.exe");
    paths.workerExe = envPathOrDefault(L"LIGHTHOST_WORKER_EXE", artefacts / L"LightHostModernWorker.exe");
    paths.updateHelperExe = envPathOrDefault(L"LIGHTHOST_UPDATE_HELPER_EXE", artefacts / L"LightHostModernUpdateHelper.exe");
    paths.launcherExe = envPathOrDefault(L"LIGHTHOST_LAUNCHER_EXE", artefacts / L"LightHostModernLauncher.exe");

    auto defaultWinUi = artefacts / L"WinUI" / L"x64" / paths.configuration / L"LightHostModern.WinUI" / L"LightHostModernWinUI.exe";
    std::error_code ec;
    if (!std::filesystem::exists(defaultWinUi, ec))
    {
        const auto repoWinUi = paths.repoRoot / L"WinUI" / L"x64" / paths.configuration / L"LightHostModern.WinUI" / L"LightHostModernWinUI.exe";
        if (std::filesystem::exists(repoWinUi, ec))
            defaultWinUi = repoWinUi;
    }
    paths.winUiExe = envPathOrDefault(L"LIGHTHOST_WINUI_EXE", defaultWinUi);

    paths.baselineHelperExe = envPathOrDefault(
        L"LIGHTHOST_BASELINE_HELPER_EXE",
        paths.buildDir / L"test-fixtures" / paths.configuration / L"LightHostModernUpdateHelperBaselineFixture.exe");
    paths.scenarioPluginVst3 = envPathOrDefault(
        L"LIGHTHOST_SCENARIO_PLUGIN",
        paths.buildDir / L"scn" / L"LHFixture_artefacts" / paths.configuration / L"VST3" / L"LightHostModern Scenario Fixture.vst3");
    paths.testToolExe = envPathOrDefault(
        L"LIGHTHOST_TEST_TOOL_EXE",
        paths.buildDir / paths.configuration / L"LightHostModernTestTool.exe");

    return paths;
}

IsolatedHostFixture::IsolatedHostFixture(std::wstring_view prefix, HostFixtureOptions options)
    : options_(std::move(options))
{
    if (!isValidPrefix(prefix))
        throw std::invalid_argument("Profile prefix must contain 1-31 ASCII letters, digits, hyphens, or underscores.");

    // Use a short default because the scanner adds nested temporary filenames.
    if (options_.profileRoot.empty())
        options_.profileRoot = std::filesystem::temp_directory_path() / L"LightHostModernTests";
    if (options_.hostExecutable.empty())
        options_.hostExecutable = resolveTestBinaryPaths().hostExe;

    hostExecutable_ = options_.hostExecutable;
    std::filesystem::create_directories(options_.profileRoot);
    profileRoot_ = canonicalOrNormal(options_.profileRoot);

    const juce::Uuid uuid;
    profileName_ = std::wstring(prefix) + L"-" + std::wstring(uuid.toString().toWideCharPointer());
    directory_ = profileRoot_ / profileName_;
    if (!std::filesystem::create_directory(directory_))
        throw std::runtime_error("The isolated host profile directory already exists.");

    if (options_.autoStart)
        start({}, options_.startupTimeoutMs);
}

IsolatedHostFixture::~IsolatedHostFixture() noexcept
{
    if (isRunning())
    {
        try
        {
            if (!pipeName_.empty() && hostSession_.isNotEmpty())
            {
                RequestOptions quitOptions;
                quitOptions.session = hostSession_;
                quitOptions.timeoutMs = 1500;
                quitOptions.protocolVersion = options_.protocolVersion;
                (void) sendHostRequest(pipeName_, "quit-host", {}, quitOptions);
                waitForExit(2500);
            }
        }
        catch (...)
        {
        }
        if (isRunning())
            kill(1);
    }
    else
    {
        resetHandles();
    }

    cleanupStaleUiProcesses();

    if (options_.cleanupOnDestroy && !directory_.empty())
    {
        for (int attempt = 0; attempt < 10; ++attempt)
        {
            std::error_code ec;
            if (!std::filesystem::exists(directory_, ec))
                break;
            std::filesystem::remove_all(lightHostModern::update::extendedFilePath(directory_), ec);
            if (!ec)
                break;
            Sleep(50);
        }
    }
}

IsolatedHostFixture::IsolatedHostFixture(IsolatedHostFixture&& other) noexcept
    : options_(std::move(other.options_)),
      profileName_(std::move(other.profileName_)),
      profileRoot_(std::move(other.profileRoot_)),
      directory_(std::move(other.directory_)),
      hostExecutable_(std::move(other.hostExecutable_)),
      job_(std::exchange(other.job_, nullptr)),
      process_(std::exchange(other.process_, nullptr)),
      pid_(std::exchange(other.pid_, 0)),
      creationTime_(std::exchange(other.creationTime_, 0)),
      lastExitCode_(other.lastExitCode_),
      pipeName_(std::move(other.pipeName_)),
      hostSession_(std::move(other.hostSession_))
{
    other.options_.cleanupOnDestroy = false;
}

IsolatedHostFixture& IsolatedHostFixture::operator=(IsolatedHostFixture&& other) noexcept
{
    if (this != &other)
    {
        if (isRunning())
            kill(1);
        else
            resetHandles();

        options_ = std::move(other.options_);
        other.options_.cleanupOnDestroy = false;
        profileName_ = std::move(other.profileName_);
        profileRoot_ = std::move(other.profileRoot_);
        directory_ = std::move(other.directory_);
        hostExecutable_ = std::move(other.hostExecutable_);
        job_ = std::exchange(other.job_, nullptr);
        process_ = std::exchange(other.process_, nullptr);
        pid_ = std::exchange(other.pid_, 0);
        creationTime_ = std::exchange(other.creationTime_, 0);
        lastExitCode_ = other.lastExitCode_;
        pipeName_ = std::move(other.pipeName_);
        hostSession_ = std::move(other.hostSession_);
    }
    return *this;
}

std::filesystem::path IsolatedHostFixture::settingsFilePath() const
{
    return directory_ / L"LightHostModern.settings";
}

std::filesystem::path IsolatedHostFixture::sessionFilePath() const
{
    return directory_ / L"LightHostModern.settings.session.json";
}

std::filesystem::path IsolatedHostFixture::uiSettingsIniPath() const
{
    return directory_ / L"ui-settings.ini";
}

std::filesystem::path IsolatedHostFixture::profileJsonPath() const
{
    return directory_ / L"profile.json";
}

bool IsolatedHostFixture::isRunning() const noexcept
{
    if (!process_ || process_ == INVALID_HANDLE_VALUE)
        return false;
    return WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
}

void IsolatedHostFixture::writeLegacySettingsFixture()
{
    std::filesystem::create_directories(directory_);
    if (!fixtures::writeLegacyFixture(juce::File(juce::String(settingsFilePath().c_str()))))
        throw std::runtime_error("Failed to write legacy settings fixture.");
}

void IsolatedHostFixture::writeUiSettingsFixture(int count,
                                                 bool loadedFixture,
                                                 const std::filesystem::path& processorCache,
                                                 bool legacyLoadedFixture)
{
    std::filesystem::create_directories(directory_);
    const juce::File cacheFile = processorCache.empty()
        ? juce::File{}
        : juce::File(juce::String(processorCache.c_str()));
    const int rc = fixtures::writeUiFixture(
        juce::File(juce::String(settingsFilePath().c_str())),
        count,
        loadedFixture,
        cacheFile,
        legacyLoadedFixture);
    if (rc != 0)
        throw std::runtime_error("Failed to write UI settings fixture (code " + std::to_string(rc) + ").");
}

void IsolatedHostFixture::markSessionFailed()
{
    const int rc = fixtures::markSessionFailed(juce::File(juce::String(settingsFilePath().c_str())));
    if (rc != 0)
        throw std::runtime_error("Failed to mark session as failed (code " + std::to_string(rc) + ").");
}

void IsolatedHostFixture::writeSettingsXml(std::string_view utf8Xml)
{
    std::filesystem::create_directories(directory_);
    std::ofstream output(settingsFilePath(), std::ios::binary | std::ios::trunc);
    output.write(utf8Xml.data(), static_cast<std::streamsize>(utf8Xml.size()));
    output.close();
    if (!output)
        throw std::runtime_error("Failed writing settings XML file.");
}

void IsolatedHostFixture::writeUiIniValue(const std::wstring& section,
                                          const std::wstring& key,
                                          const std::wstring& value)
{
    std::filesystem::create_directories(directory_);
    if (!WritePrivateProfileStringW(section.c_str(), key.c_str(), value.c_str(), uiSettingsIniPath().c_str()))
        throw std::runtime_error("Failed writing UI INI value (" + std::to_string(GetLastError()) + ").");
}

std::wstring IsolatedHostFixture::readUiIniValue(const std::wstring& section,
                                                 const std::wstring& key,
                                                 const std::wstring& fallback) const
{
    std::wstring buffer(2048, L'\0');
    const DWORD count = GetPrivateProfileStringW(
        section.c_str(),
        key.c_str(),
        fallback.c_str(),
        buffer.data(),
        static_cast<DWORD>(buffer.size()),
        uiSettingsIniPath().c_str());
    buffer.resize(count);
    return buffer;
}

void IsolatedHostFixture::start(const std::vector<std::wstring>& extraArgs, DWORD startupTimeoutMs)
{
    if (isRunning())
        throw std::logic_error("Isolated host is already running.");

    resetHandles();
    pipeName_.clear();
    hostSession_.clear();
    pid_ = 0;
    creationTime_ = 0;

    std::error_code ec;
    if (hostExecutable_.empty() || !std::filesystem::is_regular_file(hostExecutable_, ec))
        throw std::runtime_error("Host executable does not exist.");

    std::filesystem::remove(profileJsonPath(), ec);

    job_ = CreateJobObjectW(nullptr, nullptr);
    if (!job_)
        throw std::runtime_error("Failed to create Win32 job object (" + std::to_string(GetLastError()) + ").");

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
    {
        const DWORD err = GetLastError();
        resetHandles();
        throw std::runtime_error("Failed to configure Win32 job object (" + std::to_string(err) + ").");
    }

    using lightHostModern::update::quoteArgument;
    std::wstring commandLine = quoteArgument(hostExecutable_.wstring())
        + L" --test-profile=" + profileName_
        + L" --profile-root=" + quoteArgument(profileRoot_.wstring());
    if (options_.passNoAudioFlag)
        commandLine += L" --no-audio";
    for (const auto& arg : extraArgs)
        commandLine += L" " + quoteArgument(arg);

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION procInfo{};
    const auto workingDir = hostExecutable_.parent_path();
    if (!CreateProcessW(hostExecutable_.c_str(),
                        commandLine.data(),
                        nullptr,
                        nullptr,
                        FALSE,
                        CREATE_SUSPENDED | CREATE_NO_WINDOW,
                        nullptr,
                        workingDir.empty() ? nullptr : workingDir.c_str(),
                        &startup,
                        &procInfo))
    {
        const DWORD err = GetLastError();
        resetHandles();
        throw std::runtime_error("Failed to launch isolated host (" + std::to_string(err) + ").");
    }

    process_ = procInfo.hProcess;
    pid_ = procInfo.dwProcessId;
    creationTime_ = queryProcessCreationTime(process_);

    bool commit = false;
    struct RollbackGuard
    {
        IsolatedHostFixture& self;
        bool& commit;
        ~RollbackGuard()
        {
            if (!commit)
                self.kill(1);
        }
    } rollback{*this, commit};

    if (!AssignProcessToJobObject(job_, process_))
    {
        const DWORD err = GetLastError();
        CloseHandle(procInfo.hThread);
        throw std::runtime_error("Failed assigning isolated host to job object (" + std::to_string(err) + ").");
    }

    if (ResumeThread(procInfo.hThread) == static_cast<DWORD>(-1))
    {
        const DWORD err = GetLastError();
        CloseHandle(procInfo.hThread);
        throw std::runtime_error("Failed resuming isolated host thread (" + std::to_string(err) + ").");
    }
    CloseHandle(procInfo.hThread);

    const ULONGLONG deadline = GetTickCount64() + startupTimeoutMs;
    const auto metadataPath = profileJsonPath();
    std::wstring discoveredPipe;

    for (;;)
    {
        if (WaitForSingleObject(process_, 0) == WAIT_OBJECT_0)
        {
            DWORD exitCode = 0;
            GetExitCodeProcess(process_, &exitCode);
            throw std::runtime_error("Isolated host exited before publishing profile.json (exit code "
                                     + std::to_string(exitCode) + ").");
        }

        const juce::File metaFile(juce::String(metadataPath.c_str()));
        if (metaFile.existsAsFile())
        {
            const auto parsed = lightHostModern::parseBoundedJson(metaFile);
            if (parsed.isObject())
            {
                const auto metaPid = parsed["pid"];
                const bool pidMatches = (metaPid.isInt() || metaPid.isInt64())
                    && static_cast<DWORD>(static_cast<juce::int64>(metaPid)) == pid_;
                const auto metaProfile = parsed["profile"].toString();
                const auto metaPipe = parsed["pipe"].toString();
                if (pidMatches && metaProfile == juce::String(profileName_.c_str()) && metaPipe.isNotEmpty())
                {
                    discoveredPipe = std::wstring(metaPipe.toWideCharPointer());
                    break;
                }
            }
        }

        if (GetTickCount64() >= deadline)
            throw std::runtime_error("Timed out waiting for isolated host profile.json.");

        Sleep(50);
    }

    const auto procRecord = inspectProcess(pid_);
    if (!procRecord || procRecord->creationTime != creationTime_)
        throw std::runtime_error("Isolated host process identity verification failed.");

    if (!procRecord->executablePath.empty()
        && !std::filesystem::equivalent(procRecord->executablePath, hostExecutable_, ec))
    {
        throw std::runtime_error("Isolated host executable path verification failed.");
    }

    if (!procRecord->commandLine.empty()
        && !containsIgnoreCase(procRecord->commandLine, L"--test-profile=" + profileName_))
    {
        throw std::runtime_error("Isolated host command-line profile verification failed.");
    }

    pipeName_ = std::move(discoveredPipe);

    RequestOptions helloOptions;
    helloOptions.timeoutMs = 5000;
    helloOptions.protocolVersion = options_.protocolVersion;
    const auto hello = sendHostRequest(pipeName_, "hello", {}, helloOptions);
    hostSession_ = hello["hostSession"].toString();
    if (hostSession_.isEmpty())
        throw std::runtime_error("Isolated host did not return a valid hostSession.");

    commit = true;
}

bool IsolatedHostFixture::waitForExit(DWORD timeoutMs, DWORD* exitCodeOut)
{
    if (!process_ || process_ == INVALID_HANDLE_VALUE)
    {
        if (exitCodeOut)
            *exitCodeOut = lastExitCode_;
        return true;
    }

    if (WaitForSingleObject(process_, timeoutMs) != WAIT_OBJECT_0)
        return false;

    DWORD exitCode = 0;
    GetExitCodeProcess(process_, &exitCode);
    lastExitCode_ = exitCode;
    if (exitCodeOut)
        *exitCodeOut = exitCode;
    resetHandles();
    return true;
}

DWORD IsolatedHostFixture::stop(DWORD shutdownTimeoutMs)
{
    if (!process_ || process_ == INVALID_HANDLE_VALUE)
        return lastExitCode_;

    DWORD exitCode = 0;
    if (waitForExit(0, &exitCode))
        return exitCode;

    if (!isProcessRunning(pid_, creationTime_))
    {
        kill(1);
        throw std::runtime_error("Isolated host process identity was lost before shutdown.");
    }

    try
    {
        RequestOptions quitOptions;
        quitOptions.session = hostSession_;
        quitOptions.timeoutMs = 5000;
        quitOptions.protocolVersion = options_.protocolVersion;
        const auto accepted = sendHostRequest(pipeName_, "quit-host", {}, quitOptions);
        const auto status = accepted["status"].toString();
        if (status != "ok" && status != "operation")
            throw std::runtime_error("quit-host returned unexpected status: " + status.toStdString());
    }
    catch (...)
    {
        kill(1);
        throw;
    }

    if (!waitForExit(shutdownTimeoutMs, &exitCode))
    {
        kill(1);
        throw std::runtime_error("Isolated host did not exit cleanly within shutdown timeout.");
    }

    return exitCode;
}

void IsolatedHostFixture::kill(UINT exitCode)
{
    if (job_ && job_ != INVALID_HANDLE_VALUE)
        TerminateJobObject(job_, exitCode);
    else if (process_ && process_ != INVALID_HANDLE_VALUE)
        TerminateProcess(process_, exitCode);

    if (process_ && process_ != INVALID_HANDLE_VALUE)
    {
        WaitForSingleObject(process_, 5000);
        GetExitCodeProcess(process_, &lastExitCode_);
    }

    resetHandles();
}

juce::var IsolatedHostFixture::request(const juce::String& command,
                                       const juce::Array<juce::var>& args,
                                       RequestOptions options) const
{
    if (pipeName_.empty())
        throw std::logic_error("IsolatedHostFixture has no active pipe endpoint.");
    if (options.session.isEmpty() && hostSession_.isNotEmpty())
        options.session = hostSession_;
    return sendHostRequest(pipeName_, command, args, options);
}

juce::var IsolatedHostFixture::mutate(const juce::String& command,
                                      const juce::Array<juce::var>& args,
                                      DWORD operationTimeoutMs,
                                      RequestOptions options) const
{
    const auto accepted = request(command, args, options);
    return waitHostOperation(pipeName_, accepted, operationTimeoutMs, options.protocolVersion);
}

juce::var IsolatedHostFixture::snapshot(DWORD timeoutMs) const
{
    RequestOptions options;
    options.timeoutMs = timeoutMs;
    return request("snapshot", {}, options);
}

void IsolatedHostFixture::resetHandles() noexcept
{
    if (process_ && process_ != INVALID_HANDLE_VALUE)
    {
        CloseHandle(process_);
        process_ = nullptr;
    }
    if (job_ && job_ != INVALID_HANDLE_VALUE)
    {
        CloseHandle(job_);
        job_ = nullptr;
    }
    pid_ = 0;
    creationTime_ = 0;
}

void IsolatedHostFixture::cleanupStaleUiProcesses() const noexcept
{
    if (profileName_.empty())
        return;

    try
    {
        const auto repoRoot = resolveRepoRoot();
        const auto matches = findProfileProcesses(profileName_, L"LightHostModernWinUI.exe");
        for (const auto& proc : matches)
        {
            if (proc.executablePath.empty())
                continue;
            const auto rel = proc.executablePath.lexically_relative(repoRoot);
            if (rel.empty() || rel.native().rfind(L"..", 0) == 0)
                continue;
            (void) terminateVerifiedProcess(proc.pid, proc.creationTime, proc.executablePath, 5000);
        }
    }
    catch (...)
    {
    }
}
}
