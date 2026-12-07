#include "UpdatePackage.h"
#include "UpdateApply.h"
#include "PortableUpdate.h"
#include "UpdateIdentity.h"
#include "UpdateCache.h"
#include "InstallerLocation.h"
#include <catch2/catch_test_macros.hpp>
#include <cstring>
#include <vector>

using namespace lightHostModern::update;

namespace
{
struct Bytes final : Input
{
    std::string data;
    size_t at = 0, chunk = 731, maxRequest = 0;
    size_t failAt = SIZE_MAX;
    std::function<void()> beforeRead;
    explicit Bytes(std::string bytes) : data(std::move(bytes)) {}
    size_t read(void* target, size_t capacity) override
    {
        if (beforeRead)
            beforeRead();
        if (at >= failAt)
            throw Error("network_failed");
        maxRequest = std::max(maxRequest, capacity);
        const auto count = std::min({capacity, chunk, data.size() - at});
        std::memcpy(target, data.data() + at, count);
        at += count;
        return count;
    }
};

struct Sink final : Output
{
    std::string data;
    bool flushed = false, failWrite = false, failFlush = false;
    void write(const void* bytes, size_t count) override
    {
        if (failWrite)
            throw Error("storage_failed");
        data.append(reinterpret_cast<const char*>(bytes), count);
    }
    void flush() override
    {
        if (failFlush)
            throw Error("storage_failed");
        flushed = true;
    }
};

Artifact fixture(const std::string& bytes)
{
    Artifact result;
    result.version = L"v1.2.2";
    result.name = versionedArtifactName(result.distribution, result.version);
    result.url = L"https://github.com/heide-oficial/Light-Host-Modern/releases/download/" + result.version + L"/" + result.name;
    Sha256 hash;
    hash.append(bytes.data(), bytes.size());
    result.digest = L"sha256:" + hash.finish();
    result.bytes = bytes.size();
    return result;
}

template<class Work>
void expectError(const std::string& code, Work&& work)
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
    FAIL("Expected error: " << code);
}

struct TempScope
{
    std::vector<std::filesystem::path> directories;

    std::filesystem::path directory()
    {
        const auto path = std::filesystem::temp_directory_path()
            / (L"lhm-update-test-" + std::wstring(juce::Uuid().toString().toWideCharPointer()));
        std::filesystem::create_directory(path);
        directories.push_back(path);
        return path;
    }

    ~TempScope()
    {
        for (auto it = directories.rbegin(); it != directories.rend(); ++it)
        {
            std::error_code ignored;
            std::filesystem::remove_all(extendedFilePath(*it), ignored);
        }
    }
};

struct Apply final : ApplyEnvironment
{
    uint64_t time = 0, armAt = 100, hostExit = 200, uiExit = 300, cancelAt = UINT64_MAX;
    unsigned installs = 0;
    uint32_t exitCode = 0;
    bool failStart = false;
    std::string state;
    uint32_t reportedCode = 0;
    bool cancelled() override { return time >= cancelAt; }
    bool armed() override { return time >= armAt; }
    bool processesExited() override { return time >= hostExit && time >= uiExit; }
    uint64_t milliseconds() override { return time; }
    void wait() override { time += 100; }
    uint32_t install() override
    {
        ++installs;
        if (failStart)
            throw Error("installer_start_failed");
        return exitCode;
    }
    void report(const std::string& value, uint32_t code) override
    {
        state = value;
        reportedCode = code;
    }
};

std::string pe(bool x64 = true)
{
    std::string bytes(512, '\0');
    bytes[0] = 'M';
    bytes[1] = 'Z';
    bytes[60] = 128;
    bytes[128] = 'P';
    bytes[129] = 'E';
    bytes[132] = x64 ? 0x64 : 0x4c;
    bytes[133] = x64 ? 0x86 : 0x01;
    return bytes;
}

