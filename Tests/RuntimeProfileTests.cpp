#include "RuntimeProfile.h"
#include <catch2/catch_test_macros.hpp>
#include <exception>
#include <string>
#include <vector>

TEST_CASE("RuntimeProfile defaults to production paths and respects explicit no-audio", "[runtime-profile][unit]")
{
    using lightHostModern::RuntimeProfile;

    REQUIRE_FALSE(RuntimeProfile::parse({}, L"C:\\Local").test);
    REQUIRE_FALSE(RuntimeProfile::parse({}, L"C:\\Local").noAudio);
    REQUIRE(RuntimeProfile::parse({L"--no-audio"}, L"C:\\Local").noAudio);
}

TEST_CASE("RuntimeProfile agrees between host and UI across argument syntax and working directory", "[runtime-profile][unit]")
{
    using lightHostModern::RuntimeProfile;

    const auto host = RuntimeProfile::parse({L"--test-profile=audio", L"--profile-root=C:\\Tests"}, L"C:\\Local");
    const auto ui = RuntimeProfile::parse({L"--test-profile", L"audio", L"--profile-root", L"C:\\Tests"}, L"C:\\Other");
    REQUIRE(host.noAudio);
    REQUIRE(host.test);
    REQUIRE(host.key == ui.key);
    REQUIRE(host.pipeName() == ui.pipeName());
    REQUIRE(host.uiSettings() == ui.uiSettings());

    const auto other = RuntimeProfile::parse({L"--test-profile=audio", L"--profile-root=C:\\Other"}, L"C:\\Local");
    REQUIRE(host.key != other.key);
    REQUIRE(host.windowTitle() != other.windowTitle());
}

TEST_CASE("RuntimeProfile rejects malformed test-profile arguments without falling back to production", "[runtime-profile][unit]")
{
    using lightHostModern::RuntimeProfile;

    for (const auto& args : std::vector<std::vector<std::wstring>>{
        {L"--test-profile"}, {L"--test-profile="}, {L"--test-profile=../main"},
        {L"--profile-root=C:\\Tests"}, {L"--test-profile=ok", L"--profile-root=relative"},
        {L"--test-profile=ok", L"--test-profile=other"}})
    {
        REQUIRE_THROWS_AS(RuntimeProfile::parse(args, L"C:\\Local"), std::exception);
    }
}
