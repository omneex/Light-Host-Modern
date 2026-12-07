#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lightHostModern::tests::harness
{
struct ProcessRecord
{
    DWORD pid = 0;
    DWORD parentPid = 0;
    uint64_t creationTime = 0;
    std::wstring exeName;
    std::filesystem::path executablePath;
    std::wstring commandLine;
};

uint64_t queryProcessCreationTime(HANDLE process) noexcept;
std::filesystem::path queryProcessImagePath(HANDLE process);
std::wstring queryProcessCommandLine(HANDLE process);

std::optional<ProcessRecord> inspectProcess(DWORD pid);
std::vector<ProcessRecord> enumerateProcesses(std::wstring_view exeNameFilter = {});
std::vector<ProcessRecord> findProfileProcesses(std::wstring_view profileName,
                                                std::wstring_view exeNameFilter = {});
std::vector<DWORD> queryJobProcessIds(HANDLE jobHandle);

bool isProcessRunning(DWORD pid, uint64_t expectedCreationTime = 0);
bool terminateVerifiedProcess(DWORD pid,
                              uint64_t expectedCreationTime,
                              const std::filesystem::path& expectedExePath = {},
                              DWORD waitTimeoutMs = 5000);
bool hasVisibleTopLevelWindow(DWORD pid);

std::string sha256Hex(const void* data, size_t size);
std::string sha256FileHex(const std::filesystem::path& filePath);
std::string sha256FileHexOrEmpty(const std::filesystem::path& filePath);

bool isReparsePoint(const std::filesystem::path& path);
bool pathContainsReparsePoint(const std::filesystem::path& path);
bool treeContainsReparsePoint(const std::filesystem::path& root);

void extractZipArchive(const std::filesystem::path& zipPath,
                       const std::filesystem::path& destinationDir);
}
