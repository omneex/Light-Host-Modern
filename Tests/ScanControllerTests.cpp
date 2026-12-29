#include "PluginScanController.h"
#include "ScanProcess.h"
#include "ScannerProtocol.h"
#include "PluginInstances.h"
#include "PluginIdentity.h"
#include "ScanArchitecture.h"
#include <catch2/catch_test_macros.hpp>
#include <array>
#include <set>
#include <winioctl.h>
#include <aclapi.h>

using namespace juce;

namespace
{
File scanWorkerFixtureExecutable()
{
    wchar_t value[32768]{};
    const auto length = GetEnvironmentVariableW(L"LIGHTHOST_SCAN_WORKER_FIXTURE", value, 32768);
    if (length > 0 && length < 32768)
        return File(String(value));
    return File::getSpecialLocation(File::currentExecutableFile).getSiblingFile("LightHostModernScanWorkerFixture.exe");
}

void waitIdle(PluginScanController& controller, unsigned timeoutMs = 10000)
{
    const auto deadline = GetTickCount64() + timeoutMs;
    while (controller.status().active && GetTickCount64() < deadline)
        Sleep(10);
    REQUIRE(!controller.status().active);
}

bool createTestJunction(const File& link, const File& target)
{
    if (!link.isAChildOf(target) || link.createDirectory().failed())
        return false;
    const std::wstring substitute = L"\\??\\" + std::wstring(target.getFullPathName().toWideCharPointer());
    const std::wstring print(target.getFullPathName().toWideCharPointer());
    struct Header
    {
        DWORD tag;
        WORD length, reserved, substituteOffset, substituteLength, printOffset, printLength;
    };
    const auto payloadBytes = (substitute.size() + print.size() + 2) * sizeof(wchar_t);
    std::vector<uint8_t> data(sizeof(Header) + payloadBytes, 0);
    auto& header = *reinterpret_cast<Header*>(data.data());
    header.tag = IO_REPARSE_TAG_MOUNT_POINT;
    header.length = static_cast<WORD>(payloadBytes + 8);
    header.substituteLength = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
    header.printOffset = static_cast<WORD>(header.substituteLength + sizeof(wchar_t));
    header.printLength = static_cast<WORD>(print.size() * sizeof(wchar_t));
    std::memcpy(data.data() + sizeof(Header), substitute.c_str(), (substitute.size() + 1) * sizeof(wchar_t));
    std::memcpy(data.data() + sizeof(Header) + header.printOffset, print.c_str(), (print.size() + 1) * sizeof(wchar_t));
    lightHostModern::ipc::Handle directory(CreateFileW(link.getFullPathName().toWideCharPointer(), GENERIC_WRITE, 0, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    DWORD returned = 0;
    return directory && DeviceIoControl(directory.get(), FSCTL_SET_REPARSE_POINT, data.data(), static_cast<DWORD>(data.size()), nullptr, 0, &returned, nullptr);
}

struct ScanTestRoot
{
    File root;
    File cacheDirectory;

    ScanTestRoot()
        : root(File::getSpecialLocation(File::tempDirectory).getChildFile("LightHostModernScanTest-" + Uuid().toString())),
          cacheDirectory(root.getChildFile("Cache"))
    {
        REQUIRE(root.createDirectory().wasOk());
        REQUIRE(cacheDirectory.createDirectory().wasOk());
    }

    ~ScanTestRoot()
    {
        root.deleteRecursively();
    }
};
}

TEST_CASE("PE architecture detection rejects x86 binaries regardless of path", "[scanner][controller]")
{
    ScanTestRoot temp;
    const auto pe = temp.root.getChildFile("architecture-fixture.dll");
    MemoryOutputStream image;
    image.writeShort(IMAGE_DOS_SIGNATURE);
    image.writeRepeatedByte(0, 0x3c - 2);
    image.writeInt(0x40);
    image.writeInt(IMAGE_NT_SIGNATURE);
    image.writeShort(IMAGE_FILE_MACHINE_I386);
    REQUIRE(pe.replaceWithData(image.getData(), image.getDataSize()));
    REQUIRE(lightHostModern::scan::architectureError(pe) == "incompatible_architecture");
}

TEST_CASE("VST3 class identity checks bundle binary and 128-bit class ID", "[scanner][controller]")
{
    ScanTestRoot temp;
    PluginDescription declared, actual;
    declared.pluginFormatName = actual.pluginFormatName = "VST3";
    declared.uniqueId = actual.uniqueId = 17;
    declared.fileOrIdentifier = temp.root.getChildFile("identity.vst3").getFullPathName();
    actual.fileOrIdentifier = File(declared.fileOrIdentifier).getChildFile("Contents/x86_64-win/identity.vst3").getFullPathName();
    declared.vst3ClassId = actual.vst3ClassId = "0123456789abcdef0123456789abcdef";
    REQUIRE(lightHostModern::samePluginClass(declared, actual));

    actual.vst3ClassId = "0123456789abcdef0123456789abcdee";
    REQUIRE(!lightHostModern::samePluginClass(declared, actual));

    actual.vst3ClassId = declared.vst3ClassId;
    actual.fileOrIdentifier = temp.root.getChildFile("other.vst3").getFullPathName();
    REQUIRE(!lightHostModern::samePluginClass(declared, actual));
}

TEST_CASE("Multi-module scan handles crash, hang, malformed XML, cache invalidation, and cancellation", "[scanner][controller]")
{
    ScanTestRoot temp;
    const StringArray names{"a-multi.dll", "b-one.dll", "c-bad.dll", "d-crash.dll", "z-hang.dll"};
    for (const auto& name : names)
        REQUIRE(temp.root.getChildFile(name).replaceWithText("simulated module"));
    for (const auto& bundle : {"ignored.lv2", "ignored.vst3"})
    {
        REQUIRE(temp.root.getChildFile(bundle).createDirectory().wasOk());
        REQUIRE(temp.root.getChildFile(bundle).getChildFile("internal.dll").replaceWithText("not a VST2 module"));
    }
    REQUIRE(temp.cacheDirectory.getChildFile("invalid-restart.xml")
        .replaceWithText(String::repeatedString("<a>", 100000) + String::repeatedString("</a>", 100000)));

    const auto worker = scanWorkerFixtureExecutable();
    REQUIRE(worker.existsAsFile());

    PluginScanController controller(worker, 1000, temp.cacheDirectory);
    REQUIRE(controller.begin());
    controller.enqueue(FileSearchPath(temp.root.getFullPathName()), "VST", {}, true);
    waitIdle(controller);
    const auto status = controller.status();
    REQUIRE(status.completed == 5);
    REQUIRE(status.failures.size() == 3);

    auto plugins = controller.takeResults();
    REQUIRE(plugins.size() == 3);
    const auto busMetadata = XmlDocument::parse(controller.metadata(lightHostModern::knownPluginId(plugins.front())));
    REQUIRE(busMetadata != nullptr);
    REQUIRE(busMetadata->getChildByName("BUS") != nullptr);
    REQUIRE(busMetadata->getStringAttribute("verifiedMetadata") == "verified");

    Array<PluginDescription> known;
    for (const auto& plugin : plugins)
        known.add(plugin);
    REQUIRE(controller.begin());
    controller.enqueue(FileSearchPath(temp.root.getChildFile("a-multi.dll").getFullPathName()), "VST", known);
    waitIdle(controller);
    REQUIRE(controller.status().cached == 1);
    REQUIRE(controller.status().failures.empty());

    const auto changedModule = temp.root.getChildFile("a-multi.dll");
    const auto unchangedStamp = changedModule.getLastModificationTime();
    REQUIRE(changedModule.replaceWithText("modified  module"));
    REQUIRE(changedModule.setLastModificationTime(unchangedStamp));
    REQUIRE(controller.begin());
    controller.enqueue(FileSearchPath(changedModule.getFullPathName()), "VST", known);
    waitIdle(controller);
    REQUIRE(controller.status().cached == 0);
    REQUIRE(controller.status().examined == 1);
    REQUIRE(controller.takeResults().size() == 2);

    REQUIRE(controller.begin());
    controller.enqueue(FileSearchPath(temp.root.getFullPathName()), "VST", {}, true);
    const auto deadline = GetTickCount64() + 8000;
    while (!controller.status().currentFile.contains("z-hang") && GetTickCount64() < deadline)
        Sleep(10);
    controller.cancel();
    waitIdle(controller);
    REQUIRE(controller.status().cancelled);
    REQUIRE(controller.takeResults().size() == 3);

    controller.retryFailures();
    waitIdle(controller);
    REQUIRE(controller.status().failures.size() == 2);
}

TEST_CASE("Unavailable roots report bounded failure snapshots with pagination and selective retry", "[scanner][controller]")
{
    ScanTestRoot temp;
    REQUIRE(temp.root.getChildFile("b-one.dll").replaceWithText("simulated module"));
    const auto worker = scanWorkerFixtureExecutable();
    REQUIRE(worker.existsAsFile());

    PluginScanController controller(worker, 1000, temp.cacheDirectory);
    REQUIRE(controller.begin());
    FileSearchPath unavailable;
    for (int i = 0; i < 150; ++i)
        unavailable.add(temp.root.getChildFile("missing-" + String(i)));
    // A non-module regular file cannot be traversed as a directory either.
    unavailable.add(temp.root.getChildFile("b-one.dll"));
    controller.enqueue(unavailable, "VST3", {});
    waitIdle(controller);

    const auto unavailableStatus = controller.status();
    REQUIRE(unavailableStatus.failureCount == 151);
    REQUIRE(unavailableStatus.failures.size() == 100);
    REQUIRE(unavailableStatus.total == 0);
    REQUIRE(unavailableStatus.completed == 0);
    REQUIRE(unavailableStatus.failures.front().reason == "missing");

    const auto secondPage = controller.failures(unavailableStatus.scanId, unavailableStatus.revision, 100, 1000);
    REQUIRE(!secondPage.stale);
    REQUIRE(secondPage.total == 151);
    REQUIRE(secondPage.failures.size() == 51);
    REQUIRE(controller.failures(unavailableStatus.scanId, unavailableStatus.revision - 1, 0).stale);

    std::set<String> failureIds;
    for (const auto& failure : unavailableStatus.failures)
        REQUIRE(failureIds.insert(failure.id).second);
    for (const auto& failure : secondPage.failures)
        REQUIRE(failureIds.insert(failure.id).second);

    controller.retryFailures();
    waitIdle(controller);
    REQUIRE(controller.status().failureCount == 151);
    REQUIRE(controller.retryFailures({secondPage.failures.back().id}));
    waitIdle(controller);
    const auto retried = controller.status();
    const auto finalPage = controller.failures(retried.scanId, retried.revision, 100);
    REQUIRE(finalPage.failures.back().attempt == 3);
    REQUIRE(finalPage.failures.front().attempt == 2);
    REQUIRE(controller.takeResults().empty());
}

TEST_CASE("VST3 bundle scans preserve inner binary identity, detect metadata changes, and reject foreign bundles", "[scanner][controller]")
{
    ScanTestRoot temp;
    const auto worker = scanWorkerFixtureExecutable();
    REQUIRE(worker.existsAsFile());
    PluginScanController controller(worker, 1000, temp.cacheDirectory);

    const auto bundle = temp.root.getChildFile("test-bundle.vst3");
    const auto binary = bundle.getChildFile("Contents/x86_64-win/module.vst3");
    REQUIRE(binary.getParentDirectory().createDirectory().wasOk());
    REQUIRE(binary.replaceWithText("test binary"));
    REQUIRE(controller.begin());
    controller.enqueue(FileSearchPath(bundle.getFullPathName()), "VST3", {}, true);
    waitIdle(controller);
    auto bundlePlugins = controller.takeResults();
    REQUIRE(bundlePlugins.size() == 1);
    REQUIRE(controller.status().failureCount == 0);
    REQUIRE(bundlePlugins.front().fileOrIdentifier == binary.getFullPathName());

    REQUIRE(controller.begin());
    controller.enqueue(FileSearchPath(bundle.getFullPathName()), "VST3", {bundlePlugins.front()});
    waitIdle(controller);
    REQUIRE(controller.status().cached == 1);

    const auto info = bundle.getChildFile("moduleinfo.json");
    REQUIRE(info.replaceWithText("{\"Version\":\"new\"}"));
    REQUIRE(controller.begin());
    controller.enqueue(FileSearchPath(bundle.getFullPathName()), "VST3", {bundlePlugins.front()});
    waitIdle(controller);
    REQUIRE(controller.status().cached == 0);
    REQUIRE(controller.status().examined == 1);
    REQUIRE(controller.takeResults().size() == 1);

    const auto partial = temp.root.getChildFile("partial-multi.dll");
    REQUIRE(partial.replaceWithText("fixture"));
    REQUIRE(controller.begin());
    controller.enqueue(FileSearchPath(partial.getFullPathName()), "VST", {}, true);
    waitIdle(controller);
    REQUIRE(controller.status().failureCount == 1);
    REQUIRE(controller.takeResults().size() == 1);

    const auto outside = temp.root.getChildFile("outside.vst3");
    REQUIRE(outside.createDirectory().wasOk());
    REQUIRE(controller.begin());
    controller.enqueue(FileSearchPath(outside.getFullPathName()), "VST3", {}, true);
    waitIdle(controller);
    REQUIRE(controller.status().failureCount == 1);
    REQUIRE(controller.takeResults().empty());
}

TEST_CASE("Isolated enumeration faults distinguish timeout, access denied, and unavailable UNC shares", "[scanner][controller]")
{
    ScanTestRoot temp;
    REQUIRE(temp.root.getChildFile("a-multi.dll").replaceWithText("simulated module"));
    REQUIRE(temp.root.getChildFile("b-one.dll").replaceWithText("simulated module"));
    const auto worker = scanWorkerFixtureExecutable();
    REQUIRE(worker.existsAsFile());
    PluginScanController controller(worker, 1000, temp.cacheDirectory);

    REQUIRE(controller.begin());
    FileSearchPath faultRoots;
    faultRoots.add(temp.root.getChildFile("a-multi.dll"));
    faultRoots.add(temp.root.getChildFile("enum-hang"));
    faultRoots.add(temp.root.getChildFile("denied-fixture"));
    faultRoots.add(temp.root.getChildFile("b-one.dll"));
    controller.enqueue(faultRoots, "VST", {}, true);
    waitIdle(controller);
    const auto faultStatus = controller.status();
    REQUIRE(faultStatus.completed == 2);
    REQUIRE(faultStatus.enumerations == 2);
    REQUIRE(faultStatus.failureCount == 2);
    REQUIRE(controller.takeResults().size() == 3);
    REQUIRE(faultStatus.failures[0].reason == "timeout");
    REQUIRE(faultStatus.failures[1].reason == "access_denied");

    // A nonexistent share on this machine exercises the actual UNC filesystem
    // path without contacting another machine or modifying network configuration.
    const File missingShare(String("\\\\localhost\\LightHostModernScanAbsent-") + Uuid().toString());
    REQUIRE(controller.begin());
    FileSearchPath paths;
    paths.add(temp.root.getChildFile("a-multi.dll"));
    paths.add(missingShare);
    paths.add(temp.root.getChildFile("b-one.dll"));
    const auto started = GetTickCount64();
    controller.enqueue(paths, "VST", {}, true);
    waitIdle(controller);
    const auto state = controller.status();
    REQUIRE(GetTickCount64() - started < 7000);
    REQUIRE(state.failureCount == 1);
    REQUIRE(state.completed == 2);
    REQUIRE(controller.takeResults().size() == 3);
    const auto& failure = state.failures.front();
    REQUIRE(failure.path == missingShare.getFullPathName());
    const bool validReason = failure.reason == "network_unavailable"
        || failure.reason == "missing"
        || failure.reason == "access_denied"
        || failure.reason == "timeout";
    REQUIRE(validReason);
}

TEST_CASE("Real NTFS access-denied directory fails cleanly and restores ACL", "[scanner][controller]")
{
    ScanTestRoot temp;
    REQUIRE(temp.root.getChildFile("b-one.dll").replaceWithText("simulated module"));
    const auto worker = scanWorkerFixtureExecutable();
    REQUIRE(worker.existsAsFile());
    PluginScanController controller(worker, 1000, temp.cacheDirectory);

    const auto directory = temp.root.getChildFile("acl-unreadable");
    REQUIRE(directory.isAChildOf(temp.root));
    REQUIRE(directory.createDirectory().wasOk());
    std::wstring path(directory.getFullPathName().toWideCharPointer());
    PACL previous = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    REQUIRE(GetNamedSecurityInfoW(path.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &previous, nullptr, &descriptor) == ERROR_SUCCESS);
    const std::unique_ptr<void, decltype(&LocalFree)> saved(descriptor, &LocalFree);

    std::array<BYTE, SECURITY_MAX_SID_SIZE> everyone{};
    DWORD sidSize = static_cast<DWORD>(everyone.size());
    REQUIRE(CreateWellKnownSid(WinWorldSid, nullptr, everyone.data(), &sidSize) != FALSE);
    EXPLICIT_ACCESSW denied{};
    denied.grfAccessPermissions = FILE_LIST_DIRECTORY;
    denied.grfAccessMode = DENY_ACCESS;
    denied.grfInheritance = NO_INHERITANCE;
    denied.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    denied.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    denied.Trustee.ptstrName = reinterpret_cast<LPWSTR>(everyone.data());
    PACL replacement = nullptr;
    REQUIRE(SetEntriesInAclW(1, &denied, previous, &replacement) == ERROR_SUCCESS);
    const std::unique_ptr<ACL, decltype(&LocalFree)> allocated(replacement, &LocalFree);
    REQUIRE(SetNamedSecurityInfoW(path.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, replacement, nullptr) == ERROR_SUCCESS);

    DWORD restoreError = ERROR_SUCCESS;
    {
        struct Restore
        {
            std::wstring& path;
            PACL acl;
            DWORD& error;
            ~Restore()
            {
                error = SetNamedSecurityInfoW(path.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                    nullptr, nullptr, acl, nullptr);
            }
        } restore{path, previous, restoreError};

        std::error_code error;
        std::filesystem::directory_iterator iterator(std::filesystem::path(path), error);
        REQUIRE(error);
        REQUIRE(lightHostModern::scan::filesystemFailure(error) == "access_denied");
        REQUIRE(controller.begin());
        FileSearchPath paths;
        paths.add(directory);
        paths.add(temp.root.getChildFile("b-one.dll"));
        controller.enqueue(paths, "VST", {}, true);
        waitIdle(controller);
        const auto state = controller.status();
        REQUIRE(state.failureCount == 1);
        REQUIRE(state.failures.front().reason == "access_denied");
        REQUIRE(state.completed == 1);
        REQUIRE(controller.takeResults().size() == 1);
    }
    REQUIRE(restoreError == ERROR_SUCCESS);
    std::error_code error;
    std::filesystem::directory_iterator readable(std::filesystem::path(path), error);
    REQUIRE(!error);
    REQUIRE(lightHostModern::scan::filesystemFailure(std::make_error_code(std::errc::io_error)) == "enumeration");
    REQUIRE(lightHostModern::scan::filesystemFailure(std::error_code(ERROR_BAD_NETPATH, std::system_category())) == "network_unavailable");
}

TEST_CASE("NTFS junction loops and overlapping roots scan each module once", "[scanner][controller]")
{
    ScanTestRoot temp;
    const auto worker = scanWorkerFixtureExecutable();
    REQUIRE(worker.existsAsFile());
    PluginScanController controller(worker, 1000, temp.cacheDirectory);

    const auto directory = temp.root.getChildFile("junction-fixture");
    const auto link = directory.getChildFile("loop");
    const auto binaryFile = directory.getChildFile("plain.dll");
    struct CleanupJunction
    {
        File link;
        ~CleanupJunction() { RemoveDirectoryW(link.getFullPathName().toWideCharPointer()); }
    } clean{link};

    REQUIRE(directory.createDirectory().wasOk());
    REQUIRE(binaryFile.replaceWithText("fixture"));
    REQUIRE(createTestJunction(link, directory));
    REQUIRE(controller.begin());
    FileSearchPath overlap;
    overlap.add(directory);
    overlap.add(link);
    overlap.add(binaryFile);
    controller.enqueue(overlap, "VST", {}, true);
    waitIdle(controller);
    REQUIRE(controller.status().completed == 1);
    REQUIRE(controller.status().failureCount == 0);
    REQUIRE(controller.takeResults().size() == 1);
}

TEST_CASE("Extended-length paths beyond MAX_PATH enumerate and scan cleanly", "[scanner][controller]")
{
    ScanTestRoot temp;
    const auto worker = scanWorkerFixtureExecutable();
    REQUIRE(worker.existsAsFile());
    PluginScanController controller(worker, 1000, temp.cacheDirectory);

    const File extendedRoot(String("\\\\?\\") + temp.root.getFullPathName());
    const auto first = extendedRoot.getChildFile(String::repeatedString("a", 100));
    const auto second = first.getChildFile(String::repeatedString("b", 100));
    const auto longModule = second.getChildFile("long.dll");
    struct CleanupLongPath
    {
        File first, second, module;
        ~CleanupLongPath()
        {
            module.deleteFile();
            second.deleteFile();
            first.deleteFile();
        }
    } clean{first, second, longModule};

    REQUIRE(longModule.getFullPathName().length() > 260);
    REQUIRE(second.createDirectory().wasOk());
    REQUIRE(longModule.replaceWithText("fixture"));
    REQUIRE(controller.begin());
    controller.enqueue(FileSearchPath(second.getFullPathName()), "VST", {}, true);
    waitIdle(controller);
    REQUIRE(controller.status().completed == 1);
    REQUIRE(controller.status().failureCount == 0);
    REQUIRE(controller.takeResults().size() == 1);
}

TEST_CASE("Restored missing roots resolve on retry and optional absent roots are ignored", "[scanner][controller]")
{
    ScanTestRoot temp;
    const auto worker = scanWorkerFixtureExecutable();
    REQUIRE(worker.existsAsFile());
    PluginScanController controller(worker, 1000, temp.cacheDirectory);

    const auto directory = temp.root.getChildFile("initially-missing");
    const auto module = directory.getChildFile("restored.dll");
    REQUIRE(controller.begin());
    controller.enqueue(FileSearchPath(directory.getFullPathName()), "VST", {});
    waitIdle(controller);
    REQUIRE(controller.status().failureCount == 1);
    REQUIRE(controller.status().incomplete);

    REQUIRE(directory.createDirectory().wasOk());
    REQUIRE(module.replaceWithText("fixture"));
    REQUIRE(controller.retryFailures());
    waitIdle(controller);
    REQUIRE(controller.status().failureCount == 0);
    REQUIRE(!controller.status().incomplete);
    REQUIRE(controller.status().recognized == 1);
    controller.takeResults();

    REQUIRE(controller.begin());
    controller.enqueue(FileSearchPath(temp.root.getChildFile("absent-optional").getFullPathName()), "VST", {}, false, true);
    waitIdle(controller);
    REQUIRE(controller.status().failureCount == 0);
    REQUIRE(controller.status().ignored == 1);
}

TEST_CASE("Isolated multi-class module recovers failed classes without re-probing succeeded classes", "[scanner][controller]")
{
    ScanTestRoot temp;
    const auto worker = scanWorkerFixtureExecutable();
    REQUIRE(worker.existsAsFile());
    PluginScanController controller(worker, 1000, temp.cacheDirectory);

    const auto module = temp.root.getChildFile("isolated.dll");
    REQUIRE(module.replaceWithText("fixture"));
    REQUIRE(controller.begin());
    controller.enqueue(FileSearchPath(module.getFullPathName()), "VST", {}, true);
    waitIdle(controller);
    const auto isolatedStatus = controller.status();
    const auto isolatedResults = controller.takeResults();
    REQUIRE(isolatedStatus.failureCount == 2);
    REQUIRE(isolatedResults.size() == 2);

    REQUIRE(File(module.getFullPathName() + ".allow").replaceWithText("ready"));
    REQUIRE(controller.retryFailures());
    waitIdle(controller);
    REQUIRE(controller.status().failureCount == 0);
    REQUIRE(controller.status().recognized == 4);
    for (int i : {0, 3})
        REQUIRE(File(module.getFullPathName() + ".calls" + String(i)).loadFileAsString().getIntValue() == 1);
}
