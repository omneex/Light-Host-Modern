#include "UpdateHelperAuthority.h"
#include "UpdateService.h"
#include "Harness/WinRtTestInit.h"
#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <fstream>
#include <string>

LIGHTHOST_REGISTER_WINRT_LISTENER();

using namespace lightHostModern::update;
namespace fs = std::filesystem;

namespace
{
struct AuthorityCliPaths
{
    std::string host;
    std::string helper;
    std::string winui;
    std::string scanner;
    std::string launcher;
};

AuthorityCliPaths cliPaths;

struct AuthorityExecutables
{
    fs::path host;
    fs::path helper;
    fs::path winui;
    fs::path scanner;
    fs::path launcher;
};

fs::path resolveExecutablePath(const std::string& cliValue, const wchar_t* envName)
{
    if (!cliValue.empty())
        return fs::path(winrt::to_hstring(cliValue).c_str());

    wchar_t value[32768]{};
    const auto length = GetEnvironmentVariableW(envName, value, 32768);
    if (length > 0 && length < 32768)
        return fs::path(value);
    return {};
}

AuthorityExecutables requireExecutables()
{
    AuthorityExecutables result{
        resolveExecutablePath(cliPaths.host, L"LIGHTHOST_HOST_EXE"),
        resolveExecutablePath(cliPaths.helper, L"LIGHTHOST_UPDATE_HELPER_EXE"),
        resolveExecutablePath(cliPaths.winui, L"LIGHTHOST_WINUI_EXE"),
        resolveExecutablePath(cliPaths.scanner, L"LIGHTHOST_SCANNER_EXE"),
        resolveExecutablePath(cliPaths.launcher, L"LIGHTHOST_LAUNCHER_EXE")
    };
    REQUIRE(!result.host.empty());
    REQUIRE(!result.helper.empty());
    REQUIRE(!result.winui.empty());
    REQUIRE(!result.scanner.empty());
    REQUIRE(!result.launcher.empty());
    REQUIRE(fs::exists(result.host));
    REQUIRE(fs::exists(result.helper));
    REQUIRE(fs::exists(result.winui));
    REQUIRE(fs::exists(result.scanner));
    REQUIRE(fs::exists(result.launcher));
    return result;
}

fs::path uniqueAuthorityDirectory()
{
    static std::atomic<unsigned> sequence{0};
    return fs::temp_directory_path()
        / (L"update-helper-authority-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++sequence));
}

struct FixtureDirectory
{
    fs::path path = uniqueAuthorityDirectory();
    FixtureDirectory()
    {
        REQUIRE(fs::create_directories(path));
    }
    ~FixtureDirectory()
    {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

struct FixtureHost
{
    Handle process;
    FixtureHost(const fs::path& executable, const fs::path& profiles)
    {
        auto command = quoteArgument(executable.wstring()) + L" --test-profile=helper-authority --profile-root="
            + quoteArgument(profiles.wstring()) + L" --no-audio";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};
        windowsCheck(CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, executable.parent_path().c_str(), &startup, &info), "test_host_start_failed");
        Handle thread(info.hThread);
        process = Handle(info.hProcess);
    }
    ~FixtureHost()
    {
        if (WaitForSingleObject(process.value, 0) == WAIT_TIMEOUT)
        {
            TerminateProcess(process.value, 1);
            WaitForSingleObject(process.value, 5000);
        }
    }
};

template<class Work>
void expectError(const char* code, Work&& work)
{
    try
    {
        work();
    }
    catch (const Error& error)
    {
        INFO(error.what());
        REQUIRE(error.code == code);
        return;
    }
    catch (const winrt::hresult_error& error)
    {
        const auto message = winrt::to_string(error.message());
        INFO(message);
        REQUIRE(message == code);
        return;
    }
    FAIL("Expected error: " << code);
}

void writeTextFile(const fs::path& path, const std::string& bytes)
{
    std::ofstream out(path, std::ios::binary);
    out << bytes;
    out.close();
    REQUIRE(bool(out));
}

struct TestSigningKey
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    std::string blobHex;
    TrustedUpdateKey trusted;

    static std::string hex(const std::vector<unsigned char>& bytes)
    {
        std::string result;
        for (const auto byte : bytes)
        {
            result += "0123456789abcdef"[byte >> 4];
            result += "0123456789abcdef"[byte & 15];
        }
        return result;
    }

    TestSigningKey()
    {
        require(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_RSA_ALGORITHM, nullptr, 0) >= 0, "test_key_failed");
        require(BCryptGenerateKeyPair(algorithm, &key, 2048, 0) >= 0 && BCryptFinalizeKeyPair(key, 0) >= 0, "test_key_failed");
        ULONG size = 0;
        require(BCryptExportKey(key, nullptr, BCRYPT_RSAPUBLIC_BLOB, nullptr, 0, &size, 0) >= 0, "test_key_failed");
        std::vector<unsigned char> blob(size);
        require(BCryptExportKey(key, nullptr, BCRYPT_RSAPUBLIC_BLOB, blob.data(), size, &size, 0) >= 0, "test_key_failed");
        blobHex = hex(blob);
        trusted = {"ephemeral-test-only", blobHex};
    }

