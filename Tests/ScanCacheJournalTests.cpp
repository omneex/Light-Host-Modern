#include "ScanCacheJournal.h"
#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>
#include <iostream>
#include <string>

using namespace juce;
using lightHostModern::scan::CacheJournal;

namespace
{
struct CacheTempFolder
{
    File folder;
    File file;
    File journal;

    CacheTempFolder()
        : folder(File::getSpecialLocation(File::tempDirectory).getChildFile("LightHostCacheTest-" + Uuid().toString())),
          file(folder.getChildFile("module.xml")),
          journal(file.withFileExtension("journal"))
    {
        REQUIRE(folder.createDirectory().wasOk());
    }

    ~CacheTempFolder()
    {
        folder.deleteRecursively();
    }
};

int runHostileXmlChild()
{
    const auto folder = File::getSpecialLocation(File::tempDirectory).getChildFile("LightHostCacheTest-" + Uuid().toString());
    const auto file = folder.getChildFile("module.xml");
    const auto journal = file.withFileExtension("journal");
    struct Cleanup
    {
        File folder;
        ~Cleanup() { folder.deleteRecursively(); }
    } cleanup{folder};

    auto check = [](bool condition, const char* reason) {
        if (!condition)
            throw std::runtime_error(reason);
    };

    try
    {
        check(folder.createDirectory().wasOk(), "create private fixture directory");
        const auto deep = String::repeatedString("<a>", 100000) + String::repeatedString("</a>", 100000);
        check(file.replaceWithText(deep), "Write hostile cache");
        check(!CacheJournal::load(file), "Deep cache reached recursive parser");
        check(file.loadFileAsString() == deep, "Rejected cache was changed");

        XmlElement baseline("SCAN");
        baseline.setAttribute("cacheVersion", lightHostModern::scan::metadataCacheVersion);
        baseline.setAttribute("complete", false);
        baseline.setAttribute("checkpointId", "test");
        check(baseline.writeTo(file), "Write journal baseline");
        {
            FileOutputStream output(journal);
            const auto bytes = deep.getNumBytesAsUTF8();
            check(output.writeInt(static_cast<int>(bytes)) && output.write(deep.toRawUTF8(), bytes), "Write hostile frame");
            const auto hash = SHA256(deep.toRawUTF8(), bytes).toHexString();
            check(output.write(hash.toRawUTF8(), 64), "Write valid hostile frame checksum");
            output.flush();
        }
        auto restored = CacheJournal::load(file);
        check(restored && restored->getNumChildElements() == 0, "Deep journal corrupted valid baseline");
        check(file.replaceWithText(String::repeatedString(" ", lightHostModern::scan::maximumResponseBytes + 1)), "Write oversized cache");
        check(!CacheJournal::load(file), "Oversized cache accepted");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::string(argv[1]) == "--child-mode=hostile-xml")
        return runHostileXmlChild();
    return Catch::Session().run(argc, argv);
}

TEST_CASE("Hostile XML cache and journal do not crash or hang child process", "[scanner][cache]")
{
    ChildProcess hostile;
    REQUIRE(hostile.start(StringArray{
        File::getSpecialLocation(File::currentExecutableFile).getFullPathName(),
        "--child-mode=hostile-xml"
    }));
    const auto finished = hostile.waitForProcessToFinish(10000);
    if (!finished)
        hostile.kill();
    REQUIRE(finished);
    REQUIRE(hostile.getExitCode() == 0);
}

TEST_CASE("Buffered file fingerprinting matches exact SHA-256 across boundary sizes", "[scanner][cache]")
{
    CacheTempFolder temp;
    for (const int length : {0, 63, 64, 65, 262143, 262144, 262145, 1048583})
    {
        MemoryBlock bytes(static_cast<size_t>(length));
        for (int index = 0; index < length; ++index)
            static_cast<unsigned char*>(bytes.getData())[index] = static_cast<unsigned char>(index * 37);
        const auto binary = temp.folder.getChildFile("buffer-boundary.dll");
        REQUIRE(binary.replaceWithData(bytes.getData(), bytes.getSize()));
        // JUCE replaces zero bytes by deleting the file. This case needs an
        // existing empty file to exercise the buffered hash boundary.
        REQUIRE(binary.create().wasOk());
        MemoryOutputStream expected;
        expected.writeString(".");
        expected.writeInt64(binary.getSize());
        expected.writeInt64(binary.getLastModificationTime().toMilliseconds());
        expected.writeString(SHA256(bytes).toHexString());
        REQUIRE(lightHostModern::scan::fingerprint(binary) == SHA256(expected.getData(), expected.getDataSize()).toHexString());
    }
}

TEST_CASE("Cache journal appends linearly, compacts, and recovers from torn or corrupt tails", "[scanner][cache]")
{
    CacheTempFolder temp;
    XmlElement baseline("SCAN");
    baseline.setAttribute("version", lightHostModern::scan::scannerProtocolVersion);
    baseline.setAttribute("mode", "probe");
    baseline.setAttribute("path", "fixture.vst3");
    baseline.setAttribute("fingerprint", "original");

    CacheJournal writer(temp.file);
    REQUIRE(writer.begin(baseline));
    const auto initialSize = temp.file.getSize();
    int64 oldRewriteBytes = 0;
    XmlElement oldSnapshot(baseline);
    for (int index = 0; index < 256; ++index)
    {
        XmlElement entry("ENTRY");
        const auto key = SHA256(String(index).toRawUTF8(), String(index).getNumBytesAsUTF8()).toHexString();
        entry.setAttribute("knownId", key);
        entry.setAttribute("verifiedMetadata", "verified");
        entry.createNewChildElement("PLUGIN")->setAttribute("name", "Fixture " + String(index));
        REQUIRE(writer.append(entry));
        oldSnapshot.addChildElement(new XmlElement(entry));
        oldRewriteBytes += static_cast<int64>(oldSnapshot.toString().getNumBytesAsUTF8());
    }
    REQUIRE(temp.file.getSize() == initialSize);
    REQUIRE(temp.journal.getSize() < oldRewriteBytes / 10);

    auto restored = CacheJournal::load(temp.file);
    REQUIRE(restored != nullptr);
    REQUIRE(restored->getNumChildElements() == 256);

    // Compaction closes the writer before exercising truncated records.
    restored->setAttribute("complete", false);
    REQUIRE(writer.compact(*restored));
    REQUIRE(!temp.journal.existsAsFile());

    XmlElement updated(*restored->getFirstChildElement());
    updated.setAttribute("revision", 2);
    {
        CacheJournal resumed(temp.file);
        REQUIRE(resumed.begin(*restored));
        REQUIRE(resumed.append(updated));
    }
    // Simulate interruption after the first bytes of a subsequent frame.
    REQUIRE(temp.journal.appendData("bad", 3));
    auto recovered = CacheJournal::load(temp.file);
    REQUIRE(recovered != nullptr);
    REQUIRE(recovered->getNumChildElements() == 256);
    REQUIRE(recovered->getFirstChildElement()->getIntAttribute("revision") == 2);

    MemoryBlock previousJournal;
    REQUIRE(temp.journal.loadFileAsData(previousJournal));
    auto corrupted = previousJournal;
    static_cast<char*>(corrupted.getData())[4] ^= 1;
    REQUIRE(temp.journal.replaceWithData(corrupted.getData(), corrupted.getSize()));
    auto withoutCorrupt = CacheJournal::load(temp.file);
    REQUIRE(withoutCorrupt != nullptr);
    REQUIRE(withoutCorrupt->getNumChildElements() == 256);
    REQUIRE(!withoutCorrupt->getFirstChildElement()->hasAttribute("revision"));

    recovered->setAttribute("complete", true);
    REQUIRE(writer.compact(*recovered));
    auto complete = CacheJournal::load(temp.file);
    REQUIRE(complete != nullptr);
    REQUIRE(complete->getBoolAttribute("complete"));
    REQUIRE(complete->getNumChildElements() == 256);
}

TEST_CASE("Stale journal from changed fingerprint is rejected and unwritable destinations fail", "[scanner][cache]")
{
    CacheTempFolder temp;
    XmlElement baseline("SCAN");
    baseline.setAttribute("version", lightHostModern::scan::scannerProtocolVersion);
    baseline.setAttribute("mode", "probe");
    baseline.setAttribute("path", "fixture.vst3");
    baseline.setAttribute("fingerprint", "original");

    MemoryBlock previousJournal;
    {
        CacheJournal writer(temp.file);
        REQUIRE(writer.begin(baseline));
        XmlElement entry("ENTRY");
        entry.setAttribute("knownId", SHA256("0", 1).toHexString());
        entry.setAttribute("verifiedMetadata", "verified");
        entry.createNewChildElement("PLUGIN")->setAttribute("name", "Fixture 0");
        REQUIRE(writer.append(entry));
        auto restored = CacheJournal::load(temp.file);
        REQUIRE(restored != nullptr);
        REQUIRE(restored->getNumChildElements() == 1);
        REQUIRE(temp.journal.loadFileAsData(previousJournal));
    }

    // A stale journal from an older module/fingerprint must not attach.
    baseline.setAttribute("fingerprint", "changed");
    {
        CacheJournal changed(temp.file);
        REQUIRE(changed.begin(baseline));
    }
    REQUIRE(temp.journal.appendData(previousJournal.getData(), previousJournal.getSize()));
    auto rejected = CacheJournal::load(temp.file);
    REQUIRE(rejected != nullptr);
    REQUIRE(rejected->getNumChildElements() == 0);
    CacheJournal finalizer(temp.file);
    REQUIRE(finalizer.compact(baseline));

    const auto blocked = temp.folder.getChildFile("blocked");
    REQUIRE(blocked.replaceWithText("file, not directory"));
    CacheJournal unavailable(blocked.getChildFile("module.xml"));
    REQUIRE(!unavailable.begin(baseline));
}
