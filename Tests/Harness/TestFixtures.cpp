#include "TestFixtures.h"
#include "KnownPluginNames.h"
#include "PluginInstances.h"
#include "PluginScanController.h"
#include "PortableUpdate.h"
#include "SessionStore.h"
#include "UpdateCache.h"
#include "UpdatePackage.h"
#include <array>
#include <chrono>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace lightHostModern::tests::fixtures
{
namespace
{
using namespace juce;

void requireCondition(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

struct EphemeralSigningKey
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    std::string blobHex;
    update::TrustedUpdateKey trusted;

    static std::string hex(const std::vector<unsigned char>& bytes)
    {
        std::string result;
        result.reserve(bytes.size() * 2);
        for (const auto byte : bytes)
        {
            result += "0123456789abcdef"[byte >> 4];
            result += "0123456789abcdef"[byte & 15];
        }
        return result;
    }

    EphemeralSigningKey()
    {
        update::require(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_RSA_ALGORITHM, nullptr, 0) >= 0, "test_key_failed");
        update::require(BCryptGenerateKeyPair(algorithm, &key, 2048, 0) >= 0 && BCryptFinalizeKeyPair(key, 0) >= 0, "test_key_failed");
        ULONG size = 0;
        update::require(BCryptExportKey(key, nullptr, BCRYPT_RSAPUBLIC_BLOB, nullptr, 0, &size, 0) >= 0, "test_key_failed");
        std::vector<unsigned char> blob(size);
        update::require(BCryptExportKey(key, nullptr, BCRYPT_RSAPUBLIC_BLOB, blob.data(), size, &size, 0) >= 0, "test_key_failed");
        blobHex = hex(blob);
        trusted = {"ephemeral-test-only", blobHex};
    }

    ~EphemeralSigningKey()
    {
        if (key)
            BCryptDestroyKey(key);
        if (algorithm)
            BCryptCloseAlgorithmProvider(algorithm, 0);
    }

    update::UpdateTrust trust() const
    {
        return {&trusted, 1};
    }

    std::string sign(const std::string& body) const
    {
        update::Sha256 hash;
        hash.append(body.data(), body.size());
        const auto wide = hash.finish();
        auto digest = update::decodeHex(std::string(wide.begin(), wide.end()));
        BCRYPT_PKCS1_PADDING_INFO padding{BCRYPT_SHA256_ALGORITHM};
        ULONG size = 0;
        update::require(BCryptSignHash(key, &padding, digest.data(), static_cast<ULONG>(digest.size()), nullptr, 0, &size, BCRYPT_PAD_PKCS1) >= 0, "test_key_failed");
        std::vector<unsigned char> signature(size);
        update::require(BCryptSignHash(key, &padding, digest.data(), static_cast<ULONG>(digest.size()), signature.data(), size, &size, BCRYPT_PAD_PKCS1) >= 0, "test_key_failed");
        return hex(signature);
    }
};

struct TempDirectoryList
{
    std::vector<std::filesystem::path> directories;

    std::filesystem::path create()
    {
        const auto path = std::filesystem::temp_directory_path()
            / (L"lhm-fixture-" + std::wstring(Uuid().toString().toWideCharPointer()));
        std::filesystem::create_directories(path);
        directories.push_back(path);
        return path;
    }

    ~TempDirectoryList()
    {
        for (auto it = directories.rbegin(); it != directories.rend(); ++it)
        {
            std::error_code ignored;
            std::filesystem::remove_all(update::extendedFilePath(*it), ignored);
        }
    }
};

std::string dummyPeImage(bool x64 = true)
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

update::Artifact artifactForFile(const std::filesystem::path& file,
                                 update::Distribution distribution = update::Distribution::portable,
                                 const std::wstring& version = L"v1.2.2")
{
    update::Artifact artifact;
    artifact.distribution = distribution;
    artifact.version = version;
    artifact.name = update::versionedArtifactName(distribution, version);
    artifact.bytes = std::filesystem::file_size(file);
    artifact.digest = update::fileDigest(file);
    artifact.url = L"https://github.com/heide-oficial/Light-Host-Modern/releases/download/" + artifact.version + L"/" + artifact.name;
    return artifact;
}

update::PayloadRef writeLayoutFixture(const std::filesystem::path& root, const char* version)
{
    update::PayloadRef ref{String(version) + "-abcdef", {}};
    const auto payload = root / L"versions" / ref.id.toWideCharPointer();
    std::filesystem::create_directories(payload);
    Array<var> files;
    const auto add = [&](const char* name, const std::string& bytes) {
        const auto path = payload / update::payloadRelative(name);
        std::filesystem::create_directories(path.parent_path());
        {
            update::FileOutput file(path);
            file.write(bytes.data(), bytes.size());
            file.flush();
        }
        DynamicObject::Ptr item = new DynamicObject;
        item->setProperty("path", name);
        item->setProperty("size", static_cast<int64>(bytes.size()));
        item->setProperty("sha256", String(update::fileDigest(path).c_str()));
        files.add(var(item.get()));
    };
    for (const auto* name : {"LightHostModern.exe", "LightHostModernScanner.exe", "LightHostModernUpdateHelper.exe", "WinUI/x64/Release/LightHostModern.WinUI/LightHostModernWinUI.exe"})
        add(name, dummyPeImage());
    const auto info = std::string("{\"name\":\"LightHostModern\",\"version\":\"") + version + "\",\"platform\":\"x64\"}";
    add("release-info.json", info);
    add("legacy-payload-files.json", "[]");
    add("THIRD-PARTY-NOTICES.txt", "Fixture notices");
    add("Licenses/JUCE.txt", "Fixture license");
    add("Licenses/nested/NOTICE.md", "Fixture notice");
    DynamicObject::Ptr inventory = new DynamicObject;
    inventory->setProperty("formatVersion", 1);
    inventory->setProperty("platform", "x64");
    inventory->setProperty("version", version);
    inventory->setProperty("files", files);
    update::durableJson(payload / L"payload-manifest.json", var(inventory.get()));
    ref.inventoryHash = String(update::fileDigest(payload / L"payload-manifest.json").c_str());
    DynamicObject::Ptr layout = new DynamicObject;
    layout->setProperty("formatVersion", 1);
    layout->setProperty("initial", ref.json());
    update::durableJson(root / L"portable-layout.json", var(layout.get()));
    File((root / L"release-info.json").c_str()).replaceWithText(info);
    File((root / L"LightHostModern.exe").c_str()).replaceWithText("stable launcher");
    return ref;
}

void waitScanIdle(PluginScanController& controller, unsigned timeoutMs = 10000)
{
    const auto deadline = GetTickCount64() + timeoutMs;
    while (controller.status().active && GetTickCount64() < deadline)
        Sleep(10);
    requireCondition(!controller.status().active, "scan did not complete");
}
}

