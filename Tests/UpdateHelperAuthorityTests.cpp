#include "UpdateHelperAuthority.h"
#include "UpdateService.h"
#include "ScenarioRunner.h"
#include <fstream>

using namespace lightHostModern::update;
namespace fs = std::filesystem;

namespace
{
struct FixtureDirectory
{
    fs::path path = fs::current_path() / (L"update-helper-authority-" + std::to_wstring(GetCurrentProcessId()));
    FixtureDirectory() { scenarios::require(fs::create_directory(path), "Could not create test directory"); }
    ~FixtureDirectory() { std::error_code error; fs::remove_all(path, error); }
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

template<class Work> void expect(const char* code, Work&& work)
{
    try { work(); }
    catch (const Error& error) { scenarios::require(error.code == code, error.what()); return; }
    catch (const winrt::hresult_error& error) { scenarios::require(winrt::to_string(error.message()) == code, winrt::to_string(error.message()).c_str()); return; }
    throw std::runtime_error(std::string("Expected error: ") + code);
}

void write(const fs::path& path, const std::string& bytes)
{
    std::ofstream out(path, std::ios::binary);
    out << bytes;
    out.close();
    scenarios::require(bool(out), "Could not write fixture file");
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
        if (key) BCryptDestroyKey(key);
        if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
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

SignedReleaseFixture writeSignedReleaseFixture(const fs::path& directory, const TestSigningKey& signingKey,
    Distribution localDistribution = Distribution::portable)
{
    fs::create_directories(directory);
    SignedReleaseFixture fixture;
    const auto msiPath = directory / winrt::to_hstring(fixture.msiName).c_str();
    const auto zipPath = directory / winrt::to_hstring(fixture.zipName).c_str();
    write(msiPath, "msi-fixture-bytes");
    write(zipPath, "zip-fixture-bytes");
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
    write(directory / L"update-manifest.json", manifest);
    write(directory / L"update-manifest.sig", signingKey.sign(manifest));

    fixture.metadataFile = directory / L"update-fixture.json";
    const auto escapedPath = [&](const fs::path& p) {
        std::string result;
        for (const char c : p.string()) { if (c == '\\' || c == '"') result.push_back('\\'); result.push_back(c); }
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
    write(fixture.metadataFile, metadata);
    return fixture;
}

bool hasAnyHelperResult(const fs::path& updatesRoot)
{
    std::error_code ec;
    if (!fs::exists(updatesRoot, ec)) return false;
    for (const auto& entry : fs::recursive_directory_iterator(updatesRoot, ec))
        if (entry.path().filename() == L"update-result.json") return true;
    return false;
}

void assertPublicOnlyAndRefusedDownload(const std::shared_ptr<lightHostModern::ui::UpdateService>& service,
    const fs::path& updatesRoot, const char* context)
{
    scenarios::require(service->latest.available, (std::string(context) + ": expected public release to be available").c_str());
    scenarios::require(service->latest.version == L"v2.0.1", (std::string(context) + ": unexpected release version").c_str());
    scenarios::require(service->latest.releaseUrl == L"https://github.com/omneex/Light-Host-Modern/releases/tag/v2.0.1",
        (std::string(context) + ": unexpected release URL").c_str());
    scenarios::require(service->latest.artifactUrl.empty(), (std::string(context) + ": expected in-app artifact URL to stay cleared").c_str());
    scenarios::require(!service->updatePeer(), (std::string(context) + ": expected update peer to stay null").c_str());
    expect("process_mismatch", [&] { service->downloadAsync([](auto) {}).get(); });
    scenarios::require(service->lastError == "process_mismatch", (std::string(context) + ": unexpected download error code").c_str());
    scenarios::require(!hasAnyHelperResult(updatesRoot), (std::string(context) + ": refused download wrote a helper result").c_str());
}

void testLayout(Distribution distribution, wchar_t** executables)
{
    FixtureDirectory root;
    const auto staging = root.path / L"payload";
    const auto shellRelative = fs::path(L"WinUI/x64/Release/LightHostModern.WinUI/LightHostModernWinUI.exe");
    fs::create_directories((staging / shellRelative).parent_path());
    fs::copy_file(executables[0], staging / L"LightHostModern.exe");
    fs::copy_file(executables[1], staging / L"LightHostModernUpdateHelper.exe");
    fs::copy_file(executables[2], staging / shellRelative);

    auto payload = staging;
    std::string inventory;
    std::string initialLayout;
    if (distribution == Distribution::portable)
    {
        fs::copy_file(executables[3], staging / L"LightHostModernScanner.exe");
        fs::copy_file(executables[4], root.path / L"LightHostModern.exe");
        const std::string release = R"({"name":"LightHostModern","version":"2.0.0","platform":"x64"})";
        write(staging / L"release-info.json", release);
        write(root.path / L"release-info.json", release);
        inventory = R"({"formatVersion":1,"version":"2.0.0","platform":"x64","files":[)";
        const auto entry = [&](const fs::path& relative) {
            return "{\"path\":\"" + relative.generic_string() + "\",\"size\":" + std::to_string(fs::file_size(staging / relative))
                + ",\"sha256\":\"" + winrt::to_string(fileDigest(staging / relative)) + "\"}";
        };
        inventory += entry(L"LightHostModern.exe") + ',' + entry(L"LightHostModernScanner.exe") + ','
            + entry(L"LightHostModernUpdateHelper.exe") + ',' + entry(shellRelative) + ',' + entry(L"release-info.json") + "]}";
        const auto inventoryPath = staging / L"payload-manifest.json";
        write(inventoryPath, inventory);
        const auto hash = winrt::to_string(fileDigest(inventoryPath));
        const auto id = "2.0.0-" + hash.substr(0, 24);
        fs::create_directory(root.path / L"versions");
        payload = root.path / L"versions" / id;
        fs::rename(staging, payload);
        initialLayout = "{\"formatVersion\":1,\"launcherVersion\":1,\"initial\":{\"id\":\""
            + id + "\",\"inventoryHash\":\"" + hash + "\"}}";
        write(root.path / L"portable-layout.json", initialLayout);
    }

    auto paths = resolveUpdatePaths(payload / shellRelative, false);
    scenarios::require(paths.host == payload / L"LightHostModern.exe" && paths.portableRoot.empty() == (distribution == Distribution::installed),
        "Unexpected fixture layout");
    // The flat fixture exercises the installed verifier without registering a test MSI.
    if (distribution == Distribution::installed) paths.distribution = Distribution::installed;
    scenarios::require(paths.distribution == distribution, "Unexpected fixture distribution");
    const auto digest = trustedHelperDigest(paths);
    if (distribution == Distribution::portable)
    {
        const auto inventoryPath = payload / L"payload-manifest.json";
        const auto layoutPath = root.path / L"portable-layout.json";
        const auto originalHash = winrt::to_string(fileDigest(inventoryPath));
        write(inventoryPath, R"({"formatVersion":1,"platform":"x64","files":[]})");
        expect("helper_identity_mismatch", [&] { (void) trustedHelperDigest(paths); });
        auto incompleteInventoryLayout = initialLayout;
        incompleteInventoryLayout.replace(incompleteInventoryLayout.find(originalHash), originalHash.size(),
            winrt::to_string(fileDigest(inventoryPath)));
        write(layoutPath, incompleteInventoryLayout);
        expect("helper_identity_mismatch", [&] { (void) trustedHelperDigest(paths); });
        write(inventoryPath, inventory);
        write(layoutPath, initialLayout);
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
    scenarios::require(peer && peer->pid == GetProcessId(running.process.value)
        && lightHostModern::ipc::matchesReportedPeer(*peer, lightHostModern::ipc::extractNumber(snapshot, "hostPid"),
            lightHostModern::ipc::extractString(snapshot, "hostCreated")), "Genuine host snapshot did not match its pipe peer");
    const auto creation = peer->created;
    for (const bool copyToCache : {false, true})
    {
        const auto operation = root.path / (copyToCache ? L"cached" : L"direct");
        fs::create_directory(operation);
        const auto result = operation / L"update-result.json";
        const std::vector<std::wstring> arguments{L"--mode", L"validate-signed", L"--operation", operation.wstring(),
            L"--package", (operation / L"missing-package").wstring(), L"--distribution",
            distribution == Distribution::installed ? L"installed" : L"portable", L"--version", L"v2.0.0", L"--size", L"1"};
        const auto launch = [&](uint64_t created) {
            return launchVerifiedUpdateHelper(paths, peer->process.get(), created, digest, operation, copyToCache, arguments);
        };
        const auto assertNotStarted = [&] {
            scenarios::require(!fs::exists(result) && !fs::exists(operation / paths.helper.filename()),
                "Rejected launch produced a helper result or cached executable");
        };
        expect("process_mismatch", [&] { (void) launch(creation + 1); });
        assertNotStarted();
        expect("process_mismatch", [&] {
            (void) launchVerifiedUpdateHelper(paths, GetCurrentProcess(), processCreation(GetCurrentProcess()),
                digest, operation, copyToCache, arguments);
        });
        assertNotStarted();

        // Change the pinned source bytes after the production digest check.
        const auto size = fs::file_size(paths.helper);
        { std::ofstream changed(paths.helper, std::ios::binary | std::ios::app); changed.put('\0'); }
        expect("helper_identity_mismatch", [&] { (void) launch(creation); });
        assertNotStarted();
        fs::resize_file(paths.helper, size);

        const auto process = launch(creation);
        scenarios::require(WaitForSingleObject(process.value, 15000) == WAIT_OBJECT_0, "Genuine helper did not finish");
        const auto response = lightHostModern::ipc::parseObject(readSmallFile(result));
        scenarios::require(response.GetNamedString(L"state", L"") == L"package_unavailable", "Genuine helper did not reject the missing package");
    }
}

void testSourceAndLooseReleaseDiscovery(wchar_t** executables)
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
        write(srcRoot / L"CMakeLists.txt", "cmake_minimum_required(VERSION 3.22)\n");
        fs::copy_file(executables[0], hostDir / L"LightHostModern.exe");
        fs::copy_file(executables[1], hostDir / L"LightHostModernUpdateHelper.exe");
        fs::copy_file(executables[2], shell);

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
        scenarios::require(peer && !session.empty(), "Source build host snapshot failed");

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
        fs::copy_file(executables[0], looseRoot / L"LightHostModern.exe");
        fs::copy_file(executables[1], looseRoot / L"LightHostModernUpdateHelper.exe");
        fs::copy_file(executables[2], shell);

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
        scenarios::require(peer && !session.empty(), "Loose layout host snapshot failed");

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

void testPackagedDiscoveryAndIdentityMismatches(Distribution distribution, wchar_t** executables)
{
    FixtureDirectory root;
    TestSigningKey signingKey;
    const auto staging = root.path / L"payload";
    const auto shellRelative = fs::path(L"WinUI/x64/Release/LightHostModern.WinUI/LightHostModernWinUI.exe");
    fs::create_directories((staging / shellRelative).parent_path());
    fs::copy_file(executables[0], staging / L"LightHostModern.exe");
    fs::copy_file(executables[1], staging / L"LightHostModernUpdateHelper.exe");
    fs::copy_file(executables[2], staging / shellRelative);

    auto payload = staging;
    if (distribution == Distribution::portable)
    {
        fs::copy_file(executables[3], staging / L"LightHostModernScanner.exe");
        fs::copy_file(executables[4], root.path / L"LightHostModern.exe");
        const std::string release = R"({"name":"LightHostModern","version":"2.0.0","platform":"x64"})";
        write(staging / L"release-info.json", release);
        write(root.path / L"release-info.json", release);
        std::string inventory = R"({"formatVersion":1,"version":"2.0.0","platform":"x64","files":[)";
        const auto entry = [&](const fs::path& relative) {
            return "{\"path\":\"" + relative.generic_string() + "\",\"size\":" + std::to_string(fs::file_size(staging / relative))
                + ",\"sha256\":\"" + winrt::to_string(fileDigest(staging / relative)) + "\"}";
        };
        inventory += entry(L"LightHostModern.exe") + ',' + entry(L"LightHostModernScanner.exe") + ','
            + entry(L"LightHostModernUpdateHelper.exe") + ',' + entry(shellRelative) + ',' + entry(L"release-info.json") + "]}";
        const auto inventoryPath = staging / L"payload-manifest.json";
        write(inventoryPath, inventory);
        const auto hash = winrt::to_string(fileDigest(inventoryPath));
        const auto id = "2.0.0-" + hash.substr(0, 24);
        fs::create_directory(root.path / L"versions");
        payload = root.path / L"versions" / id;
        fs::rename(staging, payload);
        write(root.path / L"portable-layout.json", "{\"formatVersion\":1,\"launcherVersion\":1,\"initial\":{\"id\":\""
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
    scenarios::require(peer && !session.empty(), "Canonical host snapshot failed");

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
        scenarios::require(service->latest.available && !service->latest.artifactUrl.empty(),
            "Valid canonical packaged layout did not enable in-app update");
        const auto expectedName = distribution == Distribution::installed ? L"LightHostModern-2.0.1-Setup.msi" : L"LightHostModern-v2.0.1-Portable.zip";
        scenarios::require(service->latest.artifact.name == expectedName, "Unexpected artifact selected for distribution");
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
        { std::ofstream changed(paths.helper, std::ios::binary | std::ios::app); changed.put('\0'); }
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
            scenarios::require(service->latest.available, "Installed helper mismatch broke public discovery");
        }

        // Valid check followed by helper tamper before launch
        service->checkWithEnvironmentAsync(L"2.0.0", pipe, session, peer,
            {shell, testEnv, fixture.metadataFile, &signingKey.trusted, 1, distOverride}).get();
        scenarios::require(service->latest.available && !service->latest.artifactUrl.empty(), "Re-check failed after restoring helper");
        { std::ofstream changed(paths.helper, std::ios::binary | std::ios::app); changed.put('\0'); }
        expect("helper_identity_mismatch", [&] { service->downloadAsync([](auto) {}).get(); });
        fs::resize_file(paths.helper, helperSize);
        scenarios::require(service->lastError == "helper_identity_mismatch" && !service->updatePeer(),
            "Tampered helper was not rejected before launch");
        scenarios::require(!hasAnyHelperResult(updatesRoot), "Tampered helper produced an execution result");
    }
}
}

int wmain(int argc, wchar_t** argv)
{
    if (argc != 6) return 1;
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    scenarios::Runner tests;
    const auto runWinRt = [&](const char* name, auto&& work) {
        tests.run(name, [&] {
            try { work(); }
            catch (const winrt::hresult_error& error) { throw std::runtime_error(winrt::to_string(error.message())); }
        });
    };
    tests.run("Flat installed fixture verifies both helper launch paths", [&] { testLayout(Distribution::installed, argv + 1); });
    tests.run("Versioned portable inventory verifies both helper launch paths", [&] { testLayout(Distribution::portable, argv + 1); });
    runWinRt("Source and loose builds discover public releases without in-app authority", [&] { testSourceAndLooseReleaseDiscovery(argv + 1); });
    runWinRt("Canonical installed layout enforces peer/host/helper authority while keeping discovery", [&] {
        testPackagedDiscoveryAndIdentityMismatches(Distribution::installed, argv + 1);
    });
    runWinRt("Canonical portable layout enforces peer/host/helper authority while keeping discovery", [&] {
        testPackagedDiscoveryAndIdentityMismatches(Distribution::portable, argv + 1);
    });
    return tests.result();
}
