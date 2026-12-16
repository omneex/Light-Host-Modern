#include "Harness/ProcessInspect.h"
#include "UpdateWindows.h"
#include <TlHelp32.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <juce_core/juce_core.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cwctype>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace lightHostModern::tests::harness
{
namespace
{
struct ScopedHandle
{
    HANDLE value = nullptr;
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE handle) noexcept : value(handle) {}
    ~ScopedHandle() { reset(); }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    ScopedHandle(ScopedHandle&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    ScopedHandle& operator=(ScopedHandle&& other) noexcept
    {
        if (this != &other)
        {
            reset();
            value = std::exchange(other.value, nullptr);
        }
        return *this;
    }
    void reset() noexcept
    {
        if (value && value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
        value = nullptr;
    }
    explicit operator bool() const noexcept { return value != nullptr && value != INVALID_HANDLE_VALUE; }
};

bool equalsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (std::towlower(a[i]) != std::towlower(b[i]))
            return false;
    }
    return true;
}

bool commandLineHasTestProfile(const std::wstring& commandLine, std::wstring_view profileName)
{
    if (commandLine.empty() || profileName.empty())
        return false;

    int argc = 0;
    auto** argv = CommandLineToArgvW(commandLine.c_str(), &argc);
    if (!argv)
        return false;

    struct ArgvGuard
    {
        wchar_t** value;
        ~ArgvGuard() { LocalFree(value); }
    } guard{argv};

    const std::wstring exactPrefixed = L"--test-profile=" + std::wstring(profileName);
    for (int i = 0; i < argc; ++i)
    {
        const std::wstring_view arg(argv[i]);
        if (arg == exactPrefixed)
            return true;
        if (arg == L"--test-profile" && i + 1 < argc && std::wstring_view(argv[i + 1]) == profileName)
            return true;
    }
    return false;
}

std::string bytesToLowerHex(const unsigned char* bytes, size_t count)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(count * 2);
    for (size_t i = 0; i < count; ++i)
    {
        hex.push_back(digits[bytes[i] >> 4]);
        hex.push_back(digits[bytes[i] & 0x0F]);
    }
    return hex;
}

struct BCryptSha256
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;

    BCryptSha256()
    {
        if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
            throw std::runtime_error("BCryptOpenAlgorithmProvider(SHA256) failed.");
        if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) < 0)
        {
            BCryptCloseAlgorithmProvider(algorithm, 0);
            algorithm = nullptr;
            throw std::runtime_error("BCryptCreateHash(SHA256) failed.");
        }
    }

    ~BCryptSha256()
    {
        if (hash)
            BCryptDestroyHash(hash);
        if (algorithm)
            BCryptCloseAlgorithmProvider(algorithm, 0);
    }

    void append(const void* data, size_t size)
    {
        const auto* ptr = static_cast<const unsigned char*>(data);
        size_t offset = 0;
        while (offset < size)
        {
            const auto chunk = static_cast<ULONG>(
                (std::min)(size - offset, static_cast<size_t>((std::numeric_limits<ULONG>::max)())));
            if (BCryptHashData(hash, const_cast<PUCHAR>(ptr + offset), chunk, 0) < 0)
                throw std::runtime_error("BCryptHashData failed.");
            offset += chunk;
        }
    }

    std::string finishHex()
    {
        std::array<unsigned char, 32> digest{};
        if (BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0)
            throw std::runtime_error("BCryptFinishHash failed.");
        return bytesToLowerHex(digest.data(), digest.size());
    }
};
}

