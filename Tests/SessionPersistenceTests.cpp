#include "SessionStore.h"
#include "PluginStateCapture.h"
#include <Windows.h>
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <cstring>
#include <map>

using namespace juce;
using namespace lightHostModern;
using Slot = SessionStorage::Slot;

namespace
{
class MemoryStorage final : public SessionStorage
{
public:
    Read read(Slot slot) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto found = files.find(slot);
        return found == files.end() ? Read{} : Read{true, found->second, {}};
    }

    String writeFlushed(Slot slot, const std::string& bytes) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        ++writes;
        if (checkpoint())
            return "Simulated file creation failure";
        files[slot] = bytes.substr(0, bytes.size() / 2);
        if (checkpoint())
            return "Simulated disk full during write";
        files[slot] = bytes;
        if (checkpoint())
            return "Simulated flush failure";
        return {};
    }

    String replace(Slot source, Slot target) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (checkpoint())
            return "Simulated replacement failure";
        files[target] = files.at(source);
        files.erase(source);
        if (checkpoint())
            return "Simulated interruption after replacement";
        return {};
    }

    String preserve(Slot slot) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        archives.push_back(files.at(slot));
        return {};
    }

    void put(Slot slot, const std::string& bytes)
    {
        std::lock_guard<std::mutex> lock(mutex);
        files[slot] = bytes;
    }

    void failAt(int step)
    {
        std::lock_guard<std::mutex> lock(mutex);
        failureStep = step;
        steps = 0;
    }

    std::atomic<unsigned> writes{0};
    std::vector<std::string> archives;

private:
    bool checkpoint() { return ++steps >= failureStep && failureStep > 0; }
    int steps = 0, failureStep = -1;
    std::mutex mutex;
    std::map<Slot, std::string> files;
};

SessionDocument fixture(uint64 revision = 1)
{
    SessionDocument result;
    result.revision = revision;
    result.migrationId = "fixture";
    PluginInstanceRecord record;
    record.id = "11111111111111111111111111111111";
    record.description.name = "Missing effect";
    record.description.manufacturerName = "Factory";
    record.description.pluginFormatName = "VST3";
    record.description.fileOrIdentifier = "C:\\Missing\\Effect.vst3";
    record.description.uniqueId = 42;
    record.description.deprecatedUid = 100;
    record.originalIdentity = knownPluginId(record.description);
    record.loading = "missing";
    record.error = "Plugin is absent";
    record.lastValidState = MemoryBlock("first-state", 11).toBase64Encoding();
    result.instances.records.push_back(record);
    record.id = "22222222222222222222222222222222";
    record.bypassed = true;
    record.customName = String::fromUTF8("Voz 日本語");
    record.lastValidState = MemoryBlock("second-state", 12).toBase64Encoding();
    result.instances.records.push_back(record);
    return result;
}

void assertRecords(const SessionDocument& saved, const SessionDocument& expected)
{
    REQUIRE(saved.instances.records.size() == expected.instances.records.size());
    for (size_t i = 0; i < expected.instances.records.size(); ++i)
    {
        const auto& a = saved.instances.records[i];
        const auto& b = expected.instances.records[i];
        REQUIRE(a.id == b.id);
        REQUIRE(a.originalIdentity == b.originalIdentity);
        REQUIRE(a.lastValidState == b.lastValidState);
        REQUIRE(a.bypassed == b.bypassed);
        REQUIRE(a.customName == b.customName);
    }
}
}

TEST_CASE("Versioned envelope retains duplicates, Unicode names and unavailable plugins", "[session]")
{
    const auto original = fixture();
    const auto encoded = SessionCodec::encode(original);
    String error;
    auto restored = SessionCodec::decode(encoded.bytes, error);
    INFO(error.toStdString());
    REQUIRE(restored.has_value());
    assertRecords(*restored, original);

    auto changed = original;
    changed.revision = 100;
    REQUIRE(SessionCodec::encode(changed).digest == encoded.digest);

    auto corrupt = JSON::parse(String(encoded.bytes));
    corrupt.getDynamicObject()->setProperty("sessionXml", "<bad/>");
    REQUIRE(!SessionCodec::decode(JSON::toString(corrupt).toStdString(), error).has_value());

    corrupt = JSON::parse(String(encoded.bytes));
    corrupt.getDynamicObject()->setProperty("formatVersion", 999);
    REQUIRE(!SessionCodec::decode(JSON::toString(corrupt).toStdString(), error).has_value());
}

