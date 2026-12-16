#include "PreferenceMigration.h"
#include "BoundedProperties.h"
#include "SettingsReset.h"
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <vector>
#include <winioctl.h>

namespace
{
bool createJunction(const juce::File& link, const juce::File& target)
{
    if (link.createDirectory().failed()) return false;
    const std::wstring substitute = L"\\??\\" + std::wstring(target.getFullPathName().toWideCharPointer());
    const std::wstring print(target.getFullPathName().toWideCharPointer());
    struct Header { DWORD tag; WORD length, reserved, substituteOffset, substituteLength, printOffset, printLength; };
    const auto payload = (substitute.size() + print.size() + 2) * sizeof(wchar_t);
    std::vector<unsigned char> bytes(sizeof(Header) + payload, 0);
    auto& h = *reinterpret_cast<Header*>(bytes.data());
    h.tag = IO_REPARSE_TAG_MOUNT_POINT;
    h.length = static_cast<WORD>(payload + 8);
    h.substituteLength = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
    h.printOffset = h.substituteLength + sizeof(wchar_t);
    h.printLength = static_cast<WORD>(print.size() * sizeof(wchar_t));
    std::memcpy(bytes.data() + sizeof(Header), substitute.c_str(), (substitute.size() + 1) * sizeof(wchar_t));
    std::memcpy(bytes.data() + sizeof(Header) + h.printOffset, print.c_str(), (print.size() + 1) * sizeof(wchar_t));
    const auto handle = CreateFileW(link.getFullPathName().toWideCharPointer(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    DWORD returned = 0;
    const bool ok = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, bytes.data(), static_cast<DWORD>(bytes.size()),
        nullptr, 0, &returned, nullptr) != FALSE;
    CloseHandle(handle);
    return ok;
}

struct ScopedTempRoot
{
    juce::File root;
    ScopedTempRoot()
        : root(juce::File::getSpecialLocation(juce::File::tempDirectory)
              .getChildFile("lhm-migration-test-" + juce::Uuid().toString()))
    {
        REQUIRE(root.createDirectory().wasOk());
    }
    ~ScopedTempRoot() { root.deleteRecursively(); }
};

struct ScopedHandle
{
    HANDLE handle = INVALID_HANDLE_VALUE;
    explicit ScopedHandle(HANDLE h) : handle(h) {}
    ~ScopedHandle() { close(); }
    void close()
    {
        if (handle != INVALID_HANDLE_VALUE)
        {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }
    bool isValid() const { return handle != INVALID_HANDLE_VALUE; }
};

struct ScopedJunction
{
    juce::File link;
    bool active = false;
    explicit ScopedJunction(juce::File linkIn, const juce::File& target)
        : link(std::move(linkIn)), active(createJunction(link, target))
    {
    }
    ~ScopedJunction() { remove(); }
    bool remove()
    {
        if (!active) return true;
        active = false;
        return RemoveDirectoryW(link.getFullPathName().toWideCharPointer()) != FALSE;
    }
};
}

TEST_CASE("Preference migration copies sidecars, respects canonical precedence, resumes interrupted publication, and does not repeat after reset",
    "[preference-migration][unit]")
{
    using namespace juce;
    ScopedTempRoot temp;
    const auto old = temp.root.getChildFile("old/Light Host Modern.settings");
    const auto current = temp.root.getChildFile("new/LightHostModern.settings");
    REQUIRE(old.getParentDirectory().createDirectory().wasOk());
    REQUIRE(current.getParentDirectory().createDirectory().wasOk());
    REQUIRE(old.replaceWithText("preferences-byte-for-byte"));
    for (const auto* suffix : {".session.json", ".session.json.bak", ".session.json.pending",
             ".session.json.backup-pending", ".session.json.damaged-123", ".pre-session.bak"})
    {
        REQUIRE(old.getSiblingFile(old.getFileName() + suffix).replaceWithText(String("session ") + suffix));
    }

    REQUIRE(lightHostModern::migratePreferences(old, current).wasOk());
    REQUIRE(current.loadFileAsString() == old.loadFileAsString());
    REQUIRE(current.getSiblingFile(current.getFileName() + ".session.json.pending").loadFileAsString()
        == "session .session.json.pending");
    REQUIRE(old.existsAsFile());

    REQUIRE(current.replaceWithText("newer-canonical-even-if-invalid"));
    REQUIRE(lightHostModern::migratePreferences(old, current).wasOk());
    REQUIRE(current.loadFileAsString() == "newer-canonical-even-if-invalid");

    // Simulate interruption after the durable manifest, before all files publish.
    const auto stage = current.getSiblingFile(current.getFileName() + ".identity-migration");
    REQUIRE(stage.getChildFile("completed.json").moveFileTo(stage.getChildFile("manifest.json")));
    REQUIRE(lightHostModern::migratePreferences(old, current).failed());
    REQUIRE(current.loadFileAsString() == "newer-canonical-even-if-invalid");
    REQUIRE(stage.getChildFile("manifest.json").existsAsFile());

    REQUIRE(current.replaceWithText(old.loadFileAsString()));
    const auto recovery = current.getSiblingFile(current.getFileName() + ".session.json.bak");
    REQUIRE(recovery.deleteFile());
    REQUIRE(recovery.getSiblingFile(recovery.getFileName() + ".copy-pending").replaceWithText("interrupted partial copy"));
    const auto legacyRecovery = old.getSiblingFile(old.getFileName() + ".session.json.bak");
    REQUIRE(legacyRecovery.replaceWithText("legacy changed after manifest commit"));
    REQUIRE(lightHostModern::migratePreferences(old, current).wasOk());
    REQUIRE(recovery.loadFileAsString() == "session .session.json.bak");
    REQUIRE(legacyRecovery.loadFileAsString() == "legacy changed after manifest commit");

    for (const auto& file : current.getParentDirectory().findChildFiles(File::findFiles, false, current.getFileName() + "*"))
        REQUIRE(file.deleteFile());
    REQUIRE(lightHostModern::migratePreferences(old, current).wasOk());
    REQUIRE_FALSE(current.existsAsFile());
}

TEST_CASE("Preference migration handles pre-manifest interruption, provisional canonical precedence, concurrent legacy writers, and clean retry",
    "[preference-migration][unit]")
{
    using namespace juce;
    ScopedTempRoot temp;
    const auto legacy = temp.root.getChildFile("provisional/old/Light Host Modern.settings");
    const auto canonical = temp.root.getChildFile("provisional/new/LightHostModern.settings");
    const auto provisional = canonical.getSiblingFile(canonical.getFileName() + ".identity-migration");
    REQUIRE(legacy.getParentDirectory().createDirectory().wasOk());
    REQUIRE(provisional.createDirectory().wasOk());

    const auto legacyBackup = legacy.getSiblingFile(legacy.getFileName() + ".session.json.bak");
    const auto canonicalBackup = canonical.getSiblingFile(canonical.getFileName() + ".session.json.bak");
    const auto manifestPending = provisional.getChildFile("manifest.pending");
    REQUIRE(legacy.replaceWithText("first preferences"));
    REQUIRE(legacyBackup.replaceWithText("first sidecar"));
    REQUIRE(manifestPending.replaceWithText("interrupted manifest"));

    ScopedHandle blocked(CreateFileW(manifestPending.getFullPathName().toWideCharPointer(), GENERIC_READ,
        0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    REQUIRE(blocked.isValid());
    const auto interrupted = lightHostModern::migratePreferences(legacy, canonical);
    blocked.close();
    REQUIRE(interrupted.failed());
    REQUIRE_FALSE(provisional.getChildFile("manifest.json").existsAsFile());
    REQUIRE_FALSE(canonical.existsAsFile());
    REQUIRE_FALSE(canonicalBackup.existsAsFile());

    const auto frozenPreferences = provisional.getChildFile(canonical.getFileName());
    const auto frozenBackup = provisional.getChildFile(canonicalBackup.getFileName());
    REQUIRE(frozenPreferences.loadFileAsString() == "first preferences");
    REQUIRE(frozenBackup.loadFileAsString() == "first sidecar");

    REQUIRE(canonicalBackup.replaceWithText("canonical recovery takes precedence"));
    REQUIRE(lightHostModern::migratePreferences(legacy, canonical).wasOk());
    REQUIRE(canonicalBackup.loadFileAsString() == "canonical recovery takes precedence");
    REQUIRE_FALSE(canonical.existsAsFile());
    REQUIRE_FALSE(provisional.getChildFile("manifest.json").existsAsFile());
    REQUIRE(canonicalBackup.deleteFile());

    REQUIRE(legacy.replaceWithText("newer preferences"));
    REQUIRE(legacyBackup.replaceWithText("newer sidecar"));
    REQUIRE(frozenPreferences.getSiblingFile(frozenPreferences.getFileName() + ".copy-pending")
        .replaceWithText("interrupted refresh"));

    ScopedHandle writer(CreateFileW(legacyBackup.getFullPathName().toWideCharPointer(), GENERIC_WRITE,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    REQUIRE(writer.isValid());
    const auto busy = lightHostModern::migratePreferences(legacy, canonical);
    writer.close();
    REQUIRE(busy.failed());
    REQUIRE_FALSE(canonical.existsAsFile());
    REQUIRE_FALSE(canonicalBackup.existsAsFile());
    REQUIRE(frozenPreferences.loadFileAsString() == "first preferences");
    REQUIRE(frozenBackup.loadFileAsString() == "first sidecar");

    const auto retry = lightHostModern::migratePreferences(legacy, canonical);
    INFO(retry.getErrorMessage());
    REQUIRE(retry.wasOk());
    REQUIRE(canonical.loadFileAsString() == "newer preferences");
    REQUIRE(canonicalBackup.loadFileAsString() == "newer sidecar");
    REQUIRE(legacy.loadFileAsString() == "newer preferences");
    REQUIRE(legacyBackup.loadFileAsString() == "newer sidecar");
    REQUIRE(frozenPreferences.loadFileAsString() == "newer preferences");
    REQUIRE(frozenBackup.loadFileAsString() == "newer sidecar");
    REQUIRE(provisional.getChildFile("completed.json").existsAsFile());
}

TEST_CASE("Bounded preferences reject deep XML, avoid TOCTOU rereads, round-trip escaped values, and enforce size limits",
    "[preference-migration][unit]")
{
    using namespace juce;
    ScopedTempRoot temp;
    const auto file = temp.root.getChildFile("bounded.settings");
    const auto deep = String::repeatedString("<a>", 100000) + String::repeatedString("</a>", 100000);
    PropertiesFile::Options options;
    options.millisecondsBeforeSaving = -1;
    lightHostModern::useBoundedPreferences(options);
    REQUIRE(file.replaceWithText("<PROPERTIES><VALUE name=\"safe\" val=\"original\"/></PROPERTIES>"));

    // Replace the file immediately after its validated tree is captured.
    // PropertiesFile must consume that tree without reopening the path.
    options.xmlFileReader = [&](const File& path) {
        auto value = lightHostModern::parseBoundedXml(path);
        REQUIRE(path.replaceWithText(deep));
        return value;
    };
    {
        PropertiesFile prefs(file, options);
        REQUIRE(prefs.isValidFile());
        REQUIRE(prefs.getValue("safe") == "original");
    }

    lightHostModern::useBoundedPreferences(options);
    {
        PropertiesFile prefs(file, options);
        REQUIRE_FALSE(prefs.isValidFile());
    }
    REQUIRE(file.loadFileAsString() == deep);

    REQUIRE(file.replaceWithText("<PROPERTIES/>"));
    {
        PropertiesFile prefs(file, options);
        prefs.setValue("escapedXml", deep);
        REQUIRE(prefs.save());
    }
    {
        PropertiesFile prefs(file, options);
        REQUIRE(prefs.isValidFile());
        REQUIRE(prefs.getValue("escapedXml") == deep);
    }

    String bounded;
    REQUIRE_FALSE(lightHostModern::readBoundedText(file, bounded, 1024));
}

TEST_CASE("Settings reset keeps retry markers on failure, preserves user exports, suppresses old migration, and rejects junctions",
    "[preference-migration][unit]")
{
    using namespace juce;
    namespace reset = lightHostModern::settingsReset;
    ScopedTempRoot temp;

    const auto old = temp.root.getChildFile("old/Light Host Modern.settings");
    REQUIRE(old.getParentDirectory().createDirectory().wasOk());
    REQUIRE(old.replaceWithText("preferences-byte-for-byte"));

    const auto preferences = temp.root.getChildFile("reset/LightHostModern.settings");
    REQUIRE(preferences.getParentDirectory().createDirectory().wasOk());
    const reset::Paths paths{
        std::filesystem::path(preferences.getFullPathName().toWideCharPointer()),
        std::filesystem::path(temp.root.getChildFile("reset/ui-settings.ini").getFullPathName().toWideCharPointer()),
        std::filesystem::path(temp.root.getChildFile("reset/Logs/Captures").getFullPathName().toWideCharPointer())};
    REQUIRE(preferences.replaceWithText("old preferences"));
    for (const auto* suffix : {".profiles.xml", ".profiles.xml.bak", ".session.json.bak", ".session.json.pending"})
        REQUIRE(preferences.getSiblingFile(preferences.getFileName() + suffix).replaceWithText("old profile or recovery"));
    const auto recovery = temp.root.getChildFile("reset/chain-edit-recovery-0123456789abcdef0123456789abcdef.json");
    REQUIRE(recovery.replaceWithText("old graph"));
    const auto exported = temp.root.getChildFile("reset/My exported profile.xml");
    REQUIRE(exported.replaceWithText("keep export"));
    const auto capture = temp.root.getChildFile("reset/Logs/Captures/session/export.txt");
    REQUIRE(capture.getParentDirectory().createDirectory().wasOk());
    REQUIRE(capture.replaceWithText("keep capture"));

    reset::request(paths);
    const auto backup = preferences.getSiblingFile(preferences.getFileName() + ".profiles.xml.bak");
    {
        ScopedHandle blocked(CreateFileW(backup.getFullPathName().toWideCharPointer(), GENERIC_READ,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        REQUIRE(blocked.isValid());
        REQUIRE_THROWS(reset::perform(paths));
        REQUIRE(std::filesystem::exists(reset::marker(paths)));
    }

    reset::perform(paths);
    REQUIRE_FALSE(backup.existsAsFile());
    REQUIRE_FALSE(recovery.existsAsFile());
    REQUIRE_FALSE(std::filesystem::exists(reset::marker(paths)));
    REQUIRE(exported.loadFileAsString() == "keep export");
    REQUIRE(capture.loadFileAsString() == "keep capture");
    auto parsed = lightHostModern::parseBoundedXml(preferences);
    REQUIRE(parsed != nullptr);
    REQUIRE(parsed->hasTagName("PROPERTIES"));

    const auto migration = preferences.getSiblingFile(preferences.getFileName() + ".identity-migration");
    REQUIRE(migration.createDirectory().wasOk());
    REQUIRE(migration.getChildFile("manifest.json").replaceWithText("corrupt pending migration"));
    REQUIRE(lightHostModern::migratePreferences(old, preferences).wasOk());

    reset::request(paths);
    reset::perform(paths);
    REQUIRE(exported.existsAsFile());

    const auto linked = temp.root.getChildFile("reset-linked");
    ScopedJunction junction(linked, preferences.getParentDirectory());
    REQUIRE(junction.active);
    auto unsafe = paths;
    unsafe.preferences = std::filesystem::path(linked.getChildFile(preferences.getFileName()).getFullPathName().toWideCharPointer());
    REQUIRE_THROWS(reset::request(unsafe));
    REQUIRE(junction.remove());
    REQUIRE(exported.existsAsFile());
}
