#pragma once
#include "../../Source/RuntimeProfile.h"
#include "../../Source/ProductIdentity.h"
#include "../../Source/UpdateWindows.h"
#include "../../Source/UpdateCache.h"
#include "../../Source/UpdateSignature.h"
#include "UpdateHelperAuthority.h"
#include "HostTransport.h"
#include <winrt/Windows.Data.Json.h>
#include <chrono>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace lightHostModern::ui
{
struct AvailableUpdate
{
    std::wstring releaseUrl, version, artifactUrl;
    update::Artifact artifact;
    bool available = false;
    std::string signedManifest, signature;
};

struct CheckEnvironment
{
    std::filesystem::path shellPath;
    RuntimeProfile profile;
    std::filesystem::path metadataFile;
    const update::TrustedUpdateKey* trustKeys = update::trustedUpdateKeys.data();
    size_t trustKeyCount = update::trustedUpdateKeys.size();
    std::optional<update::Distribution> distributionOverride;
};

class UpdateService : public std::enable_shared_from_this<UpdateService>
{
    struct UpdateAuthority
    {
        update::UpdatePaths paths;
        std::shared_ptr<const ipc::PipePeer> peer;
        std::wstring pipe, helperDigest;
        std::string session;
        RuntimeProfile profile;
    };
public:
    AvailableUpdate latest;
    std::filesystem::path validatedPackage;
    std::string lastError;
    std::string applicationState;
    std::filesystem::path applicationLog;
    winrt::Windows::Foundation::IAsyncAction loadApplicationResultAsync(RuntimeProfile profile = RuntimeProfile::current())
    {
        auto lifetime = shared_from_this(); winrt::apartment_context ui;
        co_await winrt::resume_background();
        std::string state; std::filesystem::path resultPath;
        std::filesystem::file_time_type newest = (std::filesystem::file_time_type::min)();
        const auto parent = profile.test ? profile.directory / L"Temp" / L"Updates"
            : profile.uiSettings().parent_path() / L"Temp" / L"Updates";
        update::pruneUpdateCache(parent);
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator(parent, error))
        {
            // Directory enumeration order is unspecified. Inspect each bounded
            // report so old operation folders cannot hide the newest result.
            const auto file = entry.path() / L"update-result.json";
            const auto changed = std::filesystem::last_write_time(file, error);
            if (error || changed <= newest) continue;
            const auto result = readApplicationState(file);
            if (result.empty()) continue;
            newest = changed; state = result; resultPath = file;
        }
        if (state == "portable_pending")
        {
            // The new host can open its UI before the stable launcher exits
            // and the helper records confirmation or rollback.
            const auto deadline = GetTickCount64() + 46000;
            while (state == "portable_pending" && GetTickCount64() < deadline)
            {
                const bool active = applicationHelperIsActive(resultPath.parent_path());
                const auto result = readApplicationState(resultPath);
                if (!result.empty()) state = result;
                if (!active || state != "portable_pending") break;
                co_await winrt::resume_after(std::chrono::milliseconds(100));
            }
        }
        co_await ui;
        applicationState = std::move(state); applicationLog = std::move(resultPath);
    }
    std::shared_ptr<const ipc::PipePeer> updatePeer() const { return packageAuthority ? packageAuthority->peer : nullptr; }
    void cancel()
    {
        cancelled.store(true, std::memory_order_relaxed);
        const std::lock_guard<std::mutex> guard(eventMutex);
        if (const auto check = checkCancellation.lock()) check->store(true, std::memory_order_relaxed);
        if (cancelEvent && !committed) SetEvent(cancelEvent.value);
    }
    winrt::Windows::Foundation::IAsyncAction cancelAndWaitAsync()
    {
        auto lifetime = shared_from_this(); cancel();
        while (running.load(std::memory_order_acquire)) co_await winrt::resume_after(std::chrono::milliseconds(100));
    }
    winrt::Windows::Foundation::IAsyncAction checkAsync(std::wstring currentVersion, std::wstring pipe,
        std::string session, std::shared_ptr<const ipc::PipePeer> peer)
    {
        co_await checkWithEnvironmentAsync(std::move(currentVersion), std::move(pipe), std::move(session), std::move(peer),
            CheckEnvironment{update::processPath(GetCurrentProcess()), RuntimeProfile::current(), {},
                update::trustedUpdateKeys.data(), update::trustedUpdateKeys.size(), std::nullopt});
    }
    winrt::Windows::Foundation::IAsyncAction checkWithEnvironmentAsync(std::wstring currentVersion, std::wstring pipe,
        std::string session, std::shared_ptr<const ipc::PipePeer> peer, CheckEnvironment environment)
    {
        auto lifetime = shared_from_this(); winrt::apartment_context ui;
        const auto cancellation = std::make_shared<std::atomic<bool>>(false);
        {
            const std::lock_guard<std::mutex> guard(eventMutex);
            update::require(checkCancellation.expired(), "operation_conflict");
            checkCancellation = cancellation;
        }
        co_await winrt::resume_background();
        update::checkCancelled(*cancellation);
        std::unique_ptr<update::Input> source;
        const auto& profile = environment.profile;
        const auto testMetadata = !environment.metadataFile.empty() ? environment.metadataFile
            : (profile.directory / L"Temp" / L"update-fixture.json");
        const bool fixture = !environment.metadataFile.empty()
            || (profile.test && std::filesystem::is_regular_file(testMetadata));
        if (fixture) source = std::make_unique<update::FileInput>(testMetadata);
        else if (!profile.test)
            source = std::make_unique<update::ReleaseMetadataInput>();
        else
        {
            co_await ui;
            update::checkCancelled(*cancellation);
            availableAuthority.reset();
            localFixture.clear();
            localFixtureDelay = 0;
            latest = {};
            co_return;
        }
        std::string body; std::array<char, 16384> buffer{};
        for (;;)
        {
            update::checkCancelled(*cancellation);
            const auto count = source->read(buffer.data(), buffer.size()); if (!count) break;
            update::require(count <= 4 * 1024 * 1024 - body.size(), "metadata_invalid"); body.append(buffer.data(), count);
        }
        if (body.rfind("\xef\xbb\xbf", 0) == 0) body.erase(0, 3);
        const auto json = ipc::parseObject(body);
        std::filesystem::path fixtureSource;
        unsigned fixtureDelay = 0;
        if (fixture)
        {
            currentVersion = json.GetNamedString(L"reportedCurrentVersion", winrt::hstring(currentVersion));
            const auto localPackage = std::wstring(json.GetNamedString(L"localPackage", L""));
            if (!localPackage.empty())
            {
                const auto candidatePath = std::filesystem::path(localPackage);
                update::require(candidatePath.is_absolute(), "metadata_invalid");
                fixtureSource = std::filesystem::weakly_canonical(candidatePath);
                const auto fixtureRoot = !environment.metadataFile.empty() ? environment.metadataFile.parent_path()
                    : (profile.directory / L"Temp");
                const auto relative = fixtureSource.lexically_relative(std::filesystem::weakly_canonical(fixtureRoot));
                update::require(!relative.empty() && *relative.begin() != L".." && !relative.is_absolute(), "metadata_invalid");
            }
            const auto delay = json.GetNamedNumber(L"chunkDelayMs", 0);
            update::require(delay >= 0 && delay <= 50 && std::floor(delay) == delay, "metadata_invalid");
            fixtureDelay = static_cast<unsigned>(delay);
        }
        AvailableUpdate candidate;
        candidate.version = json.GetNamedString(L"tag_name", L"");
        candidate.releaseUrl = json.GetNamedString(L"html_url", L"");
        const auto releaseVersion = update::parseVersion(candidate.version), current = update::parseVersion(currentVersion);
        candidate.available = !candidate.version.empty() && candidate.version.front() == L'v'
            && releaseVersion && current && *releaseVersion > *current
            && candidate.releaseUrl == identity::releaseTagUrl + candidate.version
            && !json.GetNamedBoolean(L"draft", !fixture) && !json.GetNamedBoolean(L"prerelease", !fixture);
        std::shared_ptr<UpdateAuthority> authority;
        // Signed in-app replacement remains available only to isolated local fixtures.
        if (candidate.available && profile.test && fixture && !fixtureSource.empty())
        {
            try
            {
                update::require(peer && !pipe.empty() && !session.empty(), "process_mismatch");
                auto paths = update::resolveUpdatePaths(environment.shellPath, profile.test);
                if (environment.distributionOverride) paths.distribution = *environment.distributionOverride;
                update::verifyUpdateHost(paths, peer->process.get(), peer->created);
                const auto distribution = paths.distribution;
                candidate.artifact.distribution = distribution;
                for (const auto& value : json.GetNamedArray(L"assets", ipc::JsonArray{}))
                {
                    if (value.ValueType() != ipc::JsonValueType::Object) continue;
                    const auto asset = value.GetObject();
                    if (!update::artifactNameAllowed(distribution, candidate.version, std::wstring(asset.GetNamedString(L"name", L"")))) continue;
                    try {
                    auto& artifact = candidate.artifact;
                    artifact.name = asset.GetNamedString(L"name"); artifact.version = candidate.version;
                    artifact.url = asset.GetNamedString(L"browser_download_url", L"");
                    const auto size = asset.GetNamedNumber(L"size", 0);
                    update::require(std::isfinite(size) && size > 0 && size <= update::maximumPackageBytes && std::floor(size) == size, "size_mismatch");
                    artifact.bytes = static_cast<uint64_t>(size);
                    const auto digest = asset.GetNamedValue(L"digest", ipc::JsonValue::CreateNullValue());
                    if (digest.ValueType() == ipc::JsonValueType::String) artifact.digest = digest.GetString();
                    artifact.validate(); candidate.artifactUrl = artifact.url;
                    } catch (...) { candidate.artifactUrl.clear(); }
                    break;
                }
                // GitHub availability is independent of eligibility for unattended file
                // replacement. Authenticate exact manifest bytes using embedded roots.
                if(!candidate.artifactUrl.empty()) {
                    update::require(environment.trustKeys && environment.trustKeyCount > 0,"signature_untrusted");
                    update::require(distribution!=update::Distribution::portable||!paths.portableRoot.empty(),"portable_migration_required");
                    update::require(distribution!=update::Distribution::portable||update::portableDurabilitySupported(paths.portableRoot),"filesystem_unsupported");
                    auto expectedHelperDigest = update::trustedHelperDigest(paths);
                    auto fetch=[&](const wchar_t* name,size_t limit) {
                        update::checkCancelled(*cancellation);
                        std::string data;
                        update::FileInput input(fixtureSource.parent_path()/name);
                        std::array<char,16384> chunk{};
                        for (;;) {
                            update::checkCancelled(*cancellation);
                            const auto count = input.read(chunk.data(), chunk.size());
                            if (!count) break;
                            update::require(count<=limit-data.size(),"metadata_invalid");data.append(chunk.data(),count);
                        }return data;
                    };
                    candidate.signedManifest=fetch(L"update-manifest.json",4*1024*1024);candidate.signature=fetch(L"update-manifest.sig",16384);
                    const auto manifest=ipc::parseObject(candidate.signedManifest);
                    update::verifyManifestSignature(candidate.signedManifest,candidate.signature,winrt::to_string(manifest.GetNamedString(L"keyId")),
                        environment.trustKeys,environment.trustKeyCount);
                    update::require(manifest.GetNamedNumber(L"formatVersion")==1&&manifest.GetNamedString(L"architecture")==L"x64"
                        &&manifest.GetNamedNumber(L"minimumLauncher")==1
                        &&update::parseVersion(std::wstring(manifest.GetNamedString(L"version")))==releaseVersion,"metadata_invalid");
                    bool found=false;
                    for(const auto& value:manifest.GetNamedArray(L"artifacts")) {
                        const auto entry=value.GetObject();if(entry.GetNamedString(L"name")!=candidate.artifact.name)continue;
                        update::require(!found,"metadata_invalid");found=true;
                        update::require(entry.GetNamedNumber(L"size")==double(candidate.artifact.bytes)
                            &&update::normalizedDigest(std::wstring(entry.GetNamedString(L"digest")))==update::normalizedDigest(candidate.artifact.digest),"checksum_mismatch");
                    }
                    update::require(found,"artifact_mismatch");
                    authority = std::make_shared<UpdateAuthority>(
                        UpdateAuthority{paths, std::move(peer), std::move(pipe), std::move(expectedHelperDigest), std::move(session), profile});
                }
            }
            catch (...)
            {
                candidate.artifactUrl.clear();
                candidate.signedManifest.clear();
                candidate.signature.clear();
                authority.reset();
            }
        }
        update::checkCancelled(*cancellation);
        co_await ui;
        update::checkCancelled(*cancellation);
        availableAuthority = std::move(authority);
        localFixture = fixtureSource; localFixtureDelay = fixtureDelay;
        latest = std::move(candidate);
    }

    winrt::Windows::Foundation::IAsyncAction downloadAsync(update::ProgressCallback progress)
    {
        auto lifetime = shared_from_this(); const auto release = latest; winrt::apartment_context ui;
        const auto authority = availableAuthority;
        const auto fixture = localFixture;
        const auto fixtureDelay = localFixtureDelay;
        update::require(!running.exchange(true), "operation_conflict");
        cancelled.store(false); lastError.clear(); validatedPackage.clear(); pendingPackage.clear();
        packageAuthority.reset();
        co_await winrt::resume_background();
        struct Finish { std::atomic<bool>& value; ~Finish() { value.store(false, std::memory_order_release); } } finish{running};
        std::exception_ptr failure; std::string failureCode;
        try
        {
            update::require(authority && authority->peer && !authority->pipe.empty() && !authority->session.empty(), "process_mismatch");
            update::require(!authority->helperDigest.empty(), "helper_identity_mismatch");
            release.artifact.validate();
            const auto& profile = authority->profile;
            const auto parent = profile.test ? profile.directory / L"Temp" / L"Updates"
                : profile.uiSettings().parent_path() / L"Temp" / L"Updates";
            std::filesystem::create_directories(parent);
            GUID id{}; winrt::check_hresult(CoCreateGuid(&id));
            wchar_t identifier[40]{}; StringFromGUID2(id, identifier, 40);
            operation = parent / identifier;
            update::require(std::filesystem::create_directory(operation), "storage_failed");
            cacheLease=update::updateCacheLease(operation);update::markUpdateCache(operation);
            update::require(!release.signedManifest.empty()&&!release.signature.empty(),"signature_untrusted");
            {update::FileOutput file(operation/L"update-manifest.json");file.write(release.signedManifest.data(),release.signedManifest.size());file.flush();}
            {update::FileOutput file(operation/L"update-manifest.sig");file.write(release.signature.data(),release.signature.size());file.flush();}
            update::require(profile.test && !fixture.empty(), "process_mismatch");
            FixtureInput injected(fixture, fixtureDelay);
            pendingPackage = update::download(injected, release.artifact, operation, cancelled, progress);
            update::checkCancelled(cancelled);
            co_await verifyActiveHostAsync(*authority);
            const auto process = startHelper(*authority, release.artifact, false);
            const auto started = GetTickCount64();
            while (WaitForSingleObject(process.value, 100) == WAIT_TIMEOUT)
            {
                if (GetTickCount64() - started > 180000)
                { TerminateProcess(process.value, ERROR_TIMEOUT); WaitForSingleObject(process.value, 5000); throw update::Error("validation_timeout"); }
            }
            update::checkCancelled(cancelled);
            const auto result = readResult();
            update::require(ipc::extractString(result, "state") == "validated", resultCode(result).c_str());
        }
        catch (const update::Error& error) { failureCode = error.code; failure = std::current_exception(); discardPackage(); }
        catch (...) { failureCode = "storage_failed"; failure = std::current_exception(); discardPackage(); }
        co_await ui;
        lastError = std::move(failureCode);
        if (failure) std::rethrow_exception(failure);
        validatedPackage = pendingPackage;
        packageAuthority = authority;
        packageArtifact = release.artifact;
    }

    winrt::Windows::Foundation::IAsyncAction prepareUpdateAsync()
    {
        auto lifetime = shared_from_this(); winrt::apartment_context ui;
        const auto authority = packageAuthority;
        const auto artifact = packageArtifact;
        update::require(!running.exchange(true), "operation_conflict");
        lastError.clear();
        co_await winrt::resume_background();
        struct Finish { std::atomic<bool>& value; ~Finish() { value.store(false, std::memory_order_release); } } finish{running};
        std::exception_ptr failure; std::string failureCode;
        try
        {
            update::require(authority && (!authority->profile.test || artifact.distribution == update::Distribution::portable)
                && !validatedPackage.empty(), "distribution_mismatch");
            update::checkCancelled(cancelled);
            co_await verifyActiveHostAsync(*authority);
            update::require(authority->paths.distribution == artifact.distribution, "distribution_mismatch");
            eventBase = L"Local\\LightHostModernUpdate-" + operation.filename().wstring();
            {
                const std::lock_guard<std::mutex> guard(eventMutex);
                armEvent = update::Handle(CreateEventW(nullptr, TRUE, FALSE, (eventBase + L"-arm").c_str()));
                cancelEvent = update::Handle(CreateEventW(nullptr, TRUE, FALSE, (eventBase + L"-cancel").c_str()));
                update::windowsCheck(bool(armEvent) && bool(cancelEvent), "helper_start_failed");
            }
            update::Handle ready(CreateEventW(nullptr, TRUE, FALSE, (eventBase + L"-ready").c_str()));
            update::windowsCheck(bool(ready), "helper_start_failed");
            update::checkCancelled(cancelled);
            helper = startHelper(*authority, artifact, true);
            HANDLE signals[] = {ready.value, helper.value};
            const auto started = GetTickCount64();
            for (;;)
            {
                update::checkCancelled(cancelled);
                const auto status = WaitForMultipleObjects(2, signals, FALSE, 100);
                if (status == WAIT_OBJECT_0) break;
                if (status != WAIT_TIMEOUT || GetTickCount64() - started > 180000)
                    throw update::Error(resultCode(readResult(), "helper_start_failed"));
            }
        }
        catch (const update::Error& error) { failureCode = error.code; failure = std::current_exception(); cancel(); }
        catch (...) { failureCode = "helper_start_failed"; failure = std::current_exception(); cancel(); }
        co_await ui;
        lastError = std::move(failureCode);
        if (failure) std::rethrow_exception(failure);
    }
    void armUpdate()
    {
        const std::lock_guard<std::mutex> guard(eventMutex);
        update::checkCancelled(cancelled);
        update::windowsCheck(bool(armEvent) && SetEvent(armEvent.value), "helper_start_failed"); committed = true;
    }
    void abortUpdate()
    {
        const std::lock_guard<std::mutex> guard(eventMutex);
        committed = false;
        if(cancelEvent) SetEvent(cancelEvent.value);
    }
private:
    static std::string readApplicationState(const std::filesystem::path& path)
    {
        // Allow atomic replacement while we read the previous complete report.
        const update::Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        LARGE_INTEGER size{};
        if (!file || !GetFileSizeEx(file.value, &size) || size.QuadPart <= 0 || size.QuadPart > 65536) return {};
        std::string bytes(static_cast<size_t>(size.QuadPart), '\0');
        DWORD read = 0;
        if (!ReadFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)
            || read != bytes.size()) return {};
        try
        {
            const auto report = ipc::parseObject(bytes);
            auto state = winrt::to_string(report.GetNamedString(L"state", L""));
            if (state == "validated" || state == "ready") return {};
            if (report.GetNamedString(L"phase", L"") == L"apply")
            {
                if (report.HasKey(L"portableCandidate"))
                {
                    if (state == "installing") return "portable_pending";
                    if (state == "update_apply_failed" && report.GetNamedString(L"detail", L"") == L"portable_rolled_back")
                        return "portable_rolled_back";
                }
                return state;
            }
            // Earlier helpers did not identify the phase. Only recognize
            // states that identify an apply result in their report format.
            if (state == "completed" || state == "restart_required" || state == "cancelled" || state == "shutdown_timeout"
                || state == "installer_start_failed" || state == "install_failed" || state == "installing"
                || state == "update_apply_failed" || state == "rollback_failed" || state == "restart_launch_failed"
                || state == "restart_location_unknown") return state;
        }
        catch (...) {}
        return {};
    }
    static bool applicationHelperIsActive(const std::filesystem::path& operation)
    {
        const update::Handle probe(CreateFileW((operation / L".helper-active").c_str(), GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        return !probe && GetLastError() == ERROR_SHARING_VIOLATION;
    }
    struct FixtureInput final : update::Input
    {
        update::FileInput input; unsigned delay;
        FixtureInput(const std::filesystem::path& path, unsigned milliseconds) : input(path), delay(milliseconds) {}
        size_t read(void* bytes, size_t capacity) override
        {
            if (delay) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            return input.read(bytes, (std::min)(capacity, size_t(65536)));
        }
    };
    std::atomic<bool> cancelled{false}, running{false};
    std::filesystem::path operation, pendingPackage;
    std::filesystem::path localFixture;
    unsigned localFixtureDelay = 0;
    std::shared_ptr<const UpdateAuthority> availableAuthority, packageAuthority;
    update::Artifact packageArtifact;
    update::Handle helper, armEvent, cancelEvent, cacheLease;
    std::wstring eventBase;
    std::mutex eventMutex;
    std::weak_ptr<std::atomic<bool>> checkCancellation;
    bool committed = false;
    std::string readResult() const
    {
        const auto file = operation / L"update-result.json";
        if (!std::filesystem::exists(file) || std::filesystem::file_size(file) > 65536) return {};
        std::ifstream input(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    }
    static std::string resultCode(const std::string& result, const char* fallback = "package_invalid")
    { const auto state = ipc::extractString(result, "state"); return state.empty() || state == "validated" || state == "ready" ? fallback : state; }
    void discardPackage()
    { if (!pendingPackage.empty()) DeleteFileW(pendingPackage.c_str()); pendingPackage.clear(); }
    static winrt::Windows::Foundation::IAsyncAction verifyActiveHostAsync(const UpdateAuthority& authority)
    {
        auto transport = std::make_shared<ipc::ClientState>();
        const auto response = winrt::to_string(co_await ipc::requestAsync(transport, authority.pipe, "hello", 3000, authority.peer));
        update::require(ipc::extractString(response, "status") == "ok"
            && ipc::extractString(response, "hostSession") == authority.session, "process_mismatch");
        update::verifyUpdateHost(authority.paths, authority.peer->process.get(), authority.peer->created);
    }
    update::Handle startHelper(const UpdateAuthority& authority, const update::Artifact& artifact, bool apply)
    {
        std::vector<std::wstring> arguments{L"--mode", apply ? L"apply" : L"validate-signed", L"--operation", operation.wstring(),
            L"--package", pendingPackage.wstring(), L"--version", artifact.version, L"--size", std::to_wstring(artifact.bytes),
            L"--sha256", artifact.digest, L"--distribution", artifact.distribution == update::Distribution::portable ? L"portable" : L"installed"};
        if (apply)
            arguments.insert(arguments.end(), {L"--host-pid", std::to_wstring(authority.peer->pid), L"--host-created", std::to_wstring(authority.peer->created),
                L"--ui-pid", std::to_wstring(GetCurrentProcessId()), L"--ui-created", std::to_wstring(update::processCreation(GetCurrentProcess())),
                L"--events", eventBase});
        const auto& profile = authority.profile;
        if (profile.test) arguments.insert(arguments.end(), {L"--test-profile", profile.name, L"--profile-root", profile.directory.parent_path().wstring()});
        return update::launchVerifiedUpdateHelper(authority.paths, authority.peer->process.get(),
            authority.peer->created, authority.helperDigest, operation, apply, arguments);
    }
};
}