TEST_CASE("Empty requires explicit intent and bad existing files stay read-only", "[session]")
{
    auto empty = fixture();
    empty.instances.records.clear();
    REQUIRE_THROWS(SessionCodec::encode(empty));

    empty.intentionalEmpty = true;
    String error;
    REQUIRE(SessionCodec::decode(SessionCodec::encode(empty).bytes, error).has_value());

    auto disk = std::make_shared<MemoryStorage>();
    disk->put(Slot::primary, "corrupt original");
    const auto recovered = SessionStore::recover(*disk);
    REQUIRE(recovered.found);
    REQUIRE(!recovered.document.has_value());

    SessionStore store(disk, recovered, std::chrono::milliseconds(0));
    store.submit(empty.instances, true, "should-not-write");
    REQUIRE(!store.flush(std::chrono::seconds(1)));
    REQUIRE(disk->read(Slot::primary).bytes == "corrupt original");
}

TEST_CASE("Every write, flush and replacement interruption recovers a complete revision", "[session]")
{
    const auto original = fixture();
    auto next = fixture(2);
    std::swap(next.instances.records[0], next.instances.records[1]);
    next.instances.records[1].customName = "Changed";
    for (int step = 1; step <= 10; ++step)
    {
        INFO("fault injection step " << step);
        MemoryStorage disk;
        disk.put(Slot::primary, SessionCodec::encode(original).bytes);
        disk.failAt(step);
        REQUIRE(SessionStore::commit(disk, SessionCodec::encode(next)).isNotEmpty());
        const auto recovered = SessionStore::recover(disk);
        REQUIRE(recovered.document.has_value());
        assertRecords(*recovered.document, recovered.document->revision == 2 ? next : original);
        disk.failAt(-1);
        REQUIRE(SessionStore::commit(disk, SessionCodec::encode(next)).isEmpty());
        const auto repaired = SessionStore::recover(disk);
        REQUIRE(repaired.document.has_value());
        assertRecords(*repaired.document, next);
    }
}

TEST_CASE("Completed first-save pending file survives a second interrupted save", "[session]")
{
    auto first = fixture();
    auto next = fixture(2);
    MemoryStorage disk;
    disk.put(Slot::pending, SessionCodec::encode(first).bytes);
    disk.failAt(7); // backup is durable; the new pending file is incomplete.
    REQUIRE(SessionStore::commit(disk, SessionCodec::encode(next)).isNotEmpty());
    const auto recovered = SessionStore::recover(disk);
    REQUIRE(recovered.document.has_value());
    assertRecords(*recovered.document, first);
}

TEST_CASE("Disk-full keeps revision pending and retries a failed first save", "[session]")
{
    auto disk = std::make_shared<MemoryStorage>();
    disk->failAt(2);
    SessionStore store(disk, {}, std::chrono::milliseconds(0));
    auto source = fixture();
    store.submit(source.instances, false, source.migrationId);
    REQUIRE(!store.flush(std::chrono::seconds(2)));
    REQUIRE(store.status().pending);
    REQUIRE(store.status().savedRevision == 0);
    REQUIRE(store.status().error.isNotEmpty());

    disk->failAt(-1);
    REQUIRE(store.flush(std::chrono::seconds(2)));
    REQUIRE(!store.status().pending);
    REQUIRE(store.status().error.isEmpty());
    const auto recovered = SessionStore::recover(*disk);
    REQUIRE(recovered.document.has_value());
    assertRecords(*recovered.document, source);
}