PluginDescription makeTestPluginDescription(int uid)
{
    PluginDescription description;
    description.name = "Effect";
    description.pluginFormatName = "VST3";
    description.fileOrIdentifier = "C:\\Plugins\\Effect.vst3";
    description.uniqueId = uid;
    description.deprecatedUid = 100;
    return description;
}

int writeUiFixture(const File& destination,
                   int count,
                   bool loadedFixture,
                   const File& processorCache,
                   bool legacyLoadedFixture)
{
    if (count < 1 || count > 1000)
        return 2;
    loadedFixture = loadedFixture || legacyLoadedFixture;
    PluginDescription simulatedProcessor;
    if (loadedFixture)
    {
        const auto cache = XmlDocument::parse(processorCache);
        const auto* entry = cache ? cache->getChildByName("ENTRY") : nullptr;
        const auto* description = entry ? entry->getChildByName("PLUGIN") : nullptr;
        if (!description || entry->getStringAttribute("verifiedMetadata") != "verified"
            || !simulatedProcessor.loadFromXml(*description)
            || simulatedProcessor.name != "LightHostModern Scenario Fixture"
            || simulatedProcessor.manufacturerName != "LightHostModern Tests"
            || !File(simulatedProcessor.fileOrIdentifier).existsAsFile())
            return 3;
    }

    XmlElement properties("PROPERTIES");
    auto* known = properties.createNewChildElement("VALUE");
    known->setAttribute("name", "pluginList");
    auto* database = known->createNewChildElement("KNOWNPLUGINS");
    XmlElement* legacy = nullptr;
    if (legacyLoadedFixture)
    {
        auto* active = properties.createNewChildElement("VALUE");
        active->setAttribute("name", "pluginListActive");
        legacy = active->createNewChildElement("KNOWNPLUGINS");
    }

    PluginInstances instances;
    for (int index = 0; index < count; ++index)
    {
        PluginInstanceRecord record;
        record.id = Uuid().toString();
        record.description = makeTestPluginDescription(index + 1);
        record.description.name = "Test Effect " + String(index + 1).paddedLeft('0', 4);
        record.description.manufacturerName = index % 2 ? "Factory A" : String::fromUTF8("Fábrica B");
        record.description.fileOrIdentifier = destination.getParentDirectory().getChildFile("Simulated")
            .getChildFile(String(index + 1) + ".vst3").getFullPathName();
        database->addChildElement((loadedFixture && index == 0 ? simulatedProcessor : record.description).createXml().release());
        if (loadedFixture)
        {
            record.customName = record.description.name;
            record.description = simulatedProcessor;
        }
        record.originalIdentity = knownPluginId(record.description);
        record.loading = loadedFixture ? "unloaded" : "missing";
        // A VST3 host state wraps the processor state. Let the real host
        // capture that wrapper after loading each independent instance.
        if (!loadedFixture)
            record.lastValidState = MemoryBlock(&index, sizeof(index)).toBase64Encoding();
        if (legacy)
        {
            auto description = simulatedProcessor;
            description.deprecatedUid += index;
            legacy->addChildElement(description.createXml().release());
            auto* id = properties.createNewChildElement("VALUE");
            id->setAttribute("name", PluginInstances::legacyKey("instance-id", description));
            id->setAttribute("val", record.id);
            auto* order = properties.createNewChildElement("VALUE");
            order->setAttribute("name", PluginInstances::legacyKey("order", description));
            order->setAttribute("val", index + 1);
        }
        instances.records.push_back(std::move(record));
    }
    if (!legacy)
    {
        auto* session = properties.createNewChildElement("VALUE");
        session->setAttribute("name", "pluginInstancesV1");
        session->addChildElement(instances.serialize(1).release());
    }
    return properties.writeTo(destination) ? 0 : 1;
}