std::filesystem::path zipFixture(const std::filesystem::path& parent,
                                 const char* version = "1.2.2",
                                 const char* platform = "x64",
                                 bool omitHelper = false,
                                 bool wrongPe = false,
                                 bool traversal = false)
{
    const auto file = parent / L"LightHostModern-v1.2.2-Portable.zip";
    juce::ZipFile::Builder builder;
    const auto add = [&](const juce::String& name, const std::string& contents) {
        builder.addEntry(new juce::MemoryInputStream(contents.data(), contents.size(), true), 6, name, juce::Time::getCurrentTime());
    };
    add("release-info.json", std::string("{\"name\":\"LightHostModern\",\"version\":\"") + version + "\",\"platform\":\"" + platform + "\"}");
    add("legacy-payload-files.json", "[]");
    add("LightHostModern.exe", pe(!wrongPe));
    add("LightHostModernScanner.exe", pe());
    if (!omitHelper)
        add("LightHostModernUpdateHelper.exe", pe());
    add("WinUI/x64/Release/LightHostModern.WinUI/LightHostModernWinUI.exe", pe());
    if (traversal)
        add("../escape.txt", "escape");
    juce::FileOutputStream output(juce::File(file.c_str()));
    REQUIRE(output.openedOk());
    REQUIRE(builder.writeToStream(output, nullptr));
    output.flush();
    return file;
}

void msiFixture(const std::filesystem::path& path, const wchar_t* version = L"1.2.2", const wchar_t* architecture = L"x64;1033")
{
    MsiHandle db, summary;
    REQUIRE(MsiOpenDatabaseW(path.c_str(), reinterpret_cast<LPCWSTR>(3) /*CREATE*/, &db.value) == ERROR_SUCCESS);
    const auto sql = [&](const std::wstring& query) {
        MsiHandle view;
        REQUIRE(MsiDatabaseOpenViewW(db.value, query.c_str(), &view.value) == ERROR_SUCCESS);
        REQUIRE(MsiViewExecute(view.value, 0) == ERROR_SUCCESS);
    };
    sql(L"CREATE TABLE `Property` (`Property` CHAR(72) NOT NULL, `Value` CHAR(0) LOCALIZABLE PRIMARY KEY `Property`)");
    for (const auto& pair : {std::pair{L"ProductName", L"LightHostModern"}, {L"ProductVersion", version}, {L"UpgradeCode", upgradeCode}})
        sql(std::wstring(L"INSERT INTO `Property` (`Property`, `Value`) VALUES ('") + pair.first + L"','" + pair.second + L"')");
    sql(L"CREATE TABLE `File` (`File` CHAR(72) NOT NULL, `FileName` CHAR(255) NOT NULL PRIMARY KEY `File`)");
    unsigned index = 0;
    for (const auto* name : {L"LightHostModern.exe", L"LightHostModernScanner.exe", L"LightHostModernWinUI.exe", L"LightHostModernUpdateHelper.exe"})
        sql(L"INSERT INTO `File` (`File`, `FileName`) VALUES ('f" + std::to_wstring(++index) + L"','" + name + L"')");
    REQUIRE(MsiGetSummaryInformationW(db.value, nullptr, 1, &summary.value) == ERROR_SUCCESS);
    REQUIRE(MsiSummaryInfoSetPropertyW(summary.value, 7, VT_LPSTR, 0, nullptr, architecture) == ERROR_SUCCESS);
    REQUIRE(MsiSummaryInfoPersist(summary.value) == ERROR_SUCCESS);
    REQUIRE(MsiDatabaseCommit(db.value) == ERROR_SUCCESS);
}

Artifact forFile(const std::filesystem::path& file,
                 Distribution distribution = Distribution::portable,
                 const std::wstring& version = L"v1.2.2")
{
    Artifact artifact;
    artifact.distribution = distribution;
    artifact.version = version;
    artifact.name = versionedArtifactName(distribution, version);
    artifact.bytes = std::filesystem::file_size(file);
    artifact.digest = fileDigest(file);
    artifact.url = L"https://github.com/heide-oficial/Light-Host-Modern/releases/download/" + artifact.version + L"/" + artifact.name;
    return artifact;
}
}

#include "PortableUpdateScenarios.h"
#include "BackgroundReleaseScenarios.h"