    ~TestSigningKey()
    {
        if (key)
            BCryptDestroyKey(key);
        if (algorithm)
            BCryptCloseAlgorithmProvider(algorithm, 0);
    }

    std::string sign(const std::string& body) const
    {
        Sha256 hash;
        hash.append(body.data(), body.size());
        const auto wide = hash.finish();
        std::vector<unsigned char> digest;
        for (size_t i = 0; i < wide.size(); i += 2)
        {
            const auto hexByte = wide.substr(i, 2);
            digest.push_back(static_cast<unsigned char>(std::stoul(std::string(hexByte.begin(), hexByte.end()), nullptr, 16)));
        }
        BCRYPT_PKCS1_PADDING_INFO padding{BCRYPT_SHA256_ALGORITHM};
        ULONG size = 0;
        require(BCryptSignHash(key, &padding, digest.data(), static_cast<ULONG>(digest.size()), nullptr, 0, &size, BCRYPT_PAD_PKCS1) >= 0, "test_key_failed");
        std::vector<unsigned char> signature(size);
        require(BCryptSignHash(key, &padding, digest.data(), static_cast<ULONG>(digest.size()), signature.data(), size, &size, BCRYPT_PAD_PKCS1) >= 0, "test_key_failed");
        return hex(signature);
    }
};

struct SignedReleaseFixture
{
    fs::path metadataFile;
    std::string msiName = "LightHostModern-2.0.1-Setup.msi";
    std::string zipName = "LightHostModern-v2.0.1-Portable.zip";
};

SignedReleaseFixture writeSignedReleaseFixture(const fs::path& directory,
                                                 const TestSigningKey& signingKey,
                                                 Distribution localDistribution = Distribution::portable)
{
    fs::create_directories(directory);
    SignedReleaseFixture fixture;
    const auto msiPath = directory / winrt::to_hstring(fixture.msiName).c_str();
    const auto zipPath = directory / winrt::to_hstring(fixture.zipName).c_str();
    writeTextFile(msiPath, "msi-fixture-bytes");
    writeTextFile(zipPath, "zip-fixture-bytes");
    const auto msiDigest = "sha256:" + winrt::to_string(fileDigest(msiPath));
    const auto zipDigest = "sha256:" + winrt::to_string(fileDigest(zipPath));
    const auto msiSize = fs::file_size(msiPath);
    const auto zipSize = fs::file_size(zipPath);

    const std::string manifest = "{"
        "\"formatVersion\":1,"
        "\"minimumLauncher\":1,"
        "\"architecture\":\"x64\","
        "\"version\":\"2.0.1\","
        "\"keyId\":\"ephemeral-test-only\","
        "\"portableInventorySha256\":\"" + std::string(64, '0') + "\","
        "\"artifacts\":["
            "{\"name\":\"" + fixture.msiName + "\",\"size\":" + std::to_string(msiSize) + ",\"digest\":\"" + msiDigest + "\"},"
            "{\"name\":\"" + fixture.zipName + "\",\"size\":" + std::to_string(zipSize) + ",\"digest\":\"" + zipDigest + "\"}"
        "]}";
    writeTextFile(directory / L"update-manifest.json", manifest);
    writeTextFile(directory / L"update-manifest.sig", signingKey.sign(manifest));

    fixture.metadataFile = directory / L"update-fixture.json";
    const auto escapedPath = [&](const fs::path& p) {
        std::string result;
        for (const char c : p.string())
        {
            if (c == '\\' || c == '"')
                result.push_back('\\');
            result.push_back(c);
        }
        return result;
    };
    const auto& localPackagePath = localDistribution == Distribution::installed ? msiPath : zipPath;
    const std::string metadata = "{"
        "\"tag_name\":\"v2.0.1\","
        "\"html_url\":\"https://github.com/omneex/Light-Host-Modern/releases/tag/v2.0.1\","
        "\"reportedCurrentVersion\":\"2.0.0\","
        "\"localPackage\":\"" + escapedPath(localPackagePath) + "\","
        "\"chunkDelayMs\":0,"
        "\"assets\":["
            "{\"name\":\"" + fixture.msiName + "\",\"size\":" + std::to_string(msiSize) + ",\"digest\":\"" + msiDigest + "\","
            "\"browser_download_url\":\"https://github.com/heide-oficial/Light-Host-Modern/releases/download/v2.0.1/" + fixture.msiName + "\"},"
            "{\"name\":\"" + fixture.zipName + "\",\"size\":" + std::to_string(zipSize) + ",\"digest\":\"" + zipDigest + "\","
            "\"browser_download_url\":\"https://github.com/heide-oficial/Light-Host-Modern/releases/download/v2.0.1/" + fixture.zipName + "\"}"
        "]}";
    writeTextFile(fixture.metadataFile, metadata);
    return fixture;
}