bool writeLegacyFixture(const File& destination)
{
    auto original = makeTestPluginDescription();
    auto duplicate = original;
    ++duplicate.deprecatedUid;
    XmlElement properties("PROPERTIES");
    auto* known = properties.createNewChildElement("VALUE");
    known->setAttribute("name", "pluginList");
    known->createNewChildElement("KNOWNPLUGINS")->addChildElement(original.createXml().release());
    auto* active = properties.createNewChildElement("VALUE");
    active->setAttribute("name", "pluginListActive");
    auto* legacy = active->createNewChildElement("KNOWNPLUGINS");
    legacy->addChildElement(original.createXml().release());
    legacy->addChildElement(duplicate.createXml().release());
    const auto value = [&](const String& key, const String& text) {
        auto* item = properties.createNewChildElement("VALUE");
        item->setAttribute("name", key);
        item->setAttribute("val", text);
    };
    value(PluginInstances::legacyKey("instance-id", original), "11111111111111111111111111111111");
    value(PluginInstances::legacyKey("instance-id", duplicate), "22222222222222222222222222222222");
    value(PluginInstances::legacyKey("order", original), "2");
    value(PluginInstances::legacyKey("order", duplicate), "1");
    value(PluginInstances::legacyKey("state", original), MemoryBlock("one", 3).toBase64Encoding());
    value(PluginInstances::legacyKey("state", duplicate), MemoryBlock("two", 3).toBase64Encoding());
    return properties.writeTo(destination);
}

