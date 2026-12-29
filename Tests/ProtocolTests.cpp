#include "IpcProtocol.h"
#include "PluginInstanceId.h"
#include <catch2/catch_test_macros.hpp>

using namespace lightHostModern::ipc;

TEST_CASE("IPC protocol enforces strict request schemas, Unicode preservation, and structured errors", "[protocol][unit]")
{
    const auto parse = [](const char* command, const char* args) {
        return parseRequest(juce::String("{\"version\":") + juce::String(protocolVersion)
            + ",\"id\":\"test\",\"command\":\"" + command + "\",\"args\":" + args + "}");
    };

    REQUIRE(static_cast<bool>(parse("snapshot", "[]")));
    REQUIRE(static_cast<bool>(parse("set-global-mute", "[true]")));
    REQUIRE(static_cast<bool>(parse("set-global-bypass", "[false]")));
    REQUIRE_FALSE(parse("set-global-mute", "[1]"));
    REQUIRE(static_cast<bool>(parse("remove-plugin", "[\"0123456789abcdef0123456789abcdef\"]")));
    REQUIRE_FALSE(parse("remove-plugin", "[0]"));
    REQUIRE(static_cast<bool>(parse("swap-plugin-with", "[\"first\",\"second\"]")));
    REQUIRE_FALSE(parse("swap-plugin-with", "[\"first\",1]"));
    REQUIRE(static_cast<bool>(parse("set-input-channel", "[31,true]")));
    REQUIRE_FALSE(parse("set-input-channel", "[31,1]"));
    REQUIRE_FALSE(parse("set-buffer-size", "[\"64\"]"));
    REQUIRE(static_cast<bool>(parse("remove-known-plugin", "[\"stable-class-id\"]")));
    REQUIRE_FALSE(parse("remove-known-plugin", "[0]"));
    REQUIRE(static_cast<bool>(parse("plugin-scan-failures", R"([{"scanId":"scan","revision":4,"offset":100,"limit":100}])")));
    REQUIRE_FALSE(parse("plugin-scan-failures", R"(["scan",100])"));
    REQUIRE(static_cast<bool>(parse("retry-plugin-scan-selection", R"([{"scanId":"scan","revision":4,"ids":["failure"]}])")));
    REQUIRE_FALSE(parse("remove-plugin", "[2147483648]"));
    REQUIRE_FALSE(parse("remove-plugin", "[0.5]"));
    REQUIRE_FALSE(parse("quit-host", "[0]"));
    REQUIRE_FALSE(parse("undefined-command", "[]"));

    const auto text = parse("scan-plugin-path", R"(["C:\\Plugins\\\u65e5\u672c [x] {y} : \"z\""])");
    REQUIRE(static_cast<bool>(text));
    REQUIRE(text.args[0].toString().contains(juce::String::fromUTF8(u8"\u65e5\u672c")));

    auto incompatible = parseRequest(R"({"version":1,"id":"test","command":"snapshot","args":[]})");
    REQUIRE(incompatible.errorCode == "incompatible_version");
    REQUIRE_FALSE(parseRequest("remove-plugin:0"));
    REQUIRE_FALSE(parseRequest("{invalid"));

    const auto response = juce::JSON::parse(errorResponse(incompatible));
    REQUIRE(response["id"].toString() == "test");
    REQUIRE(response["error"]["code"].toString() == "incompatible_version");
}

TEST_CASE("Bounded JSON and XML parsers reject excessive depth, DTDs, oversize inputs, and truncation", "[protocol][unit]")
{
    const auto deep = juce::String::repeatedString("[", 50000) + "0" + juce::String::repeatedString("]", 50000);
    REQUIRE_FALSE(parseRequest(deep));
    const char* quotedJson = R"({"text":"[ { \" ] }","a":[[]]})";
    REQUIRE(lightHostModern::boundedJson(quotedJson));
    REQUIRE_FALSE(lightHostModern::boundedJson("{[}]"));

    REQUIRE_FALSE(lightHostModern::parseBoundedXml(
        juce::String::repeatedString("<a>", 50000) + juce::String::repeatedString("</a>", 50000)));
    REQUIRE_FALSE(lightHostModern::parseBoundedXml(juce::String("<!DOCTYPE a [<!ENTITY x 'expanded'>]><a>&x;</a>")));
    REQUIRE(bool(lightHostModern::parseBoundedXml(
        juce::String("<?xml version=\"1.0\"?><a label=\"&lt;x&gt;\"><!-- <ignored> --><![CDATA[<ignored>]]><b/></a>"))));
    REQUIRE_FALSE(lightHostModern::parseBoundedXml(juce::String("<a><b/></a>"), 8));
    REQUIRE_FALSE(lightHostModern::parseBoundedXml(juce::String("<a><b><c/></b></a>"), 128, 1));
    REQUIRE_FALSE(lightHostModern::parseBoundedXml(juce::String("<a><b/><c/></a>"), 128, 8, 3));
    REQUIRE_FALSE(lightHostModern::parseBoundedXml(juce::String("<a><![CDATA[truncated")));
    REQUIRE_FALSE(lightHostModern::parseBoundedXml(juce::String("<a><b>")));
}

TEST_CASE("Plugin state validation rejects malformed lengths and round-trips JUCE base64 payloads", "[protocol][unit]")
{
    size_t bytes = 0;
    for (const auto* invalid : {"2147483647.A", "-1.A", "99999999999999.A", "4.A", "1.AA!", "0.A", "."})
    {
        CAPTURE(invalid);
        REQUIRE_FALSE(lightHostModern::validPluginState(invalid, bytes));
    }

    for (int length : {0, 1, 2, 3, 64, 65537})
    {
        CAPTURE(length);
        juce::MemoryBlock original(static_cast<size_t>(length), true), decoded;
        for (int n = 0; n < length; ++n)
            static_cast<unsigned char*>(original.getData())[n] = static_cast<unsigned char>(n);
        REQUIRE(lightHostModern::decodePluginState(original.toBase64Encoding(), decoded));
        REQUIRE(decoded == original);
    }
}

TEST_CASE("Plugin instance IDs remain unique, survive restart reordering, repair collisions, and keep legacy state", "[protocol][unit]")
{
    juce::PropertySet settings;
    settings.setValue("legacy-state-first", "distinct-state-a");
    settings.setValue("legacy-state-second", "distinct-state-b");

    juce::StringArray assigned;
    const auto first = ensurePluginInstanceId(settings, "instance-first", assigned);
    const auto second = ensurePluginInstanceId(settings, "instance-second", assigned);
    REQUIRE(first != second);
    REQUIRE(first.length() == 32);

    auto saved = settings.createXml("SESSION");
    juce::PropertySet restarted;
    restarted.restoreFromXml(*saved);
    assigned.clear();
    REQUIRE(ensurePluginInstanceId(restarted, "instance-second", assigned) == second);
    REQUIRE(ensurePluginInstanceId(restarted, "instance-first", assigned) == first);

    restarted.setValue("instance-collision", first);
    REQUIRE(ensurePluginInstanceId(restarted, "instance-collision", assigned) != first);
    REQUIRE(restarted.getValue("legacy-state-first") == "distinct-state-a");
    REQUIRE(restarted.getValue("legacy-state-second") == "distinct-state-b");
}
