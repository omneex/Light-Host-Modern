#include "PluginInstances.h"
#include "PluginStateCapture.h"
#include "KnownPluginNames.h"
#include "OperatingProfiles.h"
#include <catch2/catch_test_macros.hpp>

using namespace juce;
using namespace lightHostModern;

namespace
{
PluginDescription plugin(int uid = 42)
{
    PluginDescription description;
    description.name = "Effect";
    description.pluginFormatName = "VST3";
    description.fileOrIdentifier = "C:\\Plugins\\Effect.vst3";
    description.uniqueId = uid;
    description.deprecatedUid = 100;
    return description;
}
}

TEST_CASE("Profile catalogue recovers readable entries without overwriting the original", "[instances][profiles]")
{
    const auto directory = File::getSpecialLocation(File::tempDirectory).getChildFile("lhm-profile-recovery-" + Uuid().toString());
    REQUIRE(directory.createDirectory().wasOk());
    struct Cleanup
    {
        File directory;
        ~Cleanup() { directory.deleteRecursively(); }
    } cleanup{directory};

    const auto preferences = directory.getChildFile("settings.xml");
    const auto file = directory.getChildFile("settings.xml.profiles.xml");
    OperatingProfiles profiles(preferences);
    REQUIRE(profiles.ensureDefaults());

    auto next = profiles.profiles;
    auto custom = OperatingProfiles::makeDefault("list");
    custom.id = Uuid().toString();
    custom.session.profileId = custom.id;
    custom.name = "My setup";
    next.push_back(custom);
    REQUIRE(profiles.commit(next));
    REQUIRE(file.getSiblingFile(file.getFileName() + ".bak").existsAsFile());

    auto xml = juce::parseXML(file);
    REQUIRE(xml != nullptr);
    xml->createNewChildElement("PROFILE")->setAttribute("id", "invalid");
    REQUIRE(file.replaceWithText(xml->toString()));
    const auto original = file.loadFileAsString();

    OperatingProfiles partial(preferences);
    REQUIRE(!partial.writable);
    REQUIRE(partial.find(custom.id) != nullptr);
    REQUIRE(file.loadFileAsString() == original);

    REQUIRE(partial.recover());
    OperatingProfiles recovered(preferences);
    REQUIRE(recovered.writable);
    REQUIRE(recovered.find(custom.id) != nullptr);
    REQUIRE(!directory.findChildFiles(File::findFiles, false, "*.recovery-*").isEmpty());

    REQUIRE(file.replaceWithText("truncated"));
    OperatingProfiles backup(preferences);
    REQUIRE(!backup.profiles.empty());
    REQUIRE(!backup.writable);
}

TEST_CASE("Exact legacy keys precede normalization and preserve distinct duplicate states", "[instances]")
{
    const auto original = plugin();
    auto duplicate = original;
    ++duplicate.deprecatedUid;
    PropertySet settings;
    const auto firstId = Uuid().toString();
    const auto secondId = Uuid().toString();
    const auto firstState = MemoryBlock("one", 3).toBase64Encoding();
    const auto secondState = MemoryBlock("two", 3).toBase64Encoding();
    settings.setValue(PluginInstances::legacyKey("instance-id", original), firstId);
    settings.setValue(PluginInstances::legacyKey("instance-id", duplicate), secondId);
    settings.setValue(PluginInstances::legacyKey("state", original), firstState);
    settings.setValue(PluginInstances::legacyKey("state", duplicate), secondState);
    settings.setValue(PluginInstances::legacyKey("order", original), 2);
    settings.setValue(PluginInstances::legacyKey("order", duplicate), 1);
    settings.setValue(PluginInstances::legacyKey("bypass", duplicate), 1);

    XmlElement legacy("KNOWNPLUGINS");
    legacy.addChildElement(original.createXml().release());
    legacy.addChildElement(duplicate.createXml().release());

    PluginInstances instances;
    instances.migrate(legacy, settings, {original});
    REQUIRE(instances.records.size() == 2);
    const auto& first = instances.records[0];
    const auto& second = instances.records[1];
    REQUIRE(first.id == secondId);
    REQUIRE(second.id == firstId);
    REQUIRE(first.lastValidState == secondState);
    REQUIRE(second.lastValidState == firstState);
    REQUIRE(first.bypassed);
    REQUIRE(first.description.deprecatedUid == original.deprecatedUid);
    REQUIRE(first.originalIdentity == second.originalIdentity);
    REQUIRE(first.legacyDescription != second.legacyDescription);

    PluginInstances reloaded;
    REQUIRE(reloaded.deserialize(*instances.serialize(9)));
    REQUIRE(reloaded.records.size() == 2);
    REQUIRE(reloaded.records[0].id == first.id);
    REQUIRE(reloaded.records[0].lastValidState == first.lastValidState);

    instances.migrate(legacy, settings, {original});
    REQUIRE(instances.records.size() == 2);
    REQUIRE(instances.records[0].id == secondId);
}