uint64_t queryProcessCreationTime(HANDLE process) noexcept
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user))
        return 0;
    return (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

std::filesystem::path queryProcessImagePath(HANDLE process)
{
    std::wstring buffer(32768, L'\0');
    DWORD size = static_cast<DWORD>(buffer.size());
    if (!QueryFullProcessImageNameW(process, 0, buffer.data(), &size))
        return {};
    buffer.resize(size);
    return std::filesystem::path(std::move(buffer));
}

std::wstring queryProcessCommandLine(HANDLE process)
{
    using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static const auto ntQuery = reinterpret_cast<NtQueryInformationProcessFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
    if (!ntQuery)
        return {};

    struct UnicodeString
    {
        USHORT Length;
        USHORT MaximumLength;
        PWSTR Buffer;
    };

    constexpr ULONG processCommandLineInformation = 60;
    std::vector<unsigned char> buffer(2048);
    ULONG returnedLength = 0;
    LONG status = ntQuery(process, processCommandLineInformation, buffer.data(),
                          static_cast<ULONG>(buffer.size()), &returnedLength);

    if (status == static_cast<LONG>(0xC0000004L) /* STATUS_INFO_LENGTH_MISMATCH */
        || status == static_cast<LONG>(0xC0000023L) /* STATUS_BUFFER_TOO_SMALL */
        || status == static_cast<LONG>(0x80000005L) /* STATUS_BUFFER_OVERFLOW */)
    {
        if (returnedLength < sizeof(UnicodeString) || returnedLength > 1024u * 1024u)
            return {};
        buffer.resize(returnedLength);
        returnedLength = 0;
        status = ntQuery(process, processCommandLineInformation, buffer.data(),
                         static_cast<ULONG>(buffer.size()), &returnedLength);
    }

    if (status < 0 || buffer.size() < sizeof(UnicodeString))
        return {};

    UnicodeString header{};
    std::memcpy(&header, buffer.data(), sizeof(header));
    if (!header.Buffer || header.Length == 0)
        return {};

    const auto* base = buffer.data();
    const auto* end = buffer.data() + buffer.size();
    const auto* strBytes = reinterpret_cast<const unsigned char*>(header.Buffer);
    if (strBytes < base + sizeof(UnicodeString) || strBytes > end
        || header.Length > static_cast<size_t>(end - strBytes))
    {
        return {};
    }

    return std::wstring(header.Buffer, header.Length / sizeof(wchar_t));
}

std::optional<ProcessRecord> inspectProcess(DWORD pid)
{
    if (pid == 0)
        return std::nullopt;

    ScopedHandle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot)
        return std::nullopt;

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (Process32FirstW(snapshot.value, &entry))
    {
        do
        {
            if (entry.th32ProcessID == pid)
            {
                found = true;
                break;
            }
        } while (Process32NextW(snapshot.value, &entry));
    }

    if (!found)
        return std::nullopt;

    ScopedHandle process(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process || WaitForSingleObject(process.value, 0) != WAIT_TIMEOUT)
        return std::nullopt;

    ProcessRecord record;
    record.pid = pid;
    record.parentPid = entry.th32ParentProcessID;
    record.exeName = entry.szExeFile;
    record.creationTime = queryProcessCreationTime(process.value);
    record.executablePath = queryProcessImagePath(process.value);
    record.commandLine = queryProcessCommandLine(process.value);
    return record;
}

std::vector<ProcessRecord> enumerateProcesses(std::wstring_view exeNameFilter)
{
    std::vector<ProcessRecord> records;
    ScopedHandle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot)
        return records;

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Process32FirstW(snapshot.value, &entry))
        return records;

    do
    {
        if (!exeNameFilter.empty() && !equalsIgnoreCase(entry.szExeFile, exeNameFilter))
            continue;

        ScopedHandle process(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID));
        if (!process)
        {
            if (GetLastError() == ERROR_ACCESS_DENIED && exeNameFilter.empty())
            {
                ProcessRecord restricted;
                restricted.pid = entry.th32ProcessID;
                restricted.parentPid = entry.th32ParentProcessID;
                restricted.exeName = entry.szExeFile;
                records.push_back(std::move(restricted));
            }
            continue;
        }
        if (WaitForSingleObject(process.value, 0) == WAIT_OBJECT_0)
            continue;

        ProcessRecord record;
        record.pid = entry.th32ProcessID;
        record.parentPid = entry.th32ParentProcessID;
        record.exeName = entry.szExeFile;
        record.creationTime = queryProcessCreationTime(process.value);
        record.executablePath = queryProcessImagePath(process.value);
        record.commandLine = queryProcessCommandLine(process.value);
        records.push_back(std::move(record));
    } while (Process32NextW(snapshot.value, &entry));

    return records;
}

std::vector<ProcessRecord> findProfileProcesses(std::wstring_view profileName,
                                                std::wstring_view exeNameFilter)
{
    std::vector<ProcessRecord> matches;
    for (auto& record : enumerateProcesses(exeNameFilter))
    {
        if (commandLineHasTestProfile(record.commandLine, profileName))
            matches.push_back(std::move(record));
    }
    return matches;
}

