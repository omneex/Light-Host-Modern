#include "TestFixtures.h"
#include <iostream>
#include <string>

int wmain(int argc, wchar_t** argv)
{
    using namespace lightHostModern::tests::fixtures;

    if (argc < 2)
    {
        std::cerr << "Missing test tool command\n";
        return 2;
    }

    const std::wstring command = argv[1];
    if (command == L"--write-ui-fixture")
    {
        if (argc != 4)
            return 2;
        return writeUiFixture(juce::File(argv[2]), juce::String(argv[3]).getIntValue());
    }
    if (command == L"--write-loaded-ui-fixture")
    {
        if (argc != 5)
            return 2;
        return writeUiFixture(juce::File(argv[2]), juce::String(argv[3]).getIntValue(), true, juce::File(argv[4]), false);
    }
    if (command == L"--write-legacy-loaded-ui-fixture")
    {
        if (argc != 5)
            return 2;
        return writeUiFixture(juce::File(argv[2]), juce::String(argv[3]).getIntValue(), true, juce::File(argv[4]), true);
    }
    if (command == L"--write-legacy-fixture")
    {
        if (argc != 3)
            return 2;
        return writeLegacyFixture(juce::File(argv[2])) ? 0 : 1;
    }
    if (command == L"--mark-session-failed")
    {
        if (argc != 3)
            return 2;
        return markSessionFailed(juce::File(argv[2]));
    }
    if (command == L"--verify-configured-manifest")
    {
        if (argc != 3)
        {
            std::cerr << "invalid_arguments\n";
            return 1;
        }
        return verifyConfiguredManifest(std::filesystem::path(argv[2]), std::cout, std::cerr);
    }
    if (command == L"--verify-portable-package")
    {
        if (argc != 3)
            return 2;
        return verifyPortablePackage(std::filesystem::path(argv[2]), std::cout, std::cerr);
    }
    if (command == L"--real-scan")
    {
        if (argc != 6)
            return 2;
        return runRealScan(juce::File(argv[2]),
                           juce::File(argv[3]),
                           juce::String(argv[4]),
                           juce::String(argv[5]).getIntValue(),
                           std::cout,
                           std::cerr);
    }

    std::cerr << "Unknown test tool command\n";
    return 2;
}
