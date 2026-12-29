#include "ScanProcess.h"
#include "ScannerProtocol.h"
#include "PluginIdentity.h"
#include "PluginInstances.h"
#include <shellapi.h>

using namespace juce;

int main()
{
    int count = 0;
    auto** arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!arguments || count != 3)
    {
        if (arguments)
            LocalFree(arguments);
        return 2;
    }

    auto request = XmlDocument::parse(File(String(arguments[1])));
    const File output{String(arguments[2])};
    LocalFree(arguments);
    if (!request)
        return 2;

    if (request->getStringAttribute("mode") == "enumerate")
    {
        return lightHostModern::scan::enumerate(*request, output, [](const String& root) {
            if (root.contains("enum-hang"))
                Sleep(INFINITE);
            return root.contains("denied-fixture") ? String("access_denied") : String();
        });
    }

    const auto path = request->getStringAttribute("path");
    const auto mode = request->getStringAttribute("mode");
    if (mode == "verify")
        return 0;

    int onlyClass = -1;
    if (path.contains("isolated") && mode == "class")
    {
        const auto* plugin = request->getChildByName("PLUGIN");
        if (!plugin)
            return 3;
        onlyClass = plugin->getStringAttribute("uniqueId").getHexValue32() - 1;
        const auto calls = File(path + ".calls" + String(onlyClass));
        calls.replaceWithText(String(calls.loadFileAsString().getIntValue() + 1));
        if (!File(path + ".allow").existsAsFile())
        {
            if (onlyClass == 1)
            {
                TerminateProcess(GetCurrentProcess(), 44);
                return 44;
            }
            if (onlyClass == 2)
                Sleep(INFINITE);
        }
    }

    if (path.contains("hang"))
    {
        Sleep(INFINITE);
        return 3;
    }
    if (path.contains("crash"))
    {
        TerminateProcess(GetCurrentProcess(), 44);
        return 44;
    }

    XmlElement response("SCAN");
    response.setAttribute("version", lightHostModern::scan::scannerProtocolVersion);
    response.setAttribute("mode", "probe");
    response.setAttribute("fingerprint", request->getStringAttribute("fingerprint"));
    response.setAttribute("id", path.contains("bad") ? "incorrect" : request->getStringAttribute("id"));
    response.setAttribute("path", path);
    const auto format = request->getStringAttribute("format");
    response.setAttribute("format", format);
    if (path.contains("isolated") && mode != "class")
        response.setAttribute("catalog", true);

    const int pluginCount = path.contains("isolated") ? 4 : path.contains("multi") ? 2 : 1;
    for (int i = 0; i < pluginCount; ++i)
    {
        if (onlyClass >= 0 && i != onlyClass)
            continue;
        PluginDescription plugin;
        plugin.name = "Simulated plugin " + String(i);
        plugin.pluginFormatName = format;
        plugin.fileOrIdentifier = path;
        if (format == "VST3")
            plugin.fileOrIdentifier = File(path).getChildFile("Contents/x86_64-win/module.vst3").getFullPathName();
        if (path.contains("outside"))
            plugin.fileOrIdentifier = File(path).getSiblingFile("test-bundle.vst3/Contents/x86_64-win/module.vst3").getFullPathName();
        plugin.uniqueId = i + 1;
        plugin.deprecatedUid = i + 1;
        plugin.numInputChannels = plugin.numOutputChannels = 2;
        auto* entry = response.createNewChildElement("ENTRY");
        entry->setAttribute("knownId", lightHostModern::knownPluginId(plugin));
        entry->setAttribute("verifiedMetadata", "verified");
        entry->setAttribute("declaredMetadata", "unavailable");
        if (path.contains("partial") && i == 1)
            entry->setAttribute("error", "identity_changed");
        entry->addChildElement(plugin.createXml().release());
        for (const auto* direction : {"input", "output"})
        {
            auto* bus = entry->createNewChildElement("BUS");
            bus->setAttribute("direction", direction);
            bus->setAttribute("name", "Main");
            bus->setAttribute("channels", 2);
            bus->setAttribute("defaultChannels", 2);
            bus->setAttribute("main", true);
            bus->setAttribute("enabled", true);
            bus->setAttribute("layout", "Stereo");
        }
    }
    return response.writeTo(output) ? 0 : 4;
}