std::vector<DWORD> queryJobProcessIds(HANDLE jobHandle)
{
    std::vector<DWORD> pids;
    if (!jobHandle || jobHandle == INVALID_HANDLE_VALUE)
        return pids;

    size_t capacity = 64;
    for (;;)
    {
        const size_t bytes = sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + capacity * sizeof(ULONG_PTR);
        std::vector<unsigned char> buffer(bytes, 0);
        auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buffer.data());
        if (QueryInformationJobObject(jobHandle, JobObjectBasicProcessIdList, list,
                                      static_cast<DWORD>(buffer.size()), nullptr))
        {
            pids.reserve(list->NumberOfProcessIdsInList);
            for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i)
                pids.push_back(static_cast<DWORD>(list->ProcessIdList[i]));
            return pids;
        }

        if (GetLastError() != ERROR_MORE_DATA)
            return pids;

        const size_t assigned = list->NumberOfAssignedProcesses;
        capacity = (std::max)(capacity * 2, assigned + 16);
    }
}

bool isProcessRunning(DWORD pid, uint64_t expectedCreationTime)
{
    if (pid == 0)
        return false;
    ScopedHandle process(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process || WaitForSingleObject(process.value, 0) != WAIT_TIMEOUT)
        return false;
    if (expectedCreationTime != 0 && queryProcessCreationTime(process.value) != expectedCreationTime)
        return false;
    return true;
}

bool terminateVerifiedProcess(DWORD pid,
                              uint64_t expectedCreationTime,
                              const std::filesystem::path& expectedExePath,
                              DWORD waitTimeoutMs)
{
    if (pid == 0 || expectedCreationTime == 0)
        return false;

    ScopedHandle process(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, pid));
    if (!process)
        return GetLastError() == ERROR_INVALID_PARAMETER;

    if (WaitForSingleObject(process.value, 0) == WAIT_OBJECT_0)
        return true;

    if (queryProcessCreationTime(process.value) != expectedCreationTime)
        return false;

    if (!expectedExePath.empty())
    {
        const auto actualExe = queryProcessImagePath(process.value);
        std::error_code ec;
        if (actualExe.empty() || !std::filesystem::equivalent(actualExe, expectedExePath, ec) || ec)
            return false;
    }

    TerminateProcess(process.value, 1);
    return WaitForSingleObject(process.value, waitTimeoutMs) == WAIT_OBJECT_0;
}

bool hasVisibleTopLevelWindow(DWORD pid)
{
    if (pid == 0)
        return false;

    struct SearchState
    {
        DWORD pid;
        bool visible = false;
    } state{pid, false};

    EnumWindows([](HWND hwnd, LPARAM lParam) -> BOOL {
        auto* search = reinterpret_cast<SearchState*>(lParam);
        DWORD windowPid = 0;
        GetWindowThreadProcessId(hwnd, &windowPid);
        if (windowPid == search->pid && IsWindowVisible(hwnd))
        {
            search->visible = true;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&state));

    return state.visible;
}

std::string sha256Hex(const void* data, size_t size)
{
    BCryptSha256 hasher;
    if (size > 0 && data != nullptr)
        hasher.append(data, size);
    return hasher.finishHex();
}

std::string sha256FileHex(const std::filesystem::path& filePath)
{
    const auto extended = lightHostModern::update::extendedFilePath(filePath);
    ScopedHandle file(CreateFileW(extended.c_str(),
                                  GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr,
                                  OPEN_EXISTING,
                                  FILE_FLAG_SEQUENTIAL_SCAN,
                                  nullptr));
    if (!file)
        throw std::runtime_error("Cannot open file for SHA-256 hashing (" + std::to_string(GetLastError()) + ").");

    BCryptSha256 hasher;
    std::array<unsigned char, 64 * 1024> buffer{};
    for (;;)
    {
        DWORD bytesRead = 0;
        if (!ReadFile(file.value, buffer.data(), static_cast<DWORD>(buffer.size()), &bytesRead, nullptr))
            throw std::runtime_error("Failed reading file for SHA-256 hashing (" + std::to_string(GetLastError()) + ").");
        if (bytesRead == 0)
            break;
        hasher.append(buffer.data(), bytesRead);
    }
    return hasher.finishHex();
}

std::string sha256FileHexOrEmpty(const std::filesystem::path& filePath)
{
    std::error_code ec;
    if (!std::filesystem::exists(filePath, ec) || ec)
        return {};
    return sha256FileHex(filePath);
}

bool isReparsePoint(const std::filesystem::path& path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool pathContainsReparsePoint(const std::filesystem::path& path)
{
    if (path.empty())
        return false;

    auto cursor = std::filesystem::absolute(path).lexically_normal();
    for (;;)
    {
        if (isReparsePoint(cursor))
            return true;
        const auto next = cursor.parent_path();
        if (next == cursor)
            break;
        cursor = next;
    }
    return false;
}

bool treeContainsReparsePoint(const std::filesystem::path& root)
{
    if (pathContainsReparsePoint(root))
        return true;

    std::error_code ec;
    if (!std::filesystem::exists(root, ec) || ec)
        return false;

    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             root, std::filesystem::directory_options::skip_permission_denied, ec))
    {
        if (ec)
            return true;
        if (isReparsePoint(entry.path()))
            return true;
    }
    return static_cast<bool>(ec);
}

