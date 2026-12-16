#pragma once

#include <juce_audio_processors_headless/juce_audio_processors_headless.h>
#include <filesystem>
#include <ostream>

namespace lightHostModern::tests::fixtures
{
juce::PluginDescription makeTestPluginDescription(int uid = 42);

int writeUiFixture(const juce::File& destination,
                   int count,
                   bool loadedFixture = false,
                   const juce::File& processorCache = {},
                   bool legacyLoadedFixture = false);

bool writeLegacyFixture(const juce::File& destination);

int markSessionFailed(const juce::File& settingsFile);

int verifyConfiguredManifest(const std::filesystem::path& operationDirectory,
                             std::ostream& out,
                             std::ostream& err);

int verifyPortablePackage(const std::filesystem::path& zipPath,
                          std::ostream& out,
                          std::ostream& err);

int runRealScan(const juce::File& scannerExecutable,
                const juce::File& modulesDirectory,
                const juce::String& format,
                int expectedCount,
                std::ostream& out,
                std::ostream& err);
}