TEST_CASE("Strict release identity, architecture, artifact, size and checksum metadata", "[update]")
{
    REQUIRE(parseVersion(L"v1.2.2") == parseVersion(L"1.2.2"));
    for (const auto* value : {L"1.2", L"1.2.2.4", L"1.2.2-beta", L"1x2x3", L"1.02.3", L"1.2.3 ", L"999999999999.2.3"})
        REQUIRE(!parseVersion(value).has_value());
    const auto good = fixture("audio");
    good.validate();
    auto invalid = good;
    invalid.architecture = L"arm64";
    expectError("architecture_mismatch", [&] { invalid.validate(); });
    invalid = good;
    invalid.name = L"../LightHostModern-Setup.msi";
    expectError("artifact_mismatch", [&] { invalid.validate(); });
    invalid = good;
    invalid.url += L"?other";
    expectError("artifact_mismatch", [&] { invalid.validate(); });
    invalid = good;
    invalid.bytes = maximumPackageBytes + 1;
    expectError("size_mismatch", [&] { invalid.validate(); });
    invalid = good;
    invalid.digest.clear();
    expectError("checksum_unavailable", [&] { invalid.validate(); });
}

TEST_CASE("Canonical versioned artifacts bind distribution, release version and download tag", "[update]")
{
    const std::wstring base = L"https://github.com/heide-oficial/Light-Host-Modern/releases/download/";
    for (const auto distribution : {Distribution::installed, Distribution::portable})
    {
        const std::wstring expected = distribution == Distribution::installed ? L"LightHostModern-2.0.0-Setup.msi" : L"LightHostModern-v2.0.0-Portable.zip";
        for (const auto* tag : {L"v2.0.0", L"2.0.0", L"V2.0.0"})
        {
            REQUIRE(versionedArtifactName(distribution, tag) == expected);
            auto artifact = fixture("package");
            artifact.distribution = distribution;
            artifact.version = tag;
            artifact.name = expected;
            artifact.url = base + tag + L"/" + expected;
            artifact.validate();
            artifact.url = base + L"v2.0.1/" + expected;
            expectError("artifact_mismatch", [&] { artifact.validate(); });
            artifact.version = L"v2.0.1";
            expectError("artifact_mismatch", [&] { artifact.validate(); });
        }
        expectError("version_mismatch", [&] { (void)versionedArtifactName(distribution, L"2.0.0-beta"); });
        for (const auto* name : {L"LightHostModern-Setup.msi", L"LightHostModern-Portable.zip",
                L"LightHostModern-2.0.1-Setup.msi", L"LightHostModern-v2.0.1-Portable.zip",
                L"LightHostModern-v2.0.0-Setup.msi", L"LightHostModern-2.0.0-Portable.zip",
                L"LightHostModern-V2.0.0-Portable.zip", L"LightHostModern-02.0.0-Setup.msi",
                L"LightHostModern-v02.0.0-Portable.zip", L"LightHostModern-2.0.0-Setup.msi.bak",
                L"LightHostModern-v2.0.0-Portable.zip.bak"})
        {
            auto artifact = fixture("package");
            artifact.distribution = distribution;
            artifact.version = L"v2.0.0";
            artifact.name = name;
            artifact.url = base + artifact.version + L"/" + name;
            expectError("artifact_mismatch", [&] { artifact.validate(); });
        }
    }
}

TEST_CASE("Asset selection ignores aliases, wrong versions and the other distribution", "[update]")
{
    std::vector<std::wstring> names{
        L"LightHostModern-Portable.zip", L"LightHostModern-Setup.msi",
        L"LightHostModern-v9.9.9-Portable.zip", L"LightHostModern-9.9.9-Setup.msi",
        L"LightHostModern-2.0.0-Portable.zip", L"LightHostModern-v2.0.0-Setup.msi",
        L"LightHostModern-v2.0.0-Portable.zip", L"LightHostModern-2.0.0-Setup.msi"
    };
    for (const auto distribution : {Distribution::installed, Distribution::portable})
    {
        const std::wstring expected = distribution == Distribution::installed ? L"LightHostModern-2.0.0-Setup.msi" : L"LightHostModern-v2.0.0-Portable.zip";
        const auto accepts = [&](const std::wstring& name) { return artifactNameAllowed(distribution, L"v2.0.0", name); };
        for (unsigned order = 0; order < 2; ++order)
        {
            const auto selected = std::find_if(names.begin(), names.end(), accepts);
            REQUIRE(selected != names.end());
            REQUIRE(*selected == expected);
            REQUIRE(std::count_if(names.begin(), names.end(), accepts) == 1);
            std::reverse(names.begin(), names.end());
        }
        auto withoutCanonical = names;
        withoutCanonical.erase(std::remove(withoutCanonical.begin(), withoutCanonical.end(), expected), withoutCanonical.end());
        REQUIRE(std::none_of(withoutCanonical.begin(), withoutCanonical.end(), accepts));
    }
}

