#pragma once
#include "UpdateWindows.h"
#include "PortablePaths.h"

namespace lightHostModern::update
{
inline bool sameUpdatePath(const std::filesystem::path& a, const std::filesystem::path& b)
{
    const auto left = a.lexically_normal().make_preferred().wstring();
    const auto right = b.lexically_normal().make_preferred().wstring();
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
}

struct UpdatePaths
{
    std::filesystem::path shell, host, helper, portableRoot;
    Distribution distribution = Distribution::portable;
};

inline UpdatePaths resolveUpdatePaths(const std::filesystem::path& shell, bool testProfile)
{
    require(shell.is_absolute(), "process_mismatch");
    const auto configuration = shell.parent_path().parent_path().filename();
    require(sameUpdatePath(configuration, L"Release") || sameUpdatePath(configuration, L"Debug"), "process_mismatch");
    const auto payload = shell.parent_path().parent_path().parent_path().parent_path().parent_path();
    require(sameUpdatePath(shell, payload / L"WinUI" / L"x64" / configuration / L"LightHostModern.WinUI" / L"LightHostModernWinUI.exe"),
        "process_mismatch");
    auto hostFolder = payload;
    if (testProfile && !std::filesystem::exists(hostFolder / L"LightHostModern.exe")
        && std::filesystem::is_regular_file(payload / L"CMakeLists.txt"))
        hostFolder = payload / L"out" / L"build" / L"windows-vs2022" / L"LightHostModern_artefacts" / configuration;
    const auto host = hostFolder / L"LightHostModern.exe";
    return {shell, host, hostFolder / L"LightHostModernUpdateHelper.exe", portableRoot(host),
        testProfile ? Distribution::portable : detectDistribution(host)};
}

// Keep each directory identity stable while the executable is checked and opened.
inline std::vector<Handle> pinUpdateDirectories(const std::filesystem::path& directory)
{
    require(directory.is_absolute(), "unsafe_update_path");
    const auto absolute = directory.lexically_normal();
    auto path = absolute.root_path();
    std::vector<Handle> pinned;
    for (const auto& component : absolute.relative_path())
    {
        if (component.empty()) continue;
        path /= component;
        Handle handle(CreateFileW(extendedFilePath(path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
        windowsCheck(bool(handle), "unsafe_update_path");
        BY_HANDLE_FILE_INFORMATION info{};
        windowsCheck(GetFileInformationByHandle(handle.value, &info), "unsafe_update_path");
        require((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT),
            "unsafe_update_path");
        pinned.push_back(std::move(handle));
    }
    return pinned;
}

class PinnedUpdateFile
{
    std::vector<Handle> directories;
    FileInput input;
public:
    explicit PinnedUpdateFile(const std::filesystem::path& path) : directories(pinUpdateDirectories(path.parent_path())), input(path) {}
    std::wstring sha256()
    {
        Sha256 digest;
        std::array<char, 65536> bytes{};
        while (const auto count = input.read(bytes.data(), bytes.size())) digest.append(bytes.data(), count);
        return digest.finish();
    }
};

inline void verifyUpdateHost(const UpdatePaths& paths, HANDLE process, uint64_t expectedCreation)
{
    require(expectedCreation && WaitForSingleObject(process, 0) == WAIT_TIMEOUT && processCreation(process) == expectedCreation
        && sameUpdatePath(processPath(process), paths.host), "process_mismatch");
    PinnedUpdateFile shell(paths.shell), host(paths.host);
}

inline PinnedUpdateFile pinVerifiedUpdateHelper(const std::filesystem::path& path, const std::wstring& expectedDigest)
{
    PinnedUpdateFile helper(path);
    require(!expectedDigest.empty() && helper.sha256() == expectedDigest, "helper_identity_mismatch");
    return helper;
}

inline Handle launchVerifiedUpdateHelper(const UpdatePaths& paths, HANDLE host, uint64_t expectedCreation, const std::wstring& expectedDigest,
    const std::filesystem::path& operation, bool apply, const std::vector<std::wstring>& arguments)
{
    verifyUpdateHost(paths, host, expectedCreation);
    auto source = pinVerifiedUpdateHelper(paths.helper, expectedDigest);
    const auto operationDirectories = pinUpdateDirectories(operation);
    const auto executable = apply ? operation / L"LightHostModernUpdateHelper.exe" : paths.helper;
    std::optional<PinnedUpdateFile> cached;
    if (apply)
    {
        windowsCheck(CopyFileW(extendedFilePath(paths.helper).c_str(), extendedFilePath(executable).c_str(), TRUE),
            "helper_start_failed");
        cached.emplace(pinVerifiedUpdateHelper(executable, expectedDigest));
    }

    SIZE_T attributeBytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
    require(attributeBytes > 0, "helper_start_failed");
    std::vector<unsigned char> attributeStorage(attributeBytes);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeStorage.data());
    windowsCheck(InitializeProcThreadAttributeList(attributes, 1, 0, &attributeBytes), "helper_start_failed");
    struct AttributeCleanup {
        LPPROC_THREAD_ATTRIBUTE_LIST list;
        ~AttributeCleanup() { DeleteProcThreadAttributeList(list); }
    } cleanup{attributes};
    // The helper uses a static CRT and Windows DLLs. Keep the writable update
    // cache out of the initial DLL search ahead of System32.
    DWORD64 mitigation = PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_PREFER_SYSTEM32_ALWAYS_ON;
    windowsCheck(UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY,
        &mitigation, sizeof(mitigation), nullptr, nullptr), "helper_start_failed");
    wchar_t system[MAX_PATH]{};
    const auto systemLength = GetSystemDirectoryW(system, MAX_PATH);
    require(systemLength > 0 && systemLength < MAX_PATH, "helper_start_failed");

    auto line = quoteArgument(executable.wstring());
    for (const auto& argument : arguments) line += L" " + quoteArgument(argument);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESHOWWINDOW;
    startup.StartupInfo.wShowWindow = SW_HIDE;
    startup.lpAttributeList = attributes;
    PROCESS_INFORMATION process{};
    windowsCheck(CreateProcessW(extendedFilePath(executable).c_str(), line.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, system, &startup.StartupInfo, &process), "helper_start_failed");
    Handle thread(process.hThread);
    return Handle(process.hProcess);
}
}