TEST_CASE("Ambiguous identities and states remain recoverable", "[instances]")
{
    const auto original = plugin(0);
    auto unknown = original;
    ++unknown.deprecatedUid;
    PropertySet settings;
    const auto exact = PluginInstances::legacyKey("state", unknown);
    settings.setValue(exact, "not valid base64 !");

    XmlElement legacy("KNOWNPLUGINS");
    legacy.addChildElement(unknown.createXml().release());

    PluginInstances instances;
    instances.migrate(legacy, settings, {original});
    const auto& record = instances.records.front();
    REQUIRE(!record.identityResolved);
    REQUIRE(record.description.deprecatedUid == unknown.deprecatedUid);
    REQUIRE(record.recoveryState == settings.getValue(exact));
    REQUIRE(!record.stateCaptureAllowed);
    REQUIRE(settings.containsKey(exact));
}

TEST_CASE("Identity is independent of metadata and installed sort order", "[instances]")
{
    const auto original = plugin();
    auto changed = original;
    changed.name = "New display name";
    changed.version = "9";
    changed.deprecatedUid++;
    REQUIRE(knownPluginId(original) == knownPluginId(changed));

    changed.uniqueId++;
    REQUIRE(knownPluginId(original) != knownPluginId(changed));

    changed = original;
    changed.pluginFormatName = "VST";
    REQUIRE(knownPluginId(original) != knownPluginId(changed));
}

TEST_CASE("Invalid adapter load is transactional and rejects duplicate UUIDs", "[instances]")
{
    PluginInstances instances;
    PluginInstanceRecord record;
    record.id = Uuid().toString();
    record.description = plugin();
    record.originalIdentity = knownPluginId(record.description);
    record.customName = String::fromUTF8("  Voz • 日本語  ");
    instances.records.push_back(record);

    auto xml = instances.serialize();
    xml->addChildElement(new XmlElement(*xml->getFirstChildElement()));
    REQUIRE(!instances.deserialize(*xml));
    REQUIRE(instances.records.size() == 1);

    xml = instances.serialize();
    xml->setAttribute("version", 99);
    REQUIRE(!instances.deserialize(*xml));
    REQUIRE(instances.records.front().id == record.id);
}

TEST_CASE("Custom names count Unicode code points and reject multiline input", "[instances]")
{
    String normalized;
    REQUIRE(normalizeInstanceName(String::fromUTF8("  Voz • 日本語 🎵  "), normalized));
    REQUIRE(normalized == String::fromUTF8("Voz • 日本語 🎵"));
    REQUIRE(normalizeInstanceName("   ", normalized));
    REQUIRE(normalized.isEmpty());
    REQUIRE(normalizeInstanceName(String::repeatedString(String::fromUTF8("🎵"), 128), normalized));
    REQUIRE(!normalizeInstanceName(String::repeatedString("x", 129), normalized));
    for (const auto& bad : {String("a\nb"), String("a\rb"), String::fromUTF8("a\xe2\x80\xa8" "b"), String("a\tb")})
        REQUIRE(!normalizeInstanceName(bad, normalized));
}

