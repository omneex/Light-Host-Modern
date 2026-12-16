#include "StateEvents.h"
#include "StateSnapshots.h"
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <future>

using namespace lightHostModern::ipc;

TEST_CASE("StateEvents coalesces updates, wakes long polls, bounds retention, forces cursor resync, and drains on close",
    "[state-sync][unit]")
{
    StateEvents events(3, 4096);
    StateRevisions revision{};

    REQUIRE(events.read(0).sequence == 0);
    REQUIRE_FALSE(events.read(0).resyncRequired);

    revision[0] = 1;
    REQUIRE(events.publish(revision, {{"chain", {"a", "b"}}}) == 1);
    REQUIRE(events.publish(revision) == 1);

    revision[0] = 2;
    events.publish(revision, {{"chain", {"b", "c"}}});
    const auto batch = events.read(0);
    REQUIRE(batch.sequence == 2);
    REQUIRE(batch.changes.at("chain").size() == 3);
    REQUIRE(batch.revisions[0] == 2);

    auto pending = std::async(std::launch::async, [&] { return events.read(2, std::chrono::seconds(4)); });
    revision[4] = 1;
    events.publish(revision, {{"operations", {"op"}}});
    REQUIRE(pending.get().sequence == 3);

    for (int i = 0; i < 1000; ++i)
    {
        ++revision[0];
        events.publish(revision, {{"chain", {"a"}}});
    }
    REQUIRE(events.retainedRecords() <= 3);
    REQUIRE(events.retainedBytes() <= 4096);
    REQUIRE(events.read(0).resyncRequired);
    REQUIRE(events.read(UINT64_MAX).resyncRequired);

    auto current = events.read(UINT64_MAX).sequence;
    auto closing = std::async(std::launch::async, [&] { return events.read(current, std::chrono::seconds(4)); });
    events.close();
    REQUIRE(closing.get().stopped);

    StateEvents oversized;
    oversized.publish(revision, {{"chain", std::vector<std::string>(257, "instance")}});
    REQUIRE(oversized.read(0).resyncRequired);
}

TEST_CASE("StateSnapshots paginates immutably across revisions, rejects invalid bounds, evicts by count and TTL, and enforces capacity",
    "[state-sync][unit]")
{
    StateSnapshots::Clock::time_point now{};
    StateSnapshots snapshots([&] { return now; }, 4 * 1024 * 1024, 2);

    auto* object = new juce::DynamicObject();
    juce::var logical(object);
    object->setProperty("status", "online");
    juce::Array<juce::var> plugins;
    for (int i = 0; i < 1000; ++i)
    {
        auto* item = new juce::DynamicObject();
        item->setProperty("instanceId", juce::String(i));
        item->setProperty("name", "Original");
        plugins.add(juce::var(item));
    }
    object->setProperty("activePlugins", plugins);
    object->setProperty("knownPluginList", juce::Array<juce::var>{});

    auto manifest = snapshots.capture(juce::JSON::toString(logical), "host-a", 9, juce::var());
    const auto id = manifest["snapshotId"].toString();
    REQUIRE(id.isNotEmpty());
    REQUIRE_FALSE(manifest.hasProperty("activePlugins"));
    REQUIRE(int(manifest["collections"]["activePlugins"]) == 1000);

    plugins.getReference(900).getDynamicObject()->setProperty("name", "Changed");
    object->setProperty("activePlugins", plugins);
    const auto newer = snapshots.capture(juce::JSON::toString(logical), "host-a", 10, juce::var());

    for (int offset = 0; offset < 1000; offset += 100)
    {
        const auto page = snapshots.page(id, "activePlugins", offset, 100);
        REQUIRE(page["snapshotId"].toString() == id);
        REQUIRE(page["hostSession"].toString() == "host-a");
        const auto* items = page["items"].getArray();
        REQUIRE(items != nullptr);
        REQUIRE(items->size() == 100);
        for (int index = 0; index < items->size(); ++index)
        {
            REQUIRE((*items)[index]["instanceId"].toString() == juce::String(offset + index));
            REQUIRE((*items)[index]["name"].toString() == "Original");
        }
    }

    const auto changed = snapshots.page(newer["snapshotId"].toString(), "activePlugins", 900, 100);
    REQUIRE(changed["items"][0]["name"].toString() == "Changed");
    REQUIRE(snapshots.page(id, "activePlugins", 0, 101)["error"]["code"].toString() == "invalid_arguments");

    snapshots.capture(juce::JSON::toString(logical), "host-a", 11, juce::var());
    REQUIRE(snapshots.page(id, "activePlugins", 0, 1)["error"]["code"].toString() == "stale_snapshot");

    now += std::chrono::seconds(60);
    REQUIRE(snapshots.page(newer["snapshotId"].toString(), "activePlugins", 0, 1)["error"]["code"].toString() == "stale_snapshot");
    REQUIRE(snapshots.retainedBytes() == 0);

    StateSnapshots tiny([&] { return now; }, 32);
    REQUIRE(tiny.capture(juce::JSON::toString(logical), "host", 0, juce::var())["error"]["code"].toString() == "snapshot_capacity");
}

TEST_CASE("StateSnapshots paginates large catalogs under the wire frame cap while enforcing retained-tree capacity",
    "[state-sync][unit]")
{
    auto* object = new juce::DynamicObject();
    juce::var logical(object);
    object->setProperty("status", "online");
    object->setProperty("activePlugins", juce::Array<juce::var>{});

    juce::Array<juce::var> catalog;
    for (int i = 0; i < 6000; ++i)
    {
        auto* entry = new juce::DynamicObject();
        entry->setProperty("knownId", juce::String(i));
        entry->setProperty("name", juce::String::repeatedString("x", 700));
        catalog.add(juce::var(entry));
    }
    object->setProperty("knownPluginList", catalog);

    const auto largeJson = juce::JSON::toString(logical, true);
    REQUIRE(largeJson.getNumBytesAsUTF8() > lightHostModern::maximumMessageJsonBytes);

    // Larger than a frame, but still inside the retained-tree budget.
    StateSnapshots large;
    const auto largeManifest = large.capture(largeJson, "large-host", 1, juce::var());
    REQUIRE(largeManifest["snapshotId"].toString().isNotEmpty());

    int received = 0;
    while (received < catalog.size())
    {
        const auto page = large.page(largeManifest["snapshotId"].toString(), "knownPluginList", received, 100);
        REQUIRE(juce::JSON::toString(page, true).getNumBytesAsUTF8() < lightHostModern::maximumMessageJsonBytes);
        auto* rows = page["items"].getArray();
        REQUIRE(rows != nullptr);
        REQUIRE_FALSE(rows->isEmpty());
        received += rows->size();
    }
    REQUIRE(received == 6000);
    REQUIRE(large.retainedBytes() <= lightHostModern::maximumSnapshotJsonBytes);

    StateSnapshots insufficient([] { return StateSnapshots::Clock::now(); }, 8 * 1024 * 1024);
    REQUIRE(insufficient.capture(largeJson, "large-host", 1, juce::var())["error"]["code"].toString() == "snapshot_capacity");
}