bool hasAnyHelperResult(const fs::path& updatesRoot)
{
    std::error_code ec;
    if (!fs::exists(updatesRoot, ec))
        return false;
    for (const auto& entry : fs::recursive_directory_iterator(updatesRoot, ec))
        if (entry.path().filename() == L"update-result.json")
            return true;
    return false;
}

void assertPublicOnlyAndRefusedDownload(const std::shared_ptr<lightHostModern::ui::UpdateService>& service,
                                        const fs::path& updatesRoot,
                                        const char* context)
{
    INFO(context);
    REQUIRE(service->latest.available);
    REQUIRE(service->latest.version == L"v2.0.1");
    REQUIRE(service->latest.releaseUrl == L"https://github.com/omneex/Light-Host-Modern/releases/tag/v2.0.1");
    REQUIRE(service->latest.artifactUrl.empty());
    REQUIRE(!service->updatePeer());
    expectError("process_mismatch", [&] { service->downloadAsync([](auto) {}).get(); });
    REQUIRE(service->lastError == "process_mismatch");
    REQUIRE(!hasAnyHelperResult(updatesRoot));
}

void testLayout(Distribution distribution, const AuthorityExecutables& executables)
{
    FixtureDirectory root;
    const auto staging = root.path / L"payload";
    const auto shellRelative = fs::path(L"WinUI/x64/Release/LightHostModern.WinUI/LightHostModernWinUI.exe");
    fs::create_directories((staging / shellRelative).parent_path());
    fs::copy_file(executables.host, staging / L"LightHostModern.exe");
    fs::copy_file(executables.helper, staging / L"LightHostModernUpdateHelper.exe");
    fs::copy_file(executables.winui, staging / shellRelative);

    auto payload = staging;
    std::string inventory;
    std::string initialLayout;
    if (distribution == Distribution::portable)
    {
        fs::copy_file(executables.scanner, staging / L"LightHostModernScanner.exe");
        fs::copy_file(executables.launcher, root.path / L"LightHostModern.exe");
        const std::string release = R"({"name":"LightHostModern","version":"2.0.0","platform":"x64"})";
        writeTextFile(staging / L"release-info.json", release);
        writeTextFile(root.path / L"release-info.json", release);
        inventory = R"({"formatVersion":1,"version":"2.0.0","platform":"x64","files":[)";
        const auto entry = [&](const fs::path& relative) {
            return "{\"path\":\"" + relative.generic_string() + "\",\"size\":" + std::to_string(fs::file_size(staging / relative))
                + ",\"sha256\":\"" + winrt::to_string(fileDigest(staging / relative)) + "\"}";
        };
        inventory += entry(L"LightHostModern.exe") + ',' + entry(L"LightHostModernScanner.exe") + ','
            + entry(L"LightHostModernUpdateHelper.exe") + ',' + entry(shellRelative) + ',' + entry(L"release-info.json") + "]}";
        const auto inventoryPath = staging / L"payload-manifest.json";
        writeTextFile(inventoryPath, inventory);
        const auto hash = winrt::to_string(fileDigest(inventoryPath));
        const auto id = "2.0.0-" + hash.substr(0, 24);
        fs::create_directory(root.path / L"versions");
        payload = root.path / L"versions" / id;
        fs::rename(staging, payload);
        initialLayout = "{\"formatVersion\":1,\"launcherVersion\":1,\"initial\":{\"id\":\""
            + id + "\",\"inventoryHash\":\"" + hash + "\"}}";
        writeTextFile(root.path / L"portable-layout.json", initialLayout);
    }

    auto paths = resolveUpdatePaths(payload / shellRelative, false);
    REQUIRE(paths.host == payload / L"LightHostModern.exe");
    REQUIRE(paths.portableRoot.empty() == (distribution == Distribution::installed));
    // The flat fixture exercises the installed verifier without registering a test MSI.
    if (distribution == Distribution::installed)
        paths.distribution = Distribution::installed;
    REQUIRE(paths.distribution == distribution);
    const auto digest = trustedHelperDigest(paths);
    if (distribution == Distribution::portable)
    {
        const auto inventoryPath = payload / L"payload-manifest.json";
        const auto layoutPath = root.path / L"portable-layout.json";
        const auto originalHash = winrt::to_string(fileDigest(inventoryPath));
        writeTextFile(inventoryPath, R"({"formatVersion":1,"platform":"x64","files":[]})");
        expectError("helper_identity_mismatch", [&] { (void)trustedHelperDigest(paths); });
        auto incompleteInventoryLayout = initialLayout;
        incompleteInventoryLayout.replace(incompleteInventoryLayout.find(originalHash), originalHash.size(),
            winrt::to_string(fileDigest(inventoryPath)));
        writeTextFile(layoutPath, incompleteInventoryLayout);
        expectError("helper_identity_mismatch", [&] { (void)trustedHelperDigest(paths); });
        writeTextFile(inventoryPath, inventory);
        writeTextFile(layoutPath, initialLayout);
    }

    const auto profiles = root.path / L"profiles";
    FixtureHost running(paths.host, profiles);
    const auto profile = profiles / L"helper-authority" / L"profile.json";
    const auto deadline = GetTickCount64() + 10000;
    while (!fs::exists(profile) && GetTickCount64() < deadline && WaitForSingleObject(running.process.value, 0) == WAIT_TIMEOUT)
        Sleep(50);
    const auto metadata = lightHostModern::ipc::parseObject(readSmallFile(profile));
    const auto pipe = std::wstring(metadata.GetNamedString(L"pipe"));
    auto client = std::make_shared<lightHostModern::ipc::ClientState>();
    std::shared_ptr<const lightHostModern::ipc::PipePeer> peer;
    const auto snapshot = winrt::to_string(lightHostModern::ipc::requestAsync(client, pipe, "snapshot-manifest", 5000, {}, &peer).get());
    REQUIRE(peer != nullptr);
    REQUIRE(peer->pid == GetProcessId(running.process.value));
    REQUIRE(lightHostModern::ipc::matchesReportedPeer(*peer,
        lightHostModern::ipc::extractNumber(snapshot, "hostPid"),
        lightHostModern::ipc::extractString(snapshot, "hostCreated")));
    const auto creation = peer->created;

    for (const bool copyToCache : {false, true})
    {
        const auto operation = root.path / (copyToCache ? L"cached" : L"direct");
        fs::create_directory(operation);
        const auto result = operation / L"update-result.json";
        const std::vector<std::wstring> arguments{
            L"--mode", L"validate-signed", L"--operation", operation.wstring(),
            L"--package", (operation / L"missing-package").wstring(), L"--distribution",
            distribution == Distribution::installed ? L"installed" : L"portable", L"--version", L"v2.0.0", L"--size", L"1"
        };
        const auto launch = [&](uint64_t created) {
            return launchVerifiedUpdateHelper(paths, peer->process.get(), created, digest, operation, copyToCache, arguments);
        };
        const auto assertNotStarted = [&] {
            REQUIRE(!fs::exists(result));
            REQUIRE(!fs::exists(operation / paths.helper.filename()));
        };
        expectError("process_mismatch", [&] { (void)launch(creation + 1); });
        assertNotStarted();
        expectError("process_mismatch", [&] {
            (void)launchVerifiedUpdateHelper(paths, GetCurrentProcess(), processCreation(GetCurrentProcess()),
                digest, operation, copyToCache, arguments);
        });
        assertNotStarted();

        // Change the pinned source bytes after the production digest check.
        const auto size = fs::file_size(paths.helper);
        {
            std::ofstream changed(paths.helper, std::ios::binary | std::ios::app);
            changed.put('\0');
        }
        expectError("helper_identity_mismatch", [&] { (void)launch(creation); });
        assertNotStarted();
        fs::resize_file(paths.helper, size);

        const auto process = launch(creation);
        REQUIRE(WaitForSingleObject(process.value, 15000) == WAIT_OBJECT_0);
        const auto response = lightHostModern::ipc::parseObject(readSmallFile(result));
        REQUIRE(response.GetNamedString(L"state", L"") == L"package_unavailable");
    }
}

