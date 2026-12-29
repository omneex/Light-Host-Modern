#pragma once
#include "UpdatePackage.h"
#include "PortableLayout.h"
#include <functional>

namespace lightHostModern::update
{
// Preparation publishes only a complete, authenticated, inactive directory.
// Activation replaces one small descriptor. Never replace the running launcher.
class PortableUpdate
{
    std::filesystem::path root,work;
    PayloadRef candidate;
    Handle lease;
    UpdateTrust trust;
    uint64_t activationSequence = 0;
    void cleanAbandonedWork() noexcept {
        // Called only while holding the installation's update lock. A live
        // preparer cannot share that lock, including after an interrupted run.
        try {
            for (const auto& entry : std::filesystem::directory_iterator(root)) {
                const auto name = juce::String(entry.path().filename().wstring().c_str());
                const juce::String prefix = ".lighthost-stage-";
                if (!name.startsWith(prefix) || name.length() != prefix.length() + 32
                    || !name.substring(prefix.length()).containsOnly("0123456789abcdef")) continue;
                noReparsePath(entry.path());
                const auto marker = entry.path() / L".lighthost-owned-stage";
                if (!std::filesystem::is_regular_file(marker)) continue;
                noReparsePath(marker);
                if (readSmallFile(marker) != "LightHostModern portable staging v1") continue;
                for (const auto& child : std::filesystem::recursive_directory_iterator(entry.path())) noReparsePath(child.path());
                std::error_code ignored; std::filesystem::remove_all(entry.path(), ignored);
            }
        } catch (...) {} // Cleanup does not invalidate an otherwise usable update.
    }
    void cleanWork() noexcept {
        if(work.empty())return;
        try {noReparsePath(work);require(work.parent_path()==root&&work.filename().wstring().rfind(L".lighthost-stage-",0)==0,"unsafe_update_path");
            for(const auto& entry:std::filesystem::recursive_directory_iterator(work))noReparsePath(entry.path());
            std::error_code error;std::filesystem::remove_all(work,error);
        }catch(...){}
    }
    bool reusablePayload(const PayloadRef& next) const {
        try {
            verifyPayload(root, next, false, trust);
            return true;
        } catch (const Error& error) {
            const auto& code = error.code;
            if (code == "checksum_mismatch" || code == "metadata_invalid" || code == "size_mismatch"
                || code == "package_incomplete" || code == "package_invalid"
                || code == "signature_invalid" || code == "signature_untrusted")
                return false;
            throw;
        }
    }
    void publishPayload(const PortableStore& store, const PayloadRef& next, const std::filesystem::path& staging,
                        const std::function<bool()>& cancelled) const {
        const auto target = root / L"versions" / next.id.toWideCharPointer();
        noReparsePath(target);
        require(!cancelled(), "cancelled");
        const bool exists = std::filesystem::exists(target);
        if (exists && reusablePayload(next)) return;
        require(!store.repairProtected(next.id), "operation_conflict");
        if (!exists) {
            require(!cancelled(), "cancelled");
            windowsCheck(MoveFileExW(staging.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH), "storage_failed");
            return;
        }
        require(std::filesystem::is_directory(target), "unsafe_update_path");
        for (const auto& entry : std::filesystem::recursive_directory_iterator(target)) noReparsePath(entry.path());
        const auto inventory = target / L"payload-manifest.json";
        if (std::filesystem::is_regular_file(inventory)) {
            // A running payload holds this file without delete sharing. The
            // portable lock also prevents a launcher from selecting it here.
            Handle probe(CreateFileW(inventory.c_str(), GENERIC_READ | DELETE, FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            windowsCheck(bool(probe), "operation_conflict");
        }
        const auto quarantine = root / (L".lighthost-damaged-" + std::wstring(next.id.toWideCharPointer())
            + L"-" + std::wstring(juce::Uuid().toString().toWideCharPointer()));
        noReparsePath(quarantine);
        require(!cancelled(), "cancelled");
        windowsCheck(MoveFileExW(target.c_str(), quarantine.c_str(), MOVEFILE_WRITE_THROUGH), "storage_failed");
        try {
            require(!cancelled(), "cancelled");
            windowsCheck(MoveFileExW(staging.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH), "storage_failed");
        } catch (...) {
            // Never replace a new occupant. If the restore itself fails, the
            // displaced directory remains outside automatic staging cleanup.
            MoveFileExW(quarantine.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH);
            throw;
        }
    }
public:
    explicit PortableUpdate(UpdateTrust trusted={}):trust(trusted){}
    ~PortableUpdate(){cleanWork();}
    void releaseLock(){lease.reset();}
    static std::filesystem::path safeRelative(const juce::String& raw) {
        auto path=payloadRelative(raw);const auto name=raw.replaceCharacter('\\','/');const auto first=name.upToFirstOccurrenceOf("/",false,false);
        const bool licenseNotice = first=="Licenses" && name.containsChar('/')
            && (name.endsWithIgnoreCase(".txt") || name.endsWithIgnoreCase(".md"));
        require(first=="WinUI"||licenseNotice||(!name.containsChar('/')&&(first.endsWithIgnoreCase(".dll")||first=="release-info.json"
            ||first=="legacy-payload-files.json"||first=="payload-manifest.json"||first=="README.md"||first.equalsIgnoreCase("LICENSE")||first=="THIRD-PARTY-NOTICES.txt"
            ||first=="LightHostModern.exe"||first=="LightHostModernScanner.exe"||first=="LightHostModernUpdateHelper.exe"||first=="LightHostModernWorker.exe"
            ||first=="Light Host Modern.exe"||first=="LightHostScanner.exe"||first=="LightHostUpdateHelper.exe"||first=="LightHostWinUI.exe")),"unsafe_update_path");return path;
    }
    void prepare(const std::filesystem::path& package,const Artifact& artifact,const std::filesystem::path& destination,
        const std::function<bool()>& cancelled=[] {return false;})
    {
        candidate = {};
        activationSequence = 0;
        require(artifact.distribution==Distribution::portable,"distribution_mismatch");
        root=extendedFilePath(destination);noReparsePath(root);
        require(std::filesystem::is_regular_file(root/L"portable-layout.json"),"portable_migration_required");
        require(portableDurabilitySupported(root),"filesystem_unsupported");
        PortableStore store(root,trust);lease=store.lock();
        cleanAbandonedWork();
        validatePackage(package,artifact);const auto signedManifest=verifySignedArtifact(package.parent_path(),artifact,trust);
        require(!cancelled(),"cancelled");
        work=root/(L".lighthost-stage-"+std::wstring(juce::Uuid().toString().toWideCharPointer()));
        require(std::filesystem::create_directory(work),"storage_failed");
        { FileOutput marker(work/L".lighthost-owned-stage"); const std::string body="LightHostModern portable staging v1"; marker.write(body.data(),body.size()); marker.flush(); }
        juce::FileInputStream input(juce::File(package.c_str()));juce::ZipFile zip(input);
        const auto index=zip.getIndexOfFileName("portable-layout.json");require(index>=0,"portable_migration_required");
        auto layoutStream=std::unique_ptr<juce::InputStream>(zip.createStreamForEntry(index));require(bool(layoutStream),"package_invalid");
        const auto layout=parseBoundedJson(layoutStream->readEntireStreamAsString());require((int)layout["formatVersion"]==portableLayoutVersion,"layout_unsupported");
        const auto next=PayloadRef::parse(layout["initial"]);
        require(normalizedDigest(signedManifest["portableInventorySha256"].toString().toWideCharPointer())==normalizedDigest(next.inventoryHash.toWideCharPointer()),"checksum_mismatch");
        const auto prefix="versions/"+next.id+"/";
        const auto staging=work/L"versions"/next.id.toWideCharPointer();std::filesystem::create_directories(staging);
        std::array<char,262144> buffer{};
        for(int i=0;i<zip.getNumEntries();++i) {
            require(!cancelled(),"cancelled");const auto* entry=zip.getEntry(i);const auto name=entry->filename.replaceCharacter('\\','/');
            if(name.endsWithChar('/')||!name.startsWith(prefix))continue;
            const auto relative=safeRelative(name.substring(prefix.length()));const auto target=staging/relative;
            noReparsePath(target);std::filesystem::create_directories(target.parent_path());
            auto stream=std::unique_ptr<juce::InputStream>(zip.createStreamForEntry(i));require(bool(stream),"package_invalid");FileOutput output(target);int64_t copied=0;
            for(;;) { require(!cancelled(),"cancelled");const auto n=stream->read(buffer.data(),(int)buffer.size());if(n<=0)break;
                copied+=n;require(copied<=entry->uncompressedSize,"size_mismatch");output.write(buffer.data(),n); }
            require(copied==entry->uncompressedSize,"package_invalid");output.flush();
        }
        for(const auto* name:{L"update-manifest.json",L"update-manifest.sig"}) {
            const auto body=readSmallFile(package.parent_path()/name);FileOutput output(staging/(L"."+std::wstring(name)));output.write(body.data(),body.size());output.flush();
        }
        verifyPayload(work,next,false,trust);
        publishPayload(store,next,staging,cancelled);
        candidate=next;
        cleanWork();work.clear();
    }
    void apply(const std::function<void(size_t)>& checkpoint={}) {
        require(bool(lease)&&!candidate.empty(),"package_incomplete");
        if (checkpoint) checkpoint(0);
        activationSequence = PortableStore(root, trust).activate(candidate);
        if (checkpoint) checkpoint(1);
        lease.reset();
    }
    const PayloadRef& activatedPayload() const { return candidate; }
    const char* activationResult() const
    {
        try
        {
            const auto state = PortableStore(root, trust).load();
            const auto matches = [&](const PayloadRef& payload) {
                return payload.id == candidate.id && payload.inventoryHash == candidate.inventoryHash;
            };
            if (activationSequence && state.sequence > activationSequence)
            {
                if (matches(state.confirmed)) return "completed";
                if (!matches(state.candidate)) return "portable_rolled_back";
            }
        }
        catch (...) {}
        // Keep the old shell's recognized state for an unresolved launch.
        return "installing";
    }
};
}
