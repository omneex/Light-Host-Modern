#include "OperationRegistry.h"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <string>

TEST_CASE("OperationRegistry handles acceptance, late results, duplicates, and conflicting content", "[operation-registry][unit]")
{
    using namespace lightHostModern::ipc;

    auto clock = OperationRegistry::Clock::time_point{};
    OperationRegistry registry([&] { return clock; });

    REQUIRE(registry.accept("add", "plugin-a").inserted);
    REQUIRE_FALSE(registry.accept("add", "plugin-a").inserted);
    REQUIRE(registry.accept("add", "plugin-b").error == "request_id_conflict");
    REQUIRE(registry.start("add"));
    REQUIRE_FALSE(registry.start("add"));

    clock += std::chrono::hours(1);
    REQUIRE(registry.find("add")->state == OperationState::running);

    registry.finish("add", "result", true);
    REQUIRE(registry.find("add")->response == "result");

    clock += std::chrono::seconds(599);
    REQUIRE(registry.find("add").has_value());

    clock += std::chrono::seconds(1);
    REQUIRE_FALSE(registry.find("add").has_value());
}

TEST_CASE("OperationRegistry bounded completed retention preserves ongoing work", "[operation-registry][unit]")
{
    using namespace lightHostModern::ipc;

    auto clock = OperationRegistry::Clock::time_point{};
    OperationRegistry::Limits limits;
    limits.completed = 2;
    limits.bytes = 100;
    OperationRegistry registry(limits, [&] { return clock; });

    registry.accept("live", "content");
    registry.start("live");
    for (int i = 0; i < 10; ++i)
    {
        auto id = std::to_string(i);
        registry.accept(id, "c");
        registry.start(id);
        registry.finish(id, "r", true);
    }

    REQUIRE_FALSE(registry.find("7").has_value());
    REQUIRE(registry.find("8").has_value());
    REQUIRE(registry.find("9").has_value());
    REQUIRE(registry.find("live").has_value());

    registry.accept("large", "c");
    registry.start("large");
    registry.finish("large", std::string(90, 'r'), true);
    REQUIRE_FALSE(registry.find("8").has_value());
    REQUIRE(registry.find("large").has_value());
}

TEST_CASE("OperationRegistry shutdown cancels queued actions and retains running outcomes", "[operation-registry][unit]")
{
    using namespace lightHostModern::ipc;

    OperationRegistry registry;
    registry.accept("queued", "a");
    registry.accept("running", "b");
    registry.start("running");
    registry.close([](const std::string&) { return "shutdown"; });

    REQUIRE_FALSE(registry.start("queued"));
    REQUIRE(registry.find("queued")->state == OperationState::cancelled);

    registry.finish("running", "late", false);
    REQUIRE(registry.find("running")->state == OperationState::failed);
    REQUIRE(registry.accept("new", "a").error == "shutting_down");
}

TEST_CASE("OperationRegistry quit-grace lookup returns retained operations, rejects conflicts, and refuses fresh IDs", "[operation-registry][unit]")
{
    using namespace lightHostModern::ipc;

    auto clock = OperationRegistry::Clock::time_point{};
    OperationRegistry registry([&] { return clock; });

    REQUIRE(registry.accept("done", "cmd-a").inserted);
    REQUIRE(registry.start("done"));
    registry.finish("done", "{\"status\":\"ok\"}", true);

    const auto replay = registry.lookup("done", "cmd-a");
    REQUIRE_FALSE(replay.inserted);
    REQUIRE(replay.error.empty());
    REQUIRE(replay.record.has_value());
    REQUIRE(replay.record->state == OperationState::completed);
    REQUIRE(replay.record->response == "{\"status\":\"ok\"}");

    const auto conflict = registry.lookup("done", "cmd-b");
    REQUIRE_FALSE(conflict.inserted);
    REQUIRE(conflict.error == "request_id_conflict");
    REQUIRE_FALSE(conflict.record.has_value());

    const auto fresh = registry.lookup("fresh", "cmd-a");
    REQUIRE_FALSE(fresh.inserted);
    REQUIRE(fresh.error == "shutting_down");
    REQUIRE_FALSE(fresh.record.has_value());
    REQUIRE_FALSE(registry.find("fresh").has_value());
}