void testSourceAndLooseReleaseDiscovery(const AuthorityExecutables& executables)
{
    FixtureDirectory root;
    TestSigningKey signingKey;
    const auto fixtureDir = root.path / L"fixture";
    const auto fixture = writeSignedReleaseFixture(fixtureDir, signingKey);
    const auto updatesRoot = root.path / L"test-profile" / L"Temp" / L"Updates";

    // Unprofiled source build layout
    {
        const auto srcRoot = root.path / L"source";
        const auto shell = srcRoot / L"WinUI/x64/Release/LightHostModern.WinUI/LightHostModernWinUI.exe";
        const auto hostDir = srcRoot / L"out/build/windows-vs2022/LightHostModern_artefacts/Release";
        fs::create_directories(shell.parent_path());
        fs::create_directories(hostDir);
        writeTextFile(srcRoot / L"CMakeLists.txt", "cmake_minimum_required(VERSION 3.22)\n");
        fs::copy_file(executables.host, hostDir / L"LightHostModern.exe");
        fs::copy_file(executables.helper, hostDir / L"LightHostModernUpdateHelper.exe");
        fs::copy_file(executables.winui, shell);

        const auto profiles = root.path / L"source-profiles";
        FixtureHost running(hostDir / L"LightHostModern.exe", profiles);
        const auto profile = profiles / L"helper-authority" / L"profile.json";
        const auto deadline = GetTickCount64() + 10000;
        while (!fs::exists(profile) && GetTickCount64() < deadline && WaitForSingleObject(running.process.value, 0) == WAIT_TIMEOUT)
            Sleep(50);
        const auto metadata = lightHostModern::ipc::parseObject(readSmallFile(profile));
        const auto pipe = std::wstring(metadata.GetNamedString(L"pipe"));
        auto client = std::make_shared<lightHostModern::ipc::ClientState>();
        std::shared_ptr<const lightHostModern::ipc::PipePeer> peer;
        const auto snapshot = winrt::to_string(lightHostModern::ipc::requestAsync(client, pipe, "snapshot-manifest", 5000, {}, &peer).get());
        const auto session = lightHostModern::ipc::extractString(snapshot, "hostSession");
        REQUIRE(peer != nullptr);
        REQUIRE(!session.empty());

        lightHostModern::RuntimeProfile unprofiled;
        unprofiled.test = false;
        auto service = std::make_shared<lightHostModern::ui::UpdateService>();
        service->checkWithEnvironmentAsync(L"2.0.0", pipe, session, peer,
            {shell, unprofiled, fixture.metadataFile, &signingKey.trusted, 1, std::nullopt}).get();
        assertPublicOnlyAndRefusedDownload(service, updatesRoot, "Unprofiled source build with bound host");

        service->checkWithEnvironmentAsync(L"2.0.0", L"", "", nullptr,
            {shell, unprofiled, fixture.metadataFile, &signingKey.trusted, 1, std::nullopt}).get();
        assertPublicOnlyAndRefusedDownload(service, updatesRoot, "Unprofiled source build without peer");
    }

    // Loose layouts supported by the tray menu (IconMenu.cpp)
    const std::vector<fs::path> looseShells{
        L"LightHostModern.WinUI/LightHostModernWinUI.exe",
        L"WinUI/LightHostModern.WinUI/LightHostModernWinUI.exe",
        L"WinUI/LightHostModernWinUI.exe"
    };
    int index = 0;
    for (const auto& relativeShell : looseShells)
    {
        const auto looseRoot = root.path / (L"loose-" + std::to_wstring(++index));
        const auto shell = looseRoot / relativeShell;
        fs::create_directories(shell.parent_path());
        fs::copy_file(executables.host, looseRoot / L"LightHostModern.exe");
        fs::copy_file(executables.helper, looseRoot / L"LightHostModernUpdateHelper.exe");
        fs::copy_file(executables.winui, shell);

        const auto profiles = looseRoot / L"profiles";
        FixtureHost running(looseRoot / L"LightHostModern.exe", profiles);
        const auto profile = profiles / L"helper-authority" / L"profile.json";
        const auto deadline = GetTickCount64() + 10000;
        while (!fs::exists(profile) && GetTickCount64() < deadline && WaitForSingleObject(running.process.value, 0) == WAIT_TIMEOUT)
            Sleep(50);
        const auto metadata = lightHostModern::ipc::parseObject(readSmallFile(profile));
        const auto pipe = std::wstring(metadata.GetNamedString(L"pipe"));
        auto client = std::make_shared<lightHostModern::ipc::ClientState>();
        std::shared_ptr<const lightHostModern::ipc::PipePeer> peer;
        const auto snapshot = winrt::to_string(lightHostModern::ipc::requestAsync(client, pipe, "snapshot-manifest", 5000, {}, &peer).get());
        const auto session = lightHostModern::ipc::extractString(snapshot, "hostSession");
        REQUIRE(peer != nullptr);
        REQUIRE(!session.empty());

        for (const bool testFlag : {false, true})
        {
            lightHostModern::RuntimeProfile profileEnv;
            profileEnv.test = testFlag;
            if (testFlag)
            {
                profileEnv.name = L"loose-test";
                profileEnv.directory = root.path / L"test-profile";
                fs::create_directories(profileEnv.directory / L"Temp");
            }
            auto service = std::make_shared<lightHostModern::ui::UpdateService>();
            service->checkWithEnvironmentAsync(L"2.0.0", pipe, session, peer,
                {shell, profileEnv, fixture.metadataFile, &signingKey.trusted, 1, std::nullopt}).get();
            assertPublicOnlyAndRefusedDownload(service, updatesRoot, "Loose tray layout");
        }
    }
}