TEST_CASE("Catalogue aliases survive persistence and seed independent instances", "[instances]")
{
    PropertySet settings;
    const auto original = plugin();
    const auto identity = knownPluginId(original);
    const auto alias = String::fromUTF8("  Voz \xe2\x80\xa2 \xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e  ");
    REQUIRE(setKnownPluginCustomName(settings, original, alias));

    PropertySet reopened;
    reopened.restoreFromXml(*settings.createXml("SETTINGS"));
    auto updatedMetadata = original;
    updatedMetadata.version = "2";
    updatedMetadata.name = "Vendor renamed effect";
    REQUIRE(knownPluginCustomName(reopened, updatedMetadata) == alias.trim());

    auto first = newKnownPluginInstance(reopened, original);
    auto second = newKnownPluginInstance(reopened, original);
    REQUIRE(first.id != second.id);
    REQUIRE(first.displayName() == alias.trim());
    REQUIRE(first.originalIdentity == identity);
    REQUIRE(first.description.name == original.name);
    REQUIRE(second.description.name == original.name);

    REQUIRE(!setKnownPluginCustomName(reopened, original, "bad\nname"));
    REQUIRE(knownPluginCustomName(reopened, original) == alias.trim());
    REQUIRE(knownPluginCustomName(reopened, plugin(999)).isEmpty());

    REQUIRE(setKnownPluginCustomName(reopened, original, original.name));
    REQUIRE(knownPluginCustomName(reopened, original).isEmpty());
    REQUIRE(first.displayName() == alias.trim());
    REQUIRE(newKnownPluginInstance(reopened, original).displayName() == original.name);
}

TEST_CASE("Visual colors survive list and graph persistence without changing routing", "[instances][routing]")
{
    PluginInstances session;
    PluginInstanceRecord record;
    record.id = Uuid().toString();
    record.description = plugin();
    record.originalIdentity = knownPluginId(record.description);
    record.cardColor = "#FF10B981";
    session.records.push_back(record);

    PluginInstances restored;
    REQUIRE(restored.deserialize(*session.serialize()));
    REQUIRE(restored.records[0].cardColor == record.cardColor);

    auto graph = RoutingGraph::empty(2, 2);
    graph.nodes[0].cardColor = "#803C83F6";
    graph.nodes[0].outputColors.getDynamicObject()->setProperty("0", "#FFFF0000");
    graph.nodes[1].inputColors.getDynamicObject()->setProperty("0", "#FF0000FF");

    RoutingGraph roundtrip;
    String error;
    REQUIRE(RoutingGraph::parse(graph.json(), roundtrip, error));
    REQUIRE(roundtrip.nodes[0].cardColor == graph.nodes[0].cardColor);
    REQUIRE(roundtrip.nodes[0].outputColors["0"].toString() == "#FFFF0000");

    auto bad = graph.json();
    bad["nodes"].getArray()->getReference(0).getDynamicObject()->setProperty("cardColor", "not a color");
    REQUIRE(!RoutingGraph::parse(bad, roundtrip, error));

    bad = graph.json();
    bad["nodes"].getArray()->getReference(0)["outputColors"].getDynamicObject()->setProperty("999", "#FFFFFFFF");
    REQUIRE(!RoutingGraph::parse(bad, roundtrip, error));
}

TEST_CASE("Mixer pair edits preserve surviving wires and metadata", "[instances][routing]")
{
    auto graph = RoutingGraph::empty(2, 2);
    RouteNode mixer;
    mixer.id = "mix";
    mixer.kind = "mixer";
    mixer.inputs = 8;
    mixer.outputs = 2;
    mixer.inputColors.getDynamicObject()->setProperty("6", "#FF123456");
    mixer.inputAliases.getDynamicObject()->setProperty("6:2", "Keep this pair");
    mixer.gains[3] = 0.25f;
    graph.nodes.push_back(mixer);
    graph.edges.push_back({"keep-in", "audio-in", "mix", 0, 6, 2, 2});
    graph.edges.push_back({"remove-in", "audio-in", "mix", 0, 2, 2, 2});
    graph.edges.push_back({"keep-out", "mix", "audio-out", 0, 0, 2, 2});

    REQUIRE(graph.editMixerPair("mix", false, 1).isEmpty());
    const auto* updated = graph.find("mix");
    REQUIRE(updated != nullptr);
    REQUIRE(updated->inputs == 6);
    REQUIRE(updated->gains.size() == 3);
    REQUIRE(updated->gains[2] == 0.25f);
    REQUIRE(updated->inputColors["4"].toString() == "#FF123456");
    REQUIRE(updated->inputAliases["4:2"].toString() == "Keep this pair");
    REQUIRE(graph.edges.size() == 2);
    REQUIRE(graph.edges[0].input == 4);
    REQUIRE(graph.validate().isEmpty());

    REQUIRE(graph.editMixerPair("mix", true).isEmpty());
    REQUIRE(graph.find("mix")->outputs == 4);
    REQUIRE(graph.editMixerPair("mix", true, 0).isEmpty());
    REQUIRE(graph.edges.size() == 1);
    REQUIRE(graph.editMixerPair("mix", true, 0).isNotEmpty());
    REQUIRE(graph.editMixerPair("audio-in", true).isNotEmpty());

    RoutingGraph restored;
    String error;
    REQUIRE(RoutingGraph::parse(graph.json(), restored, error));
    while (graph.find("mix")->inputs < 256)
        REQUIRE(graph.editMixerPair("mix", false).isEmpty());
    REQUIRE(graph.editMixerPair("mix", false).isNotEmpty());
    REQUIRE(graph.editMixerPair("mix", false, 2147483647).isNotEmpty());
}

