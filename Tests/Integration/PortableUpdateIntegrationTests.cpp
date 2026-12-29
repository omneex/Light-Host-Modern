#include "Harness/IntegrationHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <thread>
#include <stdexcept>

using namespace lightHostModern::tests::harness;
namespace fs = std::filesystem;
namespace
{
void portableCheck(bool ok, const char *error)
{
    if (!ok)
        throw std::runtime_error(error);
}
std::wstring portableWide(const juce::String &s)
{
    return std::wstring(s.toWideCharPointer());
}
juce::String portableString(const fs::path &p)
{
    return juce::String(p.c_str());
}
juce::File portableFile(const fs::path &p)
{
    return juce::File(portableString(p));
}
juce::var portableRead(const fs::path &p)
{
    auto j = juce::JSON::parse(portableFile(p));
    portableCheck(!j.isVoid(), "Cannot read fixture JSON");
    return j;
}
void portableWrite(const fs::path &p, const juce::var &v)
{
    portableCheck(portableFile(p).replaceWithText(juce::JSON::toString(v, true)),
                  "Cannot write fixture JSON");
}
struct PortableProcess
{
    HANDLE handle = nullptr;
    DWORD pid = 0;
    PortableProcess() = default;
    PortableProcess(const PortableProcess &) = delete;
    PortableProcess &operator=(const PortableProcess &) = delete;
    ~PortableProcess()
    {
        if (handle)
        {
            if (WaitForSingleObject(handle, 10000) == WAIT_TIMEOUT)
            {
                TerminateProcess(handle, 1);
                WaitForSingleObject(handle, 5000);
            }
            CloseHandle(handle);
        }
    }
    void start(const fs::path &exe, const std::vector<std::wstring> &args, const fs::path &cwd)
    {
        if (handle)
        {
            portableCheck(WaitForSingleObject(handle, 0) == WAIT_OBJECT_0, "Process still running");
            CloseHandle(handle);
            handle = nullptr;
        }
        std::wstring command = L"\"" + exe.wstring() + L"\"";
        for (const auto &arg : args)
        {
            portableCheck(arg.find_first_of(L"\"\r\n") == std::wstring::npos &&
                              (arg.empty() || arg.back() != L'\\'),
                          "Unsafe process argument");
            command += L" \"" + arg + L"\"";
        }
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        portableCheck(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                     nullptr, cwd.c_str(), &si, &pi) != FALSE,
                      "Cannot start fixture process");
        CloseHandle(pi.hThread);
        handle = pi.hProcess;
        pid = pi.dwProcessId;
    }
    bool wait(DWORD ms) const
    {
        return handle && WaitForSingleObject(handle, ms) == WAIT_OBJECT_0;
    }
    DWORD code() const
    {
        DWORD c = STILL_ACTIVE;
        if (handle)
            GetExitCodeProcess(handle, &c);
        return c;
    }
};
struct PortableEvent
{
    HANDLE h = nullptr;
    explicit PortableEvent(const std::wstring &n)
    {
        h = CreateEventW(nullptr, TRUE, FALSE, n.c_str());
        portableCheck(h && GetLastError() != ERROR_ALREADY_EXISTS, "Cannot create unique update event");
    }
    ~PortableEvent()
    {
        if (h)
            CloseHandle(h);
    }
};
struct PortableFixture
{
    fs::path root, packages, work, install, operation, profileRoot, profile, package, helper, baselinePath,
        candidatePath;
    std::wstring name, pipe;
    juce::String session;
    DWORD hostPid = 0, uiPid = 0;
    uint64_t hostCreated = 0, uiCreated = 0;
    std::string prefHash, uiHash;
    fs::path pref, ui;
    bool hashesReady = false;
    HANDLE cancel = nullptr;
    PortableProcess process;
    ~PortableFixture()
    {
        cleanup();
    }
    void cleanup() noexcept
    {
        try
        {
            if (cancel)
                SetEvent(cancel);
            if (hostPid && !pipe.empty())
            {
                try
                {
                    RequestOptions opts;
                    opts.session = session;
                    sendHostRequest(pipe, "quit-host", {}, opts);
                }
                catch (...)
                {
                }
            }
            if (!name.empty() && !install.empty())
                for (const auto &record : findProfileProcesses(name))
                {
                    auto p = record.executablePath.lexically_normal().wstring(),
                         base = install.lexically_normal().wstring() + L"\\";
                    if (_wcsnicmp(p.c_str(), base.c_str(), base.size()) == 0)
                        terminateVerifiedProcess(record.pid, record.creationTime, record.executablePath);
                }
        }
        catch (...)
        {
        }
        if (process.handle && !process.wait(10000))
        {
            TerminateProcess(process.handle, 1);
            process.wait(5000);
        }
    }
    juce::var result() const
    {
        return portableRead(operation / "update-result.json");
    }
    juce::var state(const juce::var &baseline) const
    {
        juce::var best = makeJsonObject({{"sequence", 0}, {"confirmed", baseline}});
        for (int slot = 0; slot < 2; slot++)
        {
            auto file = install / (L"portable-state-" + std::to_wstring(slot) + L".json");
            if (!fs::exists(file))
                continue;
            auto envelope = portableRead(file);
            auto body = envelope["body"].toString().toStdString();
            portableCheck(sha256Hex(body.data(), body.size()) == envelope["sha256"].toString().toStdString(),
                          "State checksum mismatch");
            auto decoded =
                juce::JSON::parse(juce::String::fromUTF8(body.data(), static_cast<int>(body.size())));
            if (static_cast<juce::int64>(decoded["sequence"]) > static_cast<juce::int64>(best["sequence"]))
                best = decoded;
        }
        return best;
    }
    void waitProfile(const fs::path &payload)
    {
        auto deadline = GetTickCount64() + 35000;
        while (GetTickCount64() < deadline)
        {
            try
            {
                auto info = juce::JSON::parse(portableFile(profile / "profile.json"));
                if (info.isVoid())
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    continue;
                }
                auto id = static_cast<DWORD>(static_cast<int>(info["pid"]));
                auto records = findProfileProcesses(name);
                const ProcessRecord *host = nullptr;
                const ProcessRecord *shell = nullptr;
                int uiCount = 0;
                for (const auto &r : records)
                {
                    if (r.pid == id && r.executablePath == payload / L"LightHostModern.exe")
                        host = &r;
                    if (_wcsicmp(r.exeName.c_str(), L"LightHostModernWinUI.exe") == 0 &&
                        _wcsnicmp(r.executablePath.c_str(), (install.wstring() + L"\\").c_str(),
                                  install.wstring().size() + 1) == 0)
                    {
                        shell = &r;
                        ++uiCount;
                    }
                }
                if (host && shell && uiCount == 1 && hasVisibleTopLevelWindow(shell->pid))
                {
                    const auto pipeText = info["pipe"].toString();
                    std::wstring pn(pipeText.toWideCharPointer());
                    auto snap = sendHostRequest(pn, "snapshot");
                    if (static_cast<DWORD>(static_cast<int>(snap["hostPid"])) == id)
                    {
                        portableCheck(!static_cast<bool>(snap["audioSelection"]["processingAvailable"]) &&
                                          !static_cast<bool>(snap["audioSelection"]["driverAvailable"]),
                                      "Fixture opened audio");
                        portableCheck(snap["appConfig"]["closeBehavior"].toString() == "quit",
                                      "Host preference lost");
                        hostPid = host->pid;
                        hostCreated = host->creationTime;
                        uiPid = shell->pid;
                        uiCreated = shell->creationTime;
                        pipe = pn;
                        session = snap["hostSession"].toString();
                        return;
                    }
                }
            }
            catch (const IpcError &)
            {
            }
            catch (const std::filesystem::filesystem_error &)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        throw std::runtime_error("Packaged host/UI startup timed out");
    }
    void stopProfile()
    {
        auto r = inspectProcess(hostPid);
        portableCheck(r && r->creationTime == hostCreated &&
                          r->commandLine.find(L"--test-profile=" + name) != std::wstring::npos,
                      "Host ownership changed");
        RequestOptions opts;
        opts.session = session;
        sendHostRequest(pipe, "quit-host", {}, opts);
        auto deadline = GetTickCount64() + 20000;
        while (isProcessRunning(hostPid, hostCreated) && GetTickCount64() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        portableCheck(!isProcessRunning(hostPid, hostCreated), "Host shutdown timed out");
        deadline = GetTickCount64() + 15000;
        while (isProcessRunning(uiPid, uiCreated) && GetTickCount64() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        portableCheck(!isProcessRunning(uiPid, uiCreated), "UI shutdown timed out");
        hostPid = uiPid = 0;
    }
};
} // namespace

TEST_CASE("Signed portable update lifecycle", "[.package][portable-update]")
{
    const auto paths = resolveTestBinaryPaths();
    auto pkgEnv = getEnvironmentVariableValue(L"LIGHTHOST_PORTABLE_PACKAGE_DIRECTORY");
    REQUIRE_FALSE(pkgEnv.empty());
    PortableFixture f;
    f.root = paths.repoRoot;
    f.packages = fs::absolute(pkgEnv).lexically_normal();
    REQUIRE(fs::is_directory(f.packages));
    REQUIRE_FALSE(pathContainsReparsePoint(f.packages));
    auto versionEnv = getEnvironmentVariableValue(L"LIGHTHOST_PORTABLE_EXPECTED_VERSION");
    auto version = versionEnv.empty() ? std::wstring(L"2.0.0") : versionEnv;
    REQUIRE(version.find_first_not_of(L"0123456789.") == std::wstring::npos);
    int major = 0, minor = 0, patch = 0;
    wchar_t extra = 0;
    REQUIRE(swscanf_s(version.c_str(), L"%d.%d.%d%c", &major, &minor, &patch, &extra, 1) == 3);
    REQUIRE((major > 1 || (major == 1 && (minor > 9 || (minor == 9 && patch > 9)))));
    const auto suffix = portableWide(juce::Uuid().toString().removeCharacters("-"));
    f.name = L"portable-update-" + suffix;
    auto outEnv = getEnvironmentVariableValue(L"LIGHTHOST_PORTABLE_OUTPUT_DIRECTORY");
    f.work =
        fs::absolute(outEnv.empty() ? paths.repoRoot / L"out" / (L"portable-update-integration-" + suffix)
                                    : fs::path(outEnv))
            .lexically_normal();
    auto out = fs::absolute(paths.repoRoot / L"out").lexically_normal().wstring() + L"\\";
    auto work = f.work.wstring();
    REQUIRE(_wcsnicmp(work.c_str(), out.c_str(), out.size()) == 0);
    REQUIRE_FALSE(fs::exists(f.work));
    REQUIRE_FALSE(pathContainsReparsePoint(f.work));
    f.install = f.work / L"portable";
    f.operation = f.work / L"operation";
    f.profileRoot = f.work / L"profiles";
    f.profile = f.profileRoot / f.name;
    fs::create_directories(f.operation);
    fs::create_directories(f.profile);
    REQUIRE(portableFile(f.work / L"FIXTURE-ONLY.txt")
                .replaceWithText(
                    "Never publish. Baseline uses unchanged current release binaries with synthetic initial "
                    "inventory version 1.9.9. Candidate ZIP and signatures are exact release artifacts. This "
                    "does not certify historical-version migration or power-loss recovery."));
    auto helperEnv = getEnvironmentVariableValue(L"LIGHTHOST_PORTABLE_BASELINE_HELPER");
    f.helper = helperEnv.empty() ? paths.baselineHelperExe : fs::path(helperEnv);
    REQUIRE(fs::exists(f.helper));
    juce::Array<juce::var> scenarios;
    auto passed = [&](const char *name)
    { scenarios.add(makeJsonObject({{"name", name}, {"status", "passed"}})); };
    auto writeReport = [&](bool ok, const juce::String &error)
    {
        if (error.isNotEmpty())
            scenarios.add(makeJsonObject(
                {{"name", "Portable update integration"}, {"status", "failed"}, {"error", error}}));
        auto report = makeJsonObject(
            {{"passed", ok},
             {"package", portableString(f.packages)},
             {"version", juce::String(version.c_str())},
             {"profile", portableString(f.profile)},
             {"trust", "compiled production trustedUpdateKeys; exact release manifest; no key export or "
                       "trust override"},
             {"baseline", "Synthetic inventory 1.9.9 with unchanged current package binaries and test-only "
                          "helper version gate"},
             {"recovery", "Interrupted-launch descriptor simulation; not VM power-loss certification"},
             {"fixtureHelper", portableString(f.helper)},
             {"fixtureHelperSha256", juce::String(sha256FileHex(f.helper))},
             {"scenarios", juce::var(scenarios)}});
        portableWrite(f.work / L"result.json", report);
    };
    try
    {
        auto marker = juce::Uuid().toString().removeCharacters("-");
        REQUIRE(portableFile(f.profile / L"LightHostModern.settings")
                    .replaceWithText("<PROPERTIES><VALUE name=\"portableUpdateSentinel\" val=\"" + marker +
                                     "\"/><VALUE name=\"closeBehavior\" val=\"quit\"/></PROPERTIES>"));
        REQUIRE(portableFile(f.profile / L"retained-user-data.bin").replaceWithText(marker));
        REQUIRE(portableFile(f.profile / L"ui-settings.ini")
                    .replaceWithText("[Localization]\r\nLanguage=en-us\r\n[UpdateTestSentinel]\r\nToken=" +
                                     marker + "\r\n"));
        f.pref = fs::path(getEnvironmentVariableValue(L"APPDATA")) / L"LightHostModern" /
                 L"LightHostModern.settings";
        f.ui =
            fs::path(getEnvironmentVariableValue(L"LOCALAPPDATA")) / L"LightHostModern" / L"ui-settings.ini";
        f.prefHash = sha256FileHexOrEmpty(f.pref);
        f.uiHash = sha256FileHexOrEmpty(f.ui);
        f.hashesReady = true;
        const auto portableName = L"LightHostModern-v" + version + L"-Portable.zip";
        auto metadata = portableRead(f.packages / L"release-artifacts.json");
        REQUIRE(static_cast<int>(metadata["formatVersion"]) == 1);
        juce::var artifact;
        int matches = 0;
        if (auto *a = metadata["artifacts"].getArray())
            for (const auto &item : *a)
                if (item["name"].toString() == juce::String(portableName.c_str()) &&
                    item["distribution"].toString() == "portable")
                {
                    artifact = item;
                    matches++;
                }
        REQUIRE(matches == 1);
        REQUIRE(artifact["version"].toString() == juce::String(version.c_str()));
        REQUIRE(artifact["architecture"].toString() == "x64");
        for (const auto &filename :
             {portableName, std::wstring(L"update-manifest.json"), std::wstring(L"update-manifest.sig")})
            fs::copy_file(f.packages / filename, f.operation / filename);
        f.package = f.operation / portableName;
        auto packageHash = sha256FileHex(f.package);
        REQUIRE("sha256:" + packageHash == artifact["digest"].toString().toStdString());
        REQUIRE(fs::file_size(f.package) ==
                static_cast<uintmax_t>(static_cast<juce::int64>(artifact["size"])));
        auto args = [&](std::wstring mode)
        {
            return std::vector<std::wstring>{L"--mode",         mode,
                                             L"--operation",    f.operation.wstring(),
                                             L"--package",      f.package.wstring(),
                                             L"--distribution", L"portable",
                                             L"--version",      L"v" + version,
                                             L"--size",         portableWide(artifact["size"].toString()),
                                             L"--sha256",       portableWide(artifact["digest"].toString())};
        };
        f.process.start(paths.updateHelperExe, args(L"validate-signed"), f.work);
        REQUIRE(f.process.wait(60000));
        REQUIRE(f.process.code() == 0);
        REQUIRE(f.result()["state"].toString() == "validated");
        passed("Production helper validates exact release ZIP and manifest with compiled trust roots");
        f.process.start(paths.updateHelperExe, args(L"apply"), f.work);
        REQUIRE(f.process.wait(60000));
        REQUIRE(f.process.code() != 0);
        REQUIRE(f.result()["state"].toString() == "downgrade_refused");
        passed("Production helper refuses same-version update before touching any host");
        extractZipArchive(f.package, f.install);
        REQUIRE_FALSE(treeContainsReparsePoint(f.install));
        auto layout = portableRead(f.install / L"portable-layout.json");
        auto candidate = layout["initial"];
        auto candidateId = portableWide(candidate["id"].toString());
        REQUIRE_FALSE(candidateId.empty());
        REQUIRE(candidateId.find_first_not_of(
                    L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") ==
                std::wstring::npos);
        REQUIRE(candidateId != L".");
        REQUIRE(candidateId != L"..");
        REQUIRE(candidateId.back() != L'.');
        auto baselineId = L"1.9.9-" + suffix;
        f.candidatePath = f.install / L"versions" / candidateId;
        f.baselinePath = f.install / L"versions" / baselineId;
        REQUIRE_FALSE(pathContainsReparsePoint(f.candidatePath));
        REQUIRE_FALSE(pathContainsReparsePoint(f.baselinePath));
        fs::rename(f.candidatePath, f.baselinePath);
        auto inventoryPath = f.baselinePath / L"payload-manifest.json";
        auto inventory = portableRead(inventoryPath);
        setJsonProperty(inventory, "version", "1.9.9");
        portableWrite(inventoryPath, inventory);
        auto baseline = makeJsonObject({{"id", juce::String(baselineId.c_str())},
                                        {"inventoryHash", juce::String(sha256FileHex(inventoryPath))}});
        setJsonProperty(layout, "initial", baseline);
        portableWrite(f.install / L"portable-layout.json", layout);
        auto launcher = f.install / L"LightHostModern.exe";
        auto launcherHash = sha256FileHex(launcher),
             baselineHash = sha256FileHex(f.baselinePath / L"LightHostModern.exe");
        REQUIRE(portableFile(f.install / L"user-settings.json").replaceWithText(marker));
        auto launch = [&]
        {
            f.process.start(
                launcher,
                {L"--show-ui", L"--test-profile=" + f.name, L"--profile-root=" + f.profileRoot.wstring()},
                f.work);
            portableCheck(f.process.wait(25000) && f.process.code() == 0, "Stable launcher failed");
        };
        auto preserved = [&]
        {
            REQUIRE(sha256FileHex(launcher) == launcherHash);
            REQUIRE(sha256FileHex(f.baselinePath / L"LightHostModern.exe") == baselineHash);
            REQUIRE(portableFile(f.profile / L"retained-user-data.bin").loadFileAsString() == marker);
            auto xml = juce::XmlDocument::parse(portableFile(f.profile / L"LightHostModern.settings"));
            REQUIRE(xml != nullptr);
            int found = 0;
            for (auto *child : xml->getChildIterator())
                if (child->getStringAttribute("name") == "portableUpdateSentinel" &&
                    child->getStringAttribute("val") == marker)
                    ++found;
            REQUIRE(found == 1);
            REQUIRE(portableFile(f.profile / L"ui-settings.ini").loadFileAsString().contains(marker));
            REQUIRE(portableFile(f.install / L"user-settings.json").loadFileAsString() == marker);
        };
        launch();
        f.waitProfile(f.baselinePath);
        passed("Packaged launcher starts actual host and WinUI in a separate profile with audio suspended");
        auto runApply = [&](bool armIt)
        {
            auto eventName = L"Local\\LightHostModernUpdate-" +
                             portableWide(juce::Uuid().toString().removeCharacters("-"));
            PortableEvent arm(eventName + L"-arm"), cancel(eventName + L"-cancel"),
                ready(eventName + L"-ready");
            f.cancel = cancel.h;
            struct CancelGuard
            {
                PortableFixture &fixture;
                HANDLE event;
                ~CancelGuard()
                {
                    SetEvent(event);
                    fixture.cancel = nullptr;
                }
            } guard{f, cancel.h};
            auto arguments = args(L"apply");
            auto add = [&](std::wstring k, std::wstring v)
            {
                arguments.push_back(std::move(k));
                arguments.push_back(std::move(v));
            };
            add(L"--host-pid", std::to_wstring(f.hostPid));
            add(L"--host-created", std::to_wstring(f.hostCreated));
            add(L"--ui-pid", std::to_wstring(f.uiPid));
            add(L"--ui-created", std::to_wstring(f.uiCreated));
            add(L"--events", eventName);
            add(L"--test-profile", f.name);
            add(L"--profile-root", f.profileRoot.wstring());
            f.process.start(f.helper, arguments, f.work);
            REQUIRE(WaitForSingleObject(ready.h, 60000) == WAIT_OBJECT_0);
            REQUIRE(f.result()["state"].toString() == "ready");
            REQUIRE(f.state(baseline)["candidate"]["id"].toString().isEmpty());
            REQUIRE(isProcessRunning(f.hostPid, f.hostCreated));
            REQUIRE(isProcessRunning(f.uiPid, f.uiCreated));
            if (!armIt)
            {
                SetEvent(cancel.h);
                REQUIRE(f.process.wait(15000));
                REQUIRE(f.result()["state"].toString() == "cancelled");
                REQUIRE(isProcessRunning(f.hostPid, f.hostCreated));
                REQUIRE(isProcessRunning(f.uiPid, f.uiCreated));
                REQUIRE(f.state(baseline)["candidate"]["id"].toString().isEmpty());
            }
            else
            {
                SetEvent(arm.h);
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                REQUIRE_FALSE(f.process.wait(0));
                REQUIRE(f.result()["state"].toString() == "ready");
                REQUIRE(f.state(baseline)["candidate"]["id"].toString().isEmpty());
                f.stopProfile();
                REQUIRE(f.process.wait(60000));
                REQUIRE(f.process.code() == 0);
                const auto result = f.result();
                REQUIRE(result["state"].toString() == "completed");
                REQUIRE(result["phase"].toString() == "apply");
                REQUIRE(result["portableCandidate"]["id"].toString() == candidate["id"].toString());
                REQUIRE(result["portableCandidate"]["inventoryHash"].toString() == candidate["inventoryHash"].toString());
                REQUIRE(f.state(baseline)["confirmed"]["id"].toString() == candidate["id"].toString());
            }
            f.cancel = nullptr;
        };
        runApply(false);
        preserved();
        passed("Cancellation after authenticated prepare preserves running host, UI, profile and confirmed "
               "payload");
        const auto oldPid = f.hostPid;
        runApply(true);
        f.waitProfile(f.candidatePath);
        REQUIRE(f.hostPid != oldPid);
        auto state = f.state(baseline);
        REQUIRE(state["confirmed"]["id"].toString() == candidate["id"].toString());
        REQUIRE(state["previous"]["id"].toString() == baseline["id"].toString());
        REQUIRE(state["candidate"]["id"].toString().isEmpty());
        REQUIRE_FALSE(static_cast<bool>(state["launching"]));
        preserved();
        passed("Real helper arm plus host/UI exit activates release, restarts stable launcher and confirms "
               "candidate");
        passed("Host preference, host/UI sentinels and arbitrary profile/root user files survive the update");
        f.stopProfile();
        auto next = static_cast<juce::int64>(state["sequence"]) + 1;
        auto body = makeJsonObject({{"sequence", next},
                                    {"confirmed", baseline},
                                    {"previous", makeJsonObject({{"id", ""}, {"inventoryHash", ""}})},
                                    {"candidate", candidate},
                                    {"launching", true}});
        auto bodyString = juce::JSON::toString(body, true).toStdString();
        portableWrite(
            f.install / (L"portable-state-" + std::to_wstring(next % 2) + L".json"),
            makeJsonObject({{"body", juce::String::fromUTF8(bodyString.c_str())},
                            {"sha256", juce::String(sha256Hex(bodyString.data(), bodyString.size()))}}));
        launch();
        f.waitProfile(f.baselinePath);
        state = f.state(baseline);
        REQUIRE(state["confirmed"]["id"].toString() == baseline["id"].toString());
        REQUIRE(state["candidate"]["id"].toString().isEmpty());
        REQUIRE_FALSE(static_cast<bool>(state["launching"]));
        preserved();
        f.stopProfile();
        passed("Actual launcher recovers an interrupted candidate through previous complete payload and "
               "retains profile");
        REQUIRE(sha256FileHex(f.package) == packageHash);
        REQUIRE(sha256FileHex(f.packages / portableName) == packageHash);
        REQUIRE(sha256FileHexOrEmpty(f.pref) == f.prefHash);
        REQUIRE(sha256FileHexOrEmpty(f.ui) == f.uiHash);
        writeReport(true, {});
    }
    catch (const std::exception &e)
    {
        f.cleanup();
        if (f.hashesReady)
        {
            CHECK(sha256FileHexOrEmpty(f.pref) == f.prefHash);
            CHECK(sha256FileHexOrEmpty(f.ui) == f.uiHash);
        }
        try
        {
            writeReport(false, juce::String::fromUTF8(e.what()));
        }
        catch (...)
        {
        }
        throw;
    }
    catch (...)
    {
        f.cleanup();
        if (f.hashesReady)
        {
            CHECK(sha256FileHexOrEmpty(f.pref) == f.prefHash);
            CHECK(sha256FileHexOrEmpty(f.ui) == f.uiHash);
        }
        try
        {
            writeReport(false, "A portable integration assertion failed; see Catch output.");
        }
        catch (...)
        {
        }
        throw;
    }
}