void testPackagedDiscoveryAndIdentityMismatches(Distribution distribution, const AuthorityExecutables& executables)
{
    FixtureDirectory root;
    TestSigningKey signingKey;
    const auto staging = root.path / L"payload";
    const auto shellRelative = fs::path(L"WinUI/x64/Release/LightHostModern.WinUI/LightHostModernWinUI.exe");
    fs::create_directories((staging / shellRelative).parent_path());
    fs::copy_file(executables.host, staging / L"LightHostModern.exe");
    fs::copy_file(executables.helper, staging / L"LightHostModernUpdateHelper.exe");
    fs::copy_file(executables.winui, staging / shellRelative);

    auto payload = staging;
    if (distribution == Distribution::portable)
    {
        fs::copy_file(executables.scanner, staging / L"LightHostModernScanner.exe");
        fs::copy_file(executables.launcher, root.path / L"LightHostModern.exe");
        const std::string release = R"({"name":"LightHostModern","version":"2.0.0","platform":"x64"})";
        writeTextFile(staging / L"release-info.json", release);
        writeTextFile(root.path / L"release-info.json", release);
        std::string inventory = R"({"formatVersion":1,"version":"2.0.0","platform":"x64","files":[)";
        const auto entry = [&](const fs::path& relative) {
            return "{\"path\":\"" + relative.generic_string() + "\",\"size\":" + std::to_string(fs::file_size(staging / relative))
                + ",\"sha256\":\"" + winrt::to_string(fileDigest(staging / relative)) + "\"}";
        };
        inventory += entry(L"LightHostModern.exe") + ',' + entry(L"LightHostModernScanner.exe") + ','
            + entry(L"LightHostModernUpdateHelper.exe") + ',' + entry(shellRelative) + ',' + entry(L"release-info.json") + "]}";
        const auto inventoryPath = staging / L"payload-manifest.json";
        writeTextFile(inventoryPath, inventory);
        const auto hash = winrt::to_string(fileDigest(inventoryPath));
        const auto id = "2.0.0-" + hash.substr(0, 24);
        fs::create_directory(root.path / L"versions");
        payload = root.path / L"versions" / id;
        fs::rename(staging, payload);
        writeTextFile(root.path / L"portable-layout.json", "{\"formatVersion\":1,\"launcherVersion\":1,\"initial\":{\"id\":\""
            + id + "\",\"inventoryHash\":\"" + hash + "\"}}");
    }

    const auto shell = payload / shellRelative;
    const auto paths = resolveUpdatePaths(shell, false);
    const auto profiles = root.path / L"profiles";
    FixtureHost running(paths.host, profiles);
    const auto profileFile = profiles / L"helper-authority" / L"profile.json";
    const auto deadline = GetTickCount64() + 10000;
    while (!fs::exists(profileFile) && GetTickCount64() < deadline && WaitForSingleObject(running.process.value, 0) == WAIT_TIMEOUT)
        Sleep(50);
    const auto metadata = lightHostModern::ipc::parseObject(readSmallFile(profileFile));
    const auto pipe = std::wstring(metadata.GetNamedString(L"pipe"));
    auto client = std::make_shared<lightHostModern::ipc::ClientState>();
    std::shared_ptr<const lightHostModern::ipc::PipePeer> peer;
    const auto snapshot = winrt::to_string(lightHostModern::ipc::requestAsync(client, pipe, "snapshot-manifest", 5000, {}, &peer).get());
    const auto session = lightHostModern::ipc::extractString(snapshot, "hostSession");
    REQUIRE(peer != nullptr);
    REQUIRE(!session.empty());

    lightHostModern::RuntimeProfile testEnv;
    testEnv.test = true;
    testEnv.name = L"discovery-authority";
    testEnv.directory = root.path / L"ui-profile";
    const auto tempDir = testEnv.directory / L"Temp";
    const auto updatesRoot = tempDir / L"Updates";
    const auto fixture = writeSignedReleaseFixture(tempDir, signingKey, distribution);
    const auto distOverride = distribution == Distribution::installed ? std::optional<Distribution>(Distribution::installed) : std::nullopt;

    // An ordinary profile can discover the fork release even when a local
    // fixture supplies matching package metadata and a valid signed manifest.
    {
        auto service = std::make_shared<lightHostModern::ui::UpdateService>();
        auto production = testEnv;
        production.test = false;
        service->checkWithEnvironmentAsync(L"2.0.0", pipe, session, peer,
            {shell, production, fixture.metadataFile, &signingKey.trusted, 1, distOverride}).get();
        assertPublicOnlyAndRefusedDownload(service, updatesRoot, "Production release is browser-only");
    }

    // 1. Canonical packaged layout with valid authority succeeds for in-app update in an isolated profile.
    {
        auto service = std::make_shared<lightHostModern::ui::UpdateService>();
        service->checkWithEnvironmentAsync(L"2.0.0", pipe, session, peer,
            {shell, testEnv, fixture.metadataFile, &signingKey.trusted, 1, distOverride}).get();
        REQUIRE(service->latest.available);
        REQUIRE(!service->latest.artifactUrl.empty());
        const auto expectedName = distribution == Distribution::installed ? L"LightHostModern-2.0.1-Setup.msi" : L"LightHostModern-v2.0.1-Portable.zip";
        REQUIRE(service->latest.artifact.name == expectedName);
    }

    // 2. Missing pipe peer keeps public discovery working and blocks in-app action
    {
        auto service = std::make_shared<lightHostModern::ui::UpdateService>();
        service->checkWithEnvironmentAsync(L"2.0.0", pipe, session, nullptr,
            {shell, testEnv, fixture.metadataFile, &signingKey.trusted, 1, distOverride}).get();
        assertPublicOnlyAndRefusedDownload(service, updatesRoot, "Missing pipe peer");
    }

    // 3. Mismatched pipe peer / host identity keeps public discovery working and blocks in-app action
    {
        HANDLE dupHost = nullptr;
        windowsCheck(DuplicateHandle(GetCurrentProcess(), peer->process.get(), GetCurrentProcess(), &dupHost, 0, FALSE, DUPLICATE_SAME_ACCESS),
            "test_handle_failed");
        const auto wrongCreationPeer = std::make_shared<const lightHostModern::ipc::PipePeer>(peer->pid, peer->created + 1, dupHost);
        auto service = std::make_shared<lightHostModern::ui::UpdateService>();
        service->checkWithEnvironmentAsync(L"2.0.0", pipe, session, wrongCreationPeer,
            {shell, testEnv, fixture.metadataFile, &signingKey.trusted, 1, distOverride}).get();
        assertPublicOnlyAndRefusedDownload(service, updatesRoot, "Mismatched host creation identity");

        HANDLE dupSelf = nullptr;
        windowsCheck(DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &dupSelf, 0, FALSE, DUPLICATE_SAME_ACCESS),
            "test_handle_failed");
        const auto wrongHostPeer = std::make_shared<const lightHostModern::ipc::PipePeer>(
            GetCurrentProcessId(), processCreation(GetCurrentProcess()), dupSelf);
        service->checkWithEnvironmentAsync(L"2.0.0", pipe, session, wrongHostPeer,
            {shell, testEnv, fixture.metadataFile, &signingKey.trusted, 1, distOverride}).get();
        assertPublicOnlyAndRefusedDownload(service, updatesRoot, "Mismatched host executable identity");
    }

    // 4. Mismatched helper identity during check keeps public discovery working and blocks in-app action;
    //    tampering after a valid check refuses helper launch inside downloadAsync.
    {
        const auto helperSize = fs::file_size(paths.helper);
        {
            std::ofstream changed(paths.helper, std::ios::binary | std::ios::app);
            changed.put('\0');
        }
        auto service = std::make_shared<lightHostModern::ui::UpdateService>();
        service->checkWithEnvironmentAsync(L"2.0.0", pipe, session, peer,
            {shell, testEnv, fixture.metadataFile, &signingKey.trusted, 1, distOverride}).get();
        fs::resize_file(paths.helper, helperSize);
        if (distribution == Distribution::portable)
        {
            assertPublicOnlyAndRefusedDownload(service, updatesRoot, "Mismatched portable helper identity");
        }
        else
        {
            REQUIRE(service->latest.available);
        }

        // Valid check followed by helper tamper before launch
        service->checkWithEnvironmentAsync(L"2.0.0", pipe, session, peer,
            {shell, testEnv, fixture.metadataFile, &signingKey.trusted, 1, distOverride}).get();
        REQUIRE(service->latest.available);
        REQUIRE(!service->latest.artifactUrl.empty());
        {
            std::ofstream changed(paths.helper, std::ios::binary | std::ios::app);
            changed.put('\0');
        }
        expectError("helper_identity_mismatch", [&] { service->downloadAsync([](auto) {}).get(); });
        fs::resize_file(paths.helper, helperSize);
        REQUIRE(service->lastError == "helper_identity_mismatch");
        REQUIRE(!service->updatePeer());
        REQUIRE(!hasAnyHelperResult(updatesRoot));
    }
}
}