TEST_CASE("Aggregate capture limit keeps previous state before encoding", "[instances]")
{
    PluginInstanceRecord record;
    record.lastValidState = "previous state";
    const bool captured = capturePluginState(record, [](juce::MemoryBlock& block) { block.setSize(2048, true); }, 1024);
    REQUIRE(!captured);
    REQUIRE(record.lastValidState == "previous state");
}

TEST_CASE("Isolation persists by instance and is not silently accepted by older session schemas", "[instances][session]")
{
    PropertySet settings;
    PluginInstances session;
    session.records.push_back(newKnownPluginInstance(settings, plugin()));
    const auto original = session.serialize();
    REQUIRE(original->getIntAttribute("version") == 1);

    PluginInstances migrated;
    REQUIRE(migrated.deserialize(*original));
    REQUIRE(!migrated.records[0].isolated);

    session.records[0].isolated = true;
    const auto isolated = session.serialize();
    REQUIRE(isolated->getIntAttribute("version") == 2);
    REQUIRE(migrated.deserialize(*isolated));
    REQUIRE(migrated.records[0].isolated);
    REQUIRE(migrated.records[0].id == session.records[0].id);
}

TEST_CASE("Tray flattens chain dependencies without changing list order", "[instances][routing]")
{
    PluginInstances session;
    session.mode = "chain";
    session.graph = RoutingGraph::empty(2, 2);
    session.graph.edges.clear();
    for (const auto* id : {"c", "b", "a", "unavailable"})
    {
        PluginInstanceRecord r;
        r.id = id;
        session.records.push_back(r);
    }
    for (const auto* id : {"c", "b", "a"})
    {
        RouteNode n;
        n.id = id;
        session.graph.nodes.push_back(n);
    }
    RouteNode mixer;
    mixer.id = "mix";
    mixer.kind = "mixer";
    mixer.inputs = 8;
    session.graph.nodes.push_back(mixer);
    session.graph.edges = {
        {"in", "audio-in", "a", 0, 0, 2, 2},
        {"ab", "a", "b", 0, 0, 2, 2},
        {"ac", "a", "c", 0, 0, 2, 2},
        {"bm", "b", "mix", 0, 0, 2, 2},
        {"cm", "c", "mix", 0, 2, 2, 2},
        {"out", "mix", "audio-out", 0, 0, 2, 2}
    };
    REQUIRE(session.graph.validate().isEmpty());
    REQUIRE(session.processingOrder() == std::vector<size_t>{2, 1, 0, 3});

    session.graph.find("a")->x = 1400;
    session.graph.find("b")->x = -800;
    REQUIRE(session.processingOrder() == std::vector<size_t>{2, 1, 0, 3});

    session.mode = "list";
    REQUIRE(session.processingOrder() == std::vector<size_t>{0, 1, 2, 3});
}

TEST_CASE("Channel configurations require a compatible host and survive persistence", "[instances][session]")
{
    PropertySet settings;
    PluginInstances session;
    session.records.push_back(newKnownPluginInstance(settings, plugin()));
    AudioProcessor::BusesLayout layout;
    layout.inputBuses.add(AudioChannelSet::stereo());
    layout.inputBuses.add(AudioChannelSet::disabled());
    layout.outputBuses.add(AudioChannelSet::mono());
    session.records[0].busLayout = pluginBuses::encode(layout);

    const auto xml = session.serialize();
    REQUIRE(xml->getIntAttribute("version") == 3);

    PluginInstances read;
    REQUIRE(read.deserialize(*xml));
    AudioProcessor::BusesLayout decoded;
    REQUIRE(pluginBuses::decode(read.records[0].busLayout, decoded));
    REQUIRE(decoded == layout);

    xml->getChildByName("INSTANCE")->getChildByName("BUSES")->deleteAllTextElements();
    REQUIRE(!read.deserialize(*xml));
    REQUIRE(read.records.size() == 1);
}