int markSessionFailed(const File& settingsFile)
{
    DiskSessionStorage storage(settingsFile);
    auto recovered = SessionStore::recover(storage);
    if (!recovered.document || recovered.document->instances.records.empty())
        return 2;
    auto& document = *recovered.document;
    ++document.revision;
    document.instances.records.front().error = "Simulated previous load failure";
    document.instances.records.front().loading = "failed";
    return SessionStore::commit(storage, SessionCodec::encode(document)).isEmpty() ? 0 : 3;
}

int verifyConfiguredManifest(const std::filesystem::path& operationDirectory,
                             std::ostream& out,
                             std::ostream& err)
{
    // This entry point deliberately uses the compiled production roots.
    // No EphemeralSigningKey, trust override, package preparation or installation.
    try
    {
        const auto operation = std::filesystem::absolute(operationDirectory);
        const auto body = update::readSmallFile(operation / L"update-manifest.json", 4 * 1024 * 1024);
        const auto signature = update::readSmallFile(operation / L"update-manifest.sig", 16384);
        update::verifySignedManifest(body, signature);
        out << "configured_manifest_validated\n";
        return 0;
    }
    catch (const update::Error& error)
    {
        err << error.code << '\n';
        return 1;
    }
    catch (const std::exception&)
    {
        err << "manifest_read_failed\n";
        return 1;
    }
}

int verifyPortablePackage(const std::filesystem::path& zipPath,
                          std::ostream& out,
                          std::ostream& err)
{
    try
    {
        TempDirectoryList temps;
        EphemeralSigningKey key;
        const auto operation = temps.create();
        const auto root = temps.create();
        const auto source = std::filesystem::absolute(zipPath);
        const auto package = operation / source.filename();
        std::filesystem::copy_file(source, package);
        FileInputStream input(File(package.c_str()));
        ZipFile zip(input);
        const auto read = [&](const char* name) {
            const auto index = zip.getIndexOfFileName(name);
            update::require(index >= 0, "package_invalid");
            auto stream = std::unique_ptr<InputStream>(zip.createStreamForEntry(index));
            update::require(bool(stream), "package_invalid");
            return parseBoundedJson(stream->readEntireStreamAsString());
        };
        const auto candidate = update::PayloadRef::parse(read("portable-layout.json")["initial"]);
        const auto version = read("release-info.json")["version"].toString();
        auto artifact = artifactForFile(package, update::Distribution::portable, ("v" + version).toWideCharPointer());
        DynamicObject::Ptr item = new DynamicObject;
        item->setProperty("name", String(artifact.name.c_str()));
        item->setProperty("size", static_cast<int64>(artifact.bytes));
        item->setProperty("digest", String(artifact.digest.c_str()));
        DynamicObject::Ptr manifest = new DynamicObject;
        manifest->setProperty("formatVersion", 1);
        manifest->setProperty("minimumLauncher", 1);
        manifest->setProperty("architecture", "x64");
        manifest->setProperty("version", version);
        manifest->setProperty("keyId", "ephemeral-test-only");
        manifest->setProperty("portableInventorySha256", candidate.inventoryHash);
        manifest->setProperty("artifacts", Array<var>{var(item.get())});
        const auto body = JSON::toString(var(manifest.get()), true).toStdString();
        File((operation / L"update-manifest.json").c_str()).replaceWithText(body);
        File((operation / L"update-manifest.sig").c_str()).replaceWithText(key.sign(body));
        const auto previous = writeLayoutFixture(root, "1.0.0");
        update::PortableStore store(root, key.trust());
        {
            update::PortableUpdate update(key.trust());
            update.prepare(package, artifact, root);
        }
        const auto prepared = root / L"versions" / candidate.id.toWideCharPointer();
        File((prepared / L"release-info.json").c_str()).replaceWithText("damaged release metadata");
        update::require(!store.valid(candidate), "test_damage_not_detected");
        {
            update::PortableUpdate update(key.trust());
            update.prepare(package, artifact, root);
            update.apply();
        }
        auto state = store.load();
        requireCondition(store.select(state).id == candidate.id, "Actual package was not activated");
        requireCondition(std::filesystem::is_regular_file(root / L"versions" / candidate.id.toWideCharPointer() / L"LightHostModernWorker.exe"),
                         "Worker missing after real package application");
        state.launching = true;
        store.save(state);
        state = store.load();
        requireCondition(store.select(state).id == previous.id, "Actual package interruption lost rollback");
        out << "PASS Actual portable ZIP prepares, repairs, activates and recovers using the production engine\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        err << "FAIL Actual portable ZIP prepares, repairs, activates and recovers using the production engine: "
            << error.what() << '\n';
        return 1;
    }
}