TEST_CASE("Bounded streaming SHA-256 and exact byte progress", "[update]")
{
    const std::string bytes(3 * transferCapacity + 43, 'x');
    auto artifact = fixture(bytes);
    Bytes source(bytes);
    Sink sink;
    Sha256 digest;
    std::atomic<bool> cancel{false};
    Progress latest;
    transfer(source, sink, digest, artifact, cancel, [&](Progress value) {
        REQUIRE(value.received >= latest.received);
        REQUIRE(value.expected == bytes.size());
        latest = value;
    });
    REQUIRE(sink.flushed);
    REQUIRE(sink.data == bytes);
    REQUIRE(latest.received == bytes.size());
    REQUIRE(source.maxRequest == transferCapacity);

    Sha256 standard;
    standard.append("a", 1);
    standard.append("bc", 2);
    REQUIRE(standard.finish() == L"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST_CASE("Short, excess and corrupt transfers never flush a usable package", "[update]")
{
    const auto original = fixture("correct");
    std::atomic<bool> cancel{false};
    for (const auto& data : {std::string("short"), std::string("too long"), std::string("corrupt")})
    {
        Bytes source(data);
        Sink sink;
        Sha256 digest;
        expectError(data.size() == original.bytes ? "checksum_mismatch" : "size_mismatch", [&] {
            transfer(source, sink, digest, original, cancel);
        });
        REQUIRE(!sink.flushed);
    }
}

TEST_CASE("Interrupted transfer and cancellation delete only their own partial", "[update]")
{
    TempScope temps;
    const std::string bytes(3000, 's');
    const auto artifact = fixture(bytes);
    std::atomic<bool> cancel{false};
    const auto parent = temps.directory();
    const auto unrelated = parent / L"unrelated.partial";
    {
        FileOutput file(unrelated);
        file.write("keep", 4);
        file.flush();
    }
    Bytes broken(bytes);
    broken.failAt = 1000;
    expectError("network_failed", [&] { download(artifact, parent, cancel, {}, &broken); });
    REQUIRE(!std::filesystem::exists(parent / (artifact.name + L".partial")));
    REQUIRE(std::filesystem::file_size(unrelated) == 4);

    Bytes cancelled(bytes);
    expectError("cancelled", [&] {
        download(artifact, parent, cancel, [&](Progress p) {
            if (p.received)
                cancel = true;
        }, &cancelled);
    });
    REQUIRE(!std::filesystem::exists(parent / artifact.name));
    REQUIRE(!std::filesystem::exists(parent / (artifact.name + L".partial")));

    cancel = false;
    Bytes valid(bytes);
    const auto result = download(artifact, parent, cancel, {}, &valid);
    REQUIRE(fileDigest(result) == normalizedDigest(artifact.digest));

    Bytes duplicate(bytes);
    expectError("operation_conflict", [&] { download(artifact, parent, cancel, {}, &duplicate); });
    REQUIRE(fileDigest(result) == normalizedDigest(artifact.digest));
}

TEST_CASE("Storage failures and cancellation after the final byte prevent flush", "[update]")
{
    for (int failure = 0; failure < 3; ++failure)
    {
        Bytes source("payload");
        Sink sink;
        Sha256 digest;
        std::atomic<bool> cancel{false};
        sink.failWrite = failure == 0;
        sink.failFlush = failure == 1;
        expectError(failure == 2 ? "cancelled" : "storage_failed", [&] {
            transfer(source, sink, digest, fixture(source.data), cancel, [&](Progress p) {
                if (failure == 2 && p.received == p.expected)
                    cancel = true;
            });
        });
        REQUIRE(!sink.flushed);
    }
}

TEST_CASE("Portable internal version, platform, binaries and safe archive paths", "[update]")
{
    TempScope temps;
    auto valid = zipFixture(temps.directory());
    validatePackage(valid, forFile(valid));
    for (const auto* name : {L"LightHostModern-Portable.zip", L"LightHostModern-v1.2.1-Portable.zip"})
    {
        const auto renamed = temps.directory() / name;
        std::filesystem::copy_file(valid, renamed);
        expectError("artifact_mismatch", [&] { validatePackage(renamed, forFile(renamed)); });
    }
    auto wrongVersion = zipFixture(temps.directory(), "1.2.1");
    expectError("version_mismatch", [&] { validatePackage(wrongVersion, forFile(wrongVersion)); });
    auto wrongPlatform = zipFixture(temps.directory(), "1.2.2", "arm64");
    expectError("architecture_mismatch", [&] { validatePackage(wrongPlatform, forFile(wrongPlatform)); });
    auto missing = zipFixture(temps.directory(), "1.2.2", "x64", true);
    expectError("package_incomplete", [&] { validatePackage(missing, forFile(missing)); });
    auto wrongPe = zipFixture(temps.directory(), "1.2.2", "x64", false, true);
    expectError("architecture_mismatch", [&] { validatePackage(wrongPe, forFile(wrongPe)); });
    auto escape = zipFixture(temps.directory(), "1.2.2", "x64", false, false, true);
    expectError("package_invalid", [&] { validatePackage(escape, forFile(escape)); });
}

TEST_CASE("MSI inspection is read-only and rejects version or architecture mismatch", "[update]")
{
    TempScope temps;
    const auto valid = temps.directory() / L"LightHostModern-1.2.2-Setup.msi";
    msiFixture(valid);
    const auto artifact = forFile(valid, Distribution::installed);
    validatePackage(valid, artifact);
    REQUIRE(fileDigest(valid) == normalizedDigest(artifact.digest));
    for (const auto* name : {L"LightHostModern-Setup.msi", L"LightHostModern-1.2.1-Setup.msi"})
    {
        const auto renamed = temps.directory() / name;
        std::filesystem::copy_file(valid, renamed);
        expectError("artifact_mismatch", [&] { validatePackage(renamed, forFile(renamed, Distribution::installed)); });
    }
    const auto wrongVersion = temps.directory() / L"LightHostModern-1.2.2-Setup.msi";
    msiFixture(wrongVersion, L"1.2.1");
    expectError("version_mismatch", [&] { validatePackage(wrongVersion, forFile(wrongVersion, Distribution::installed)); });
    const auto wrongArch = temps.directory() / L"LightHostModern-1.2.2-Setup.msi";
    msiFixture(wrongArch, L"1.2.2", L"Intel;1033");
    expectError("architecture_mismatch", [&] { validatePackage(wrongArch, forFile(wrongArch, Distribution::installed)); });
}

TEST_CASE("Installer requires arm plus both exits; timeouts and cancellation never install", "[update]")
{
    Apply normal;
    applyWhenReady(normal);
    REQUIRE(normal.installs == 1);
    REQUIRE(normal.time == 300);
    REQUIRE(normal.state == "completed");

    for (int blocked = 0; blocked < 3; ++blocked)
    {
        Apply pending;
        if (blocked == 0)
            pending.armAt = UINT64_MAX;
        if (blocked == 1)
            pending.hostExit = UINT64_MAX;
        if (blocked == 2)
            pending.uiExit = UINT64_MAX;
        applyWhenReady(pending, 1000);
        REQUIRE(pending.installs == 0);
        REQUIRE(pending.state == "shutdown_timeout");
    }

    Apply cancelled;
    cancelled.cancelAt = 300;
    applyWhenReady(cancelled);
    REQUIRE(cancelled.installs == 0);
    REQUIRE(cancelled.state == "cancelled");
}

TEST_CASE("Installer start failure, user cancellation, errors and restart results stay distinct", "[update]")
{
    for (auto code : {0u, 1602u, 1603u, 1641u, 3010u})
    {
        Apply environment;
        environment.exitCode = code;
        applyWhenReady(environment);
        REQUIRE(environment.state == installerOutcome(code));
        REQUIRE(environment.reportedCode == code);
        REQUIRE(installationCompleted(environment.state, environment.reportedCode) == (code == 0 || code == 3010 || code == 1641));
    }
    Apply failure;
    failure.failStart = true;
    applyWhenReady(failure);
    REQUIRE(failure.state == "installer_start_failed");
    REQUIRE(!installationCompleted(failure.state, failure.reportedCode));
}

TEST_CASE("Process creation identity and installation path prevent reuse or portable misclassification", "[update]")
{
    TempScope temps;
    const auto process = processHandle(GetCurrentProcessId());
    const auto created = processCreation(process.value);
    expectError("process_mismatch", [&] { (void)processHandle(GetCurrentProcessId(), created + 1); });
    const auto path = processPath(process.value);
    REQUIRE(detectDistribution(path) == Distribution::portable);
    const auto parent = temps.directory();
    std::filesystem::create_directory(parent / L"elsewhere");
    REQUIRE(sameDirectory(parent / L"host.exe", parent.wstring()));
    REQUIRE(!sameDirectory(parent / L"host.exe", (parent / L"elsewhere").wstring()));
}

TEST_CASE("Update host image must match the independently resolved shell layout", "[update]")
{
    TempScope temps;
    const auto self = processPath(GetCurrentProcess());
    const auto creation = processCreation(GetCurrentProcess());
    UpdatePaths control{self, self, {}, {}, Distribution::portable};
    verifyUpdateHost(control, GetCurrentProcess(), creation);
    expectError("process_mismatch", [&] { verifyUpdateHost(control, GetCurrentProcess(), creation + 1); });

    const auto unrelated = temps.directory() / L"WinUI/x64/Release/LightHostModern.WinUI/LightHostModernWinUI.exe";
    const auto other = resolveUpdatePaths(unrelated, false);
    expectError("process_mismatch", [&] { verifyUpdateHost(other, GetCurrentProcess(), creation); });
    expectError("process_mismatch", [&] { (void)resolveUpdatePaths(unrelated.parent_path() / L"OtherApp.exe", false); });
}

TEST_CASE("MSI upgrades select a unique registered directory and preserve custom paths", "[update]")
{
    using namespace lightHostModern::installation;
    REQUIRE(uniqueRoot({}).empty());
    const std::filesystem::path custom = LR"(D:\Audio Apps\LightHostModern)";
    REQUIRE(samePath(uniqueRoot({custom, LR"(d:\Audio Apps\LightHostModern\)"}), custom));
    REQUIRE_THROWS(uniqueRoot({custom, LR"(C:\Program Files\LightHostModern)"}));
    for (const auto* invalid : {L"", L"C:\\", L"relative\\app", L"C:\\bad\"name"})
        REQUIRE_THROWS(uniqueRoot({invalid}));
}

TEST_CASE("Update cache retains leased operations and bounds completed history", "[update]")
{
    TempScope temps;
    const auto parent = temps.directory();
    std::vector<std::filesystem::path> operations;
    Handle lease;
    for (int n = 0; n < 7; ++n)
    {
        const auto path = parent / (L"{" + std::wstring(juce::Uuid().toDashedString().toWideCharPointer()) + L"}");
        std::filesystem::create_directory(path);
        markUpdateCache(path);
        operations.push_back(path);
        std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * (n + 1)));
    }
    lease = updateCacheLease(operations.back());
    std::filesystem::last_write_time(operations.back(), std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 8));
    const auto unrelated = parent / L"user-files";
    std::filesystem::create_directory(unrelated);
    pruneUpdateCache(parent);
    REQUIRE(std::filesystem::exists(operations.back()));
    REQUIRE(std::filesystem::exists(unrelated));
    REQUIRE(!std::filesystem::exists(operations[5]));
    lease.reset();
    pruneUpdateCache(parent);
    REQUIRE(!std::filesystem::exists(operations.back()));
}