void extractZipArchive(const std::filesystem::path& zipPath,
                       const std::filesystem::path& destinationDir)
{
    if (pathContainsReparsePoint(zipPath) || pathContainsReparsePoint(destinationDir))
        throw std::runtime_error("Zip extraction paths must not contain reparse points.");

    juce::FileInputStream input(juce::File(juce::String(zipPath.c_str())));
    if (!input.openedOk())
        throw std::runtime_error("Unable to open zip archive.");

    juce::ZipFile zip(input);
    const int entryCount = zip.getNumEntries();
    if (entryCount <= 0 || entryCount > 20000)
        throw std::runtime_error("Zip archive is empty or exceeds the maximum entry count.");

    std::set<std::string> seenNames;
    for (int i = 0; i < entryCount; ++i)
    {
        const auto* entry = zip.getEntry(i);
        if (!entry)
            throw std::runtime_error("Missing zip entry metadata.");

        const auto normalized = entry->filename.replaceCharacter('\\', '/');
        if (normalized.isEmpty() || normalized.startsWithChar('/') || normalized.containsChar(':') || entry->isSymbolicLink)
            throw std::runtime_error("Zip archive contains an unsafe entry path or symlink.");

        const auto parts = juce::StringArray::fromTokens(normalized, "/", "");
        if (parts.contains("..") || parts.contains("."))
            throw std::runtime_error("Zip archive contains relative path traversal segments.");

        if (!seenNames.insert(normalized.toLowerCase().toStdString()).second)
            throw std::runtime_error("Zip archive contains duplicate entries.");
    }

    std::filesystem::create_directories(destinationDir);
    std::array<char, 64 * 1024> buffer{};

    for (int i = 0; i < entryCount; ++i)
    {
        const auto* entry = zip.getEntry(i);
        const auto normalized = entry->filename.replaceCharacter('\\', '/');
        if (normalized.endsWithChar('/'))
        {
            std::filesystem::create_directories(destinationDir / std::filesystem::path(normalized.toWideCharPointer()));
            continue;
        }

        const auto targetPath = destinationDir / std::filesystem::path(normalized.toWideCharPointer());
        if (!targetPath.parent_path().empty())
            std::filesystem::create_directories(targetPath.parent_path());

        auto stream = std::unique_ptr<juce::InputStream>(zip.createStreamForEntry(i));
        if (!stream)
            throw std::runtime_error("Failed opening stream for zip entry.");

        juce::File targetFile(juce::String(targetPath.c_str()));
        targetFile.deleteFile();
        juce::FileOutputStream output(targetFile);
        if (!output.openedOk())
            throw std::runtime_error("Failed creating extracted file.");

        juce::int64 totalWritten = 0;
        for (;;)
        {
            const int bytesRead = stream->read(buffer.data(), static_cast<int>(buffer.size()));
            if (bytesRead < 0)
                throw std::runtime_error("Failed reading zip entry stream.");
            if (bytesRead == 0)
                break;
            if (!output.write(buffer.data(), static_cast<size_t>(bytesRead)))
                throw std::runtime_error("Failed writing extracted file.");
            totalWritten += bytesRead;
        }
        output.flush();

        if (entry->uncompressedSize >= 0 && totalWritten != entry->uncompressedSize)
            throw std::runtime_error("Extracted zip entry size mismatch.");
    }
}
}