int runRealScan(const File& scannerExecutable,
                const File& modulesDirectory,
                const String& format,
                int expectedCount,
                std::ostream& out,
                std::ostream& err)
{
    try
    {
        const auto cache = modulesDirectory.getSiblingFile("ScannerMetadataCache-" + format);
        PluginScanController controller(scannerExecutable, 60000, cache);
        requireCondition(controller.begin(), "begin real scan");
        controller.enqueue(FileSearchPath(modulesDirectory.getFullPathName()), format, {}, true);
        waitScanIdle(controller, 300000);
        const auto status = controller.status();
        for (const auto& failure : status.failures)
            err << failure.path << ": " << failure.reason << '\n';
        requireCondition(status.failureCount == 0 && status.completed == expectedCount, "real module discovery failed");
        const auto plugins = controller.takeResults();
        requireCondition(static_cast<int>(plugins.size()) == expectedCount, "unexpected real plugin count");
        Array<PluginDescription> restored;
        std::set<String> identities;
        for (const auto& plugin : plugins)
        {
            requireCondition(plugin.pluginFormatName == format && plugin.numInputChannels == 2
                && plugin.numOutputChannels == 2, "real format and stereo channel metadata");
            requireCondition(identities.insert(plugin.createIdentifierString()).second, "distinct real plugin identities");
            const auto xml = XmlDocument::parse(plugin.createXml()->toString());
            PluginDescription copy;
            requireCondition(xml && copy.loadFromXml(*xml), "real description XML round trip");
            requireCondition(copy.createIdentifierString() == plugin.createIdentifierString(), "stable cached identity");
            restored.add(copy);
            out << plugin.name << " | " << plugin.manufacturerName << " | " << plugin.version
                << " | " << plugin.createIdentifierString() << '\n';
        }
        // A fresh controller still enumerates in isolation, but cached modules
        // must not be instantiated again.
        PluginScanController cached(scannerExecutable, 60000, cache);
        requireCondition(cached.begin(), "begin restored real cache");
        cached.enqueue(FileSearchPath(modulesDirectory.getFullPathName()), format, restored);
        waitScanIdle(cached);
        const auto cacheStatus = cached.status();
        requireCondition(cacheStatus.cached == expectedCount && cacheStatus.failureCount == 0 && cacheStatus.examined == 0
            && cached.takeResults().empty(), "real cache must survive serialized restart without worker launch");
        out << "PASS: " << expectedCount << ' ' << format << " real modules and restored cache\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        err << error.what() << '\n';
        return 1;
    }
}
}
