#include "LegacyInstallMigration.h"
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace
{
struct ScopedTempDir
{
    std::filesystem::path path;
    explicit ScopedTempDir(const std::wstring& prefix)
        : path(std::filesystem::temp_directory_path() / (prefix + std::to_wstring(GetCurrentProcessId())))
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path);
    }
    ~ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};
}

TEST_CASE("Legacy migration rejects unsafe and outside paths", "[legacy-migration][unit]")
{
    using namespace lightHostModern::migration;

    REQUIRE_FALSE(validRelative(L"../outside"));
    REQUIRE_FALSE(validRelative(L"C:/outside"));
    REQUIRE_FALSE(validRelative(L"a:stream"));
    REQUIRE(validRelative(L"WinUI/x64/Release/resource.pri"));

    REQUIRE_FALSE(safePath(std::filesystem::temp_directory_path().root_path()));
}

TEST_CASE("Legacy migration backs up owned files before deletion and preserves user files", "[legacy-migration][unit]")
{
    using namespace lightHostModern::migration;

    ScopedTempDir temp(L"lhm-legacy-test-");
    std::filesystem::create_directories(temp.path / L"source");
    std::filesystem::create_directories(temp.path / L"backup");

    const auto owned = temp.path / L"source/owned.dll";
    const auto other = temp.path / L"source/my-session.json";
    const auto backup = temp.path / L"backup/owned.dll";

    {
        std::ofstream(owned) << "owned bytes";
        std::ofstream(other) << "user data";
    }

    REQUIRE(copyThenRemove(owned, backup));
    REQUIRE_FALSE(std::filesystem::exists(owned));
    REQUIRE(std::filesystem::exists(other));

    {
        std::ofstream(owned) << "new bytes";
    }

    REQUIRE_FALSE(copyThenRemove(owned, backup));
    REQUIRE(std::filesystem::exists(owned));
    REQUIRE_FALSE(legacyExecutable(owned, L"1.2.0"));
}
