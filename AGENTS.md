# Repository Guidelines

## Project Structure

- `Source/` contains the JUCE host, audio engine, tray, named-pipe IPC, scanner, plugin worker, and updater.
- `WinUI/LightHostModern.WinUI/` contains the WinUI 3 shell, C++/WinRT and XAML views, `Assets/`, and JSON catalogues in `Locales/`. Host icons live in `Icon/`.
- `Tests/` contains native regression executables, fixtures, and PowerShell integration scripts. `WinUI/ui-tests-*.ps1` covers UI workflows. `Utilities/` holds build and packaging scripts, `ThirdParty/` holds compatibility shims and notices, and `docs/` holds architecture and release documentation.

## Build and Run

Run from the repository root in PowerShell. Use Visual Studio 2022 with the x64 C++ and WinUI/XAML tools, CMake 3.22+, and Windows SDKs 10.0.22621.0 and 10.0.26100.0. See [Build and release](docs/build-and-release.md).

- `powershell -NoProfile -ExecutionPolicy Bypass -File ".\Utilities\Build Windows.ps1"` builds the host, UI, and regression executables in Release by default.
- `& '.\Utilities\Build UI.ps1'` builds the shell separately.
- `& '.\Utilities\Build Dev.ps1'` stages a runnable portable. Launch `LightHostModern.exe` from the new `dev-test/LightHostModern-build-NNNN/` folder.

## Coding Style

Use C++17 for the host and C++20 for WinUI. Match surrounding indentation. Tabs and four-space indentation both appear in native sources, while WinUI XAML generally uses four spaces. Follow existing PascalCase type names and lower camelCase function names. Preserve locale keys and placeholders such as `{0}`. Keep allocations, locks, and I/O out of realtime audio callbacks.

## Testing

After a full Release build, run `ctest --test-dir out/build/windows-vs2022 -C Release --output-on-failure`. Use `-L unit` for unit tests and `-L integration` for isolated host integration tests. Opt-in Catch2 tests run through `out/build/windows-vs2022/Release/LightHostModernIntegrationTests.exe` with a tag such as `[.hardware]`, `[.package]`, `[.real-plugin]`, or `[.benchmark]`; see [Build and release](docs/build-and-release.md) for inputs and narrower filters. Hardware tests require suitable audio devices. Follow the `*Tests.cpp` pattern for native regressions, register them in `CMakeLists.txt`, and cover the changed behavior. Run `& '.\Tests\CheckPowerShellSyntax.ps1'` after editing scripts. For host integration changes, run the relevant CTest integration cases. Run the relevant remaining PowerShell UI or orchestration suite with an isolated test profile for those changes. WinUI automation uses `winapp ui`.

## Commits and Pull Requests

Use short, imperative commit subjects, as in “Improve plugin scanning, diagnostics and UI lifecycle.” In pull requests, describe the behavior change, link related issues when available, list the checks run, and include screenshots for visible UI changes.