int main(int argc, char** argv)
{
    Catch::Session session;
    auto cli = session.cli()
        | Catch::Clara::Opt(cliPaths.host, "host")["--host-exe"]("Path to LightHostModern.exe")
        | Catch::Clara::Opt(cliPaths.helper, "helper")["--helper-exe"]("Path to LightHostModernUpdateHelper.exe")
        | Catch::Clara::Opt(cliPaths.winui, "winui")["--winui-exe"]("Path to LightHostModernWinUI.exe")
        | Catch::Clara::Opt(cliPaths.scanner, "scanner")["--scanner-exe"]("Path to LightHostModernScanner.exe")
        | Catch::Clara::Opt(cliPaths.launcher, "launcher")["--launcher-exe"]("Path to LightHostModernLauncher.exe");
    session.cli(cli);
    const int parseResult = session.applyCommandLine(argc, argv);
    if (parseResult != 0)
        return parseResult;
    return session.run();
}

TEST_CASE("Flat installed fixture verifies both helper launch paths", "[update][authority]")
{
    testLayout(Distribution::installed, requireExecutables());
}

TEST_CASE("Versioned portable inventory verifies both helper launch paths", "[update][authority]")
{
    testLayout(Distribution::portable, requireExecutables());
}

TEST_CASE("Source and loose builds discover public releases without in-app authority", "[update][authority]")
{
    testSourceAndLooseReleaseDiscovery(requireExecutables());
}

