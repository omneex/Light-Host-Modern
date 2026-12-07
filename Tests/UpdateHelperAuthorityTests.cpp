#include "UpdateHelperAuthority.h"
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
    throw std::runtime_error(std::string("Expected error: ") + code);
}

void write(const fs::path& path, const std::string& bytes)
{
    std::ofstream out(path, std::ios::binary);
    out << bytes;
    out.close();
    scenarios::require(bool(out), "Could not write fixture file");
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
}

int wmain(int argc, wchar_t** argv)
{
    if (argc != 6) return 1;
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    scenarios::Runner tests;
    tests.run("Flat installed fixture verifies both helper launch paths", [&] { testLayout(Distribution::installed, argv + 1); });
    tests.run("Versioned portable inventory verifies both helper launch paths", [&] { testLayout(Distribution::portable, argv + 1); });
    return tests.result();
}