TEST_CASE("One-second debounce, immutable submission and content deduplication", "[session]")
{
    auto disk = std::make_shared<MemoryStorage>();
    std::atomic<int64_t> now{0};
    SessionStore store(disk, {}, std::chrono::seconds(1), [&] {
        return SessionStore::Clock::time_point(std::chrono::milliseconds(now.load()));
    });
    auto source = fixture();
    store.submit(source.instances, false, source.migrationId);
    now = 999;
    store.clockChanged();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE(disk->writes == 0);

    source.instances.records[0].customName = "Latest";
    store.submit(source.instances, false, source.migrationId);
    source.instances.records[0].customName = "Unsubmitted change";
    now = 1998;
    store.clockChanged();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE(disk->writes == 0);

    now = 1999;
    store.clockChanged();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (store.status().savedRevision < 2 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    REQUIRE(store.status().savedRevision == 2);

    auto recovered = SessionStore::recover(*disk);
    REQUIRE(recovered.document.has_value());
    REQUIRE(recovered.document->instances.records[0].customName == "Latest");
    const auto writes = disk->writes.load();
    store.submit(recovered.document->instances, false, recovered.document->migrationId);
    REQUIRE(store.flush(std::chrono::seconds(2)));
    REQUIRE(disk->writes == writes);
}

TEST_CASE("Bad primary is archived and latest valid backup is recovered", "[session]")
{
    MemoryStorage disk;
    const auto source = fixture();
    disk.put(Slot::primary, "original invalid bytes");
    disk.put(Slot::backup, SessionCodec::encode(source).bytes);
    const auto recovered = SessionStore::recover(disk);
    REQUIRE(recovered.source == Slot::backup);
    REQUIRE(recovered.warning.isNotEmpty());
    REQUIRE(SessionStore::commit(disk, SessionCodec::encode(source)).isEmpty());
    REQUIRE(disk.archives.size() == 1);
    REQUIRE(disk.archives[0] == "original invalid bytes");
    const auto repaired = SessionStore::recover(disk);
    REQUIRE(repaired.document.has_value());
    assertRecords(*repaired.document, source);
}

TEST_CASE("Legacy copy activation and repeated migration are idempotent", "[session]")
{
    MemoryStorage disk;
    disk.put(Slot::preferences, "exact original bytes");
    disk.failAt(2);
    String migration;
    REQUIRE(SessionStore::backupLegacy(disk, migration).isNotEmpty());
    REQUIRE(!disk.read(Slot::legacyBackup).exists);

    disk.failAt(-1);
    REQUIRE(SessionStore::backupLegacy(disk, migration).isEmpty());
    disk.put(Slot::preferences, "later unrelated preferences");
    String again;
    REQUIRE(SessionStore::backupLegacy(disk, again).isEmpty());
    REQUIRE(again == migration);
    REQUIRE(disk.read(Slot::legacyBackup).bytes == "exact original bytes");

    const auto source = fixture();
    XmlElement legacy("KNOWNPLUGINS");
    auto first = source.instances.records[0].description;
    auto second = first;
    second.deprecatedUid += 1;
    legacy.addChildElement(first.createXml().release());
    legacy.addChildElement(second.createXml().release());
    PropertySet propertiesA, propertiesB;
    for (auto* properties : {&propertiesA, &propertiesB})
    {
        properties->setValue(PluginInstances::legacyKey("state", first), source.instances.records[0].lastValidState);
        properties->setValue(PluginInstances::legacyKey("state", second), source.instances.records[1].lastValidState);
    }
    PluginInstances a, b;
    a.migrate(legacy, propertiesA, {first}, migration);
    b.migrate(legacy, propertiesB, {first}, migration);
    REQUIRE(a.records.size() == 2);
    REQUIRE(a.records[0].id == b.records[0].id);
    REQUIRE(a.records[1].id == b.records[1].id);
    REQUIRE(a.records[0].id != a.records[1].id);
    REQUIRE(a.records[0].lastValidState != a.records[1].lastValidState);
}

TEST_CASE("Failed plugin capture retains the previous state", "[session]")
{
    auto record = fixture().instances.records[0];
    const auto saved = record.lastValidState;
    REQUIRE(!capturePluginState(record, [](MemoryBlock& bytes) {
        bytes.append("partial", 7);
        throw std::runtime_error("plugin failure");
    }));
    REQUIRE(record.lastValidState == saved);
    REQUIRE(capturePluginState(record, [](MemoryBlock& bytes) { bytes.append("valid", 5); }));
    REQUIRE(record.lastValidState != saved);
}

TEST_CASE("Saved state never reaches a different loaded class or module", "[session]")
{
    const auto original = fixture().instances.records[0];
    for (int mismatch = 0; mismatch < 4; ++mismatch)
    {
        auto record = original;
        auto actual = record.description;
        if (mismatch == 0)
            ++actual.uniqueId;
        if (mismatch == 1)
            actual.pluginFormatName = "VST";
        if (mismatch == 2)
            actual.fileOrIdentifier = "C:\\Other\\Effect.vst3";
        if (mismatch == 3)
            record.description.uniqueId = record.description.deprecatedUid = actual.uniqueId = actual.deprecatedUid = 0;
        bool called = false, rejected = false;
        try
        {
            restorePluginState(record, actual, [&](const void*, int) { called = true; });
        }
        catch (const std::exception& error)
        {
            rejected = String(error.what()) == "plugin_identity_mismatch";
        }
        REQUIRE(rejected);
        REQUIRE(!called);
        REQUIRE(record.lastValidState == original.lastValidState);
        REQUIRE(record.id == original.id);
    }
}

TEST_CASE("Exact legacy class IDs and VST3 bundle association preserve restoration", "[session]")
{
    auto record = fixture().instances.records[0];
    record.description.uniqueId = 0;
    record.description.deprecatedUid = 42;
    auto actual = record.description;
    actual.uniqueId = 42;
    actual.fileOrIdentifier = "C:\\Missing\\Effect.vst3\\Contents\\x86_64-win\\Effect.vst3";
    actual.name = "Updated display name";
    actual.version = "new version";

    int calls = 0;
    restorePluginState(record, actual, [&](const void* data, int size) {
        REQUIRE(size == 11);
        REQUIRE(std::memcmp(data, "first-state", 11) == 0);
        ++calls;
    });
    REQUIRE(calls == 1);
    REQUIRE(record.description.uniqueId == 0);

    bool rejected = false;
    record.description.deprecatedUid = 43;
    try
    {
        restorePluginState(record, actual, [&](const void*, int) { ++calls; });
    }
    catch (const std::exception&)
    {
        rejected = true;
    }
    REQUIRE(rejected);
    REQUIRE(calls == 1);
}

TEST_CASE("Restoration failures retain the last valid bytes for recovery", "[session]")
{
    auto record = fixture().instances.records[0];
    const auto original = record.lastValidState;
    bool failed = false;
    try
    {
        restorePluginState(record, record.description, [](const void*, int) {
            throw std::runtime_error("plugin error");
        });
    }
    catch (const std::exception& error)
    {
        failed = String(error.what()) == "plugin_state_restore_failed";
    }
    REQUIRE(failed);
    REQUIRE(record.lastValidState == original);
    REQUIRE(record.recoveryState == original);
    REQUIRE(!record.stateCaptureAllowed);
}

TEST_CASE("Real NTFS flushed replacement, backup and locked-primary recovery", "[session]")
{
    const auto directory = File::getSpecialLocation(File::tempDirectory).getChildFile("session-test-" + Uuid().toString());
    REQUIRE(directory.createDirectory().wasOk());
    struct Cleanup
    {
        File directory;
        ~Cleanup() { directory.deleteRecursively(); }
    } cleanup{directory};

    DiskSessionStorage disk(directory.getChildFile(String::fromUTF8("Sessão.settings")));
    auto source = fixture();
    REQUIRE(SessionStore::commit(disk, SessionCodec::encode(source)).isEmpty());

    source.revision = 2;
    source.instances.records[1].customName = "Disk revision 2";
    REQUIRE(SessionStore::commit(disk, SessionCodec::encode(source)).isEmpty());

    String error;
    const auto backupDoc = SessionCodec::decode(disk.read(Slot::backup).bytes, error);
    REQUIRE(backupDoc.has_value());
    REQUIRE(backupDoc->revision == 1);

    const auto handle = CreateFileW(disk.file(Slot::primary).getFullPathName().toWideCharPointer(),
                                    GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(handle != INVALID_HANDLE_VALUE);
    source.revision = 3;
    source.instances.records[0].customName = "Pending revision 3";
    const auto failure = SessionStore::commit(disk, SessionCodec::encode(source));
    CloseHandle(handle);
    REQUIRE(failure.isNotEmpty());

    const auto recovered = SessionStore::recover(disk);
    REQUIRE(recovered.document.has_value());
    REQUIRE(recovered.document->revision == 3);
    REQUIRE(SessionStore::commit(disk, SessionCodec::encode(source)).isEmpty());
    const auto finalDoc = SessionStore::recover(disk);
    REQUIRE(finalDoc.document.has_value());
    assertRecords(*finalDoc.document, source);
}