TEST_CASE("Canonical installed layout enforces peer, host, and helper authority while keeping discovery", "[update][authority]")
{
    testPackagedDiscoveryAndIdentityMismatches(Distribution::installed, requireExecutables());
}

TEST_CASE("Canonical portable layout enforces peer, host, and helper authority while keeping discovery", "[update][authority]")
{
    testPackagedDiscoveryAndIdentityMismatches(Distribution::portable, requireExecutables());
}

TEST_CASE("Cancel does not poison the next release metadata check", "[update][authority]")
{
    FixtureDirectory root;
    const auto metadata = root.path / L"update-fixture.json";
    writeTextFile(metadata, R"({"tag_name":"v2.0.1","html_url":"https://github.com/omneex/Light-Host-Modern/releases/tag/v2.0.1"})");
    auto service = std::make_shared<lightHostModern::ui::UpdateService>();
    service->cancel();
    service->checkWithEnvironmentAsync(L"2.0.0", L"", {}, nullptr, {{}, {}, metadata}).get();
    REQUIRE(service->latest.available);
    REQUIRE(service->latest.version == L"v2.0.1");
}

TEST_CASE("Update history exposes terminal apply results and skips validation failures", "[update][authority]")
{
    FixtureDirectory root;
    lightHostModern::RuntimeProfile profile;
    profile.test = true;
    profile.directory = root.path;
    const auto reports = root.path / L"Temp" / L"Updates";
    const auto result = reports / L"apply" / L"update-result.json";
    const auto validation = reports / L"validation" / L"update-result.json";
    fs::create_directories(result.parent_path());
    fs::create_directories(validation.parent_path());
    auto service = std::make_shared<lightHostModern::ui::UpdateService>();

    writeTextFile(result, R"({"state":"restart_location_unknown","exitCode":0})");
    writeTextFile(validation, R"({"state":"storage_failed"})");
    fs::last_write_time(validation, fs::last_write_time(result) + std::chrono::seconds(1));
    service->loadApplicationResultAsync(profile).get();
    REQUIRE(service->applicationState == "restart_location_unknown");
    REQUIRE(service->applicationLog == result);

    writeTextFile(result, R"({"state":"storage_failed","phase":"apply"})");
    service->loadApplicationResultAsync(profile).get();
    REQUIRE(service->applicationState == "storage_failed");
    REQUIRE(service->applicationLog == result);

    writeTextFile(result, R"({"state":"update_apply_failed","phase":"apply","detail":"portable_rolled_back","portableCandidate":{"id":"2.0.1"}})");
    service->loadApplicationResultAsync(profile).get();
    REQUIRE(service->applicationState == "portable_rolled_back");
}

TEST_CASE("Update history waits for an active portable restart to report its result", "[update][authority]")
{
    FixtureDirectory root;
    lightHostModern::RuntimeProfile profile;
    profile.test = true;
    profile.directory = root.path;
    const auto operation = root.path / L"Temp" / L"Updates" / L"apply";
    fs::create_directories(operation);
    const auto result = operation / L"update-result.json";
    writeTextFile(result, R"({"state":"installing","phase":"apply","portableCandidate":{"id":"2.0.1"}})");
    auto service = std::make_shared<lightHostModern::ui::UpdateService>();
    service->loadApplicationResultAsync(profile).get();
    REQUIRE(service->applicationState == "portable_pending");

    auto helperLease = updateCacheLease(operation, true);
    const auto load = service->loadApplicationResultAsync(profile);
    Sleep(200);
    const auto final = operation / L"update-result.pending";
    writeTextFile(final, R"({"state":"completed","phase":"apply","portableCandidate":{"id":"2.0.1"}})");
    REQUIRE(MoveFileExW(final.c_str(), result.c_str(), MOVEFILE_REPLACE_EXISTING));
    helperLease.reset();
    load.get();
    REQUIRE(service->applicationState == "completed");
}
