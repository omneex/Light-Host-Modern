# LightHostModern Catch2 & Integration Test Migration Plan

This branch (`test/adopt-catch2`) starts from `main` at `0ffdf65` and defines the migration plan to:

1. Adopt **Catch2 v3** across all 27 native C++ test targets in `Tests/*Tests.cpp`.
2. Build a shared Win32 process + named-pipe integration harness (`Tests/Harness/`) and migrate all eligible PowerShell host/IPC integration scripts (`Tests/*.ps1` and `WinUI/host-integration-tests.ps1`) into Catch2.
3. Explicitly bound the remaining PowerShell UI automation, installer/signing, and orchestrator scripts (with a recommended follow-up path for WinUI UI tests).

---

## 1. Overview & Goals

- **Standardized native assertions & structure:** Replace ad-hoc `require(...)` helpers and `Tests/ScenarioRunner.h` with Catch2 `TEST_CASE`, `SECTION`, `REQUIRE`, `CHECK`, `INFO`, and `REQUIRE_THROWS_*`.
- **Granular CTest discovery & labels:** Use `catch_discover_tests(...)` so individual test cases appear in `ctest` and Visual Studio Test Explorer, tagged by CTest labels (`unit`, `integration`) and Catch2 hidden tags (`[.hardware]`, `[.package]`, `[.real-plugin]`, `[.benchmark]`) for opt-in suites.
- **Type-safe integration testing:** Replace duplicated JSON/named-pipe boilerplate in `Tests/HostProtocol.ps1` with a reusable C++ harness sharing the repository's protocol definitions and fixture writers.
- **Keep incompatible layers out of C++:** WinUI 3 UI Automation (`UIAutomationClient` / `winapp ui`), MSI/WiX/Authenticode signing tests, and release VM orchestrators remain outside Catch2 (see [Section 5](#5-part-c-powershell-script-classification--migration-plan)).

---

## 2. Phase 0: Catch2 v3 Dependency & CMake Infrastructure

### 2.1 Dependency Resolution

Match the existing dependency pattern in `CMakeLists.txt` and `Utilities/Build Environment.ps1`:

- Under `if(BUILD_TESTING)` in `CMakeLists.txt`, add:
  ```cmake
  set(LIGHTHOST_CATCH2_DIR "" CACHE PATH "Optional local Catch2 checkout")
  ```
- When `LIGHTHOST_CATCH2_DIR` is provided, use `add_subdirectory("${LIGHTHOST_CATCH2_DIR}" "${CMAKE_BINARY_DIR}/Catch2")`.
- Otherwise, use `FetchContent_Declare(Catch2 ...)` pinned to an explicit Catch2 v3 release commit/hash (e.g., `v3.8.1` via pinned `GIT_TAG` commit SHA or archive `URL` + `URL_HASH SHA256=...`) with:
  - `CATCH_BUILD_TESTING=OFF`
  - `CATCH_INSTALL_DOCS=OFF`
  - `CATCH_INSTALL_EXTRAS=OFF`
- Register `@('LIGHTHOST_CATCH2_DIR', 'catch2-3.8.1', 'CMakeLists.txt')` in `Get-LocalDependencyArguments` inside `Utilities/Build Environment.ps1` so local `out/deps/catch2-3.8.1` caches work offline just like JUCE, VST3, ASIO, and Xaymar VST2 headers.
- **Licensing note:** Catch2 is licensed under **BSL-1.0** and is test-only (never linked into shipping binaries: `LightHostModern`, `LightHostModernScanner`, `LightHostModernWorker`, `LightHostModernUpdateHelper`, `LightHostModernLauncher`, `LightHostModernInstallerActions`, or `LightHostModernWinUI`). Update `docs/build-and-release.md` when Phase 0 lands.

### 2.2 CMake & CTest Integration

- Add `include(Catch)` in `CMakeLists.txt` under `if(BUILD_TESTING)`.
- Replace bare `add_test(...)` calls on Catch2 executables with:
  ```cmake
  catch_discover_tests(<target>
      DISCOVERY_MODE PRE_TEST
      PROPERTIES LABELS "<unit|integration>" TIMEOUT <seconds>)
  ```
  `DISCOVERY_MODE PRE_TEST` ensures Visual Studio 2022 multi-config builds (`-C Release` / `-C Debug`) discover test cases at `ctest` time without executing binaries during the MSBuild/CMake build step.
- Standardize CTest labels:
  - `unit`: fast, self-contained in-process/worker-fixture tests (`ctest -L unit`).
  - `integration`: headless out-of-process `LightHostModern.exe` tests (`ctest -L integration`).

### 2.3 Build & Target Isolation Guardrails

- **Realtime allocation audit isolation:** `Tests/RealtimeTests.cpp` and `Tests/IsolatedPluginTests.cpp` link `Source/RealtimeAllocationAudit.cpp`. Keep these in dedicated executables so allocation hooks never affect unrelated test targets.
- **C++17 vs C++20 / C++/WinRT boundary:** `Tests/WinUiTransportTests.cpp`, `Tests/LateTransportTests.cpp`, and `Tests/UpdateHelperAuthorityTests.cpp` compile with `CXX_STANDARD 20`, `/utf-8`, `windowsapp`, and `${LIGHTHOST_CPPWINRT_INCLUDE_DIR}`. Keep them separate from C++17 JUCE targets and verify on MSVC v143 that Catch2 v3 links cleanly across both standards (or compile a dedicated C++20 Catch2 target/object if ABI/macro flags diverge).
- **Windows header macros:** Ensure `NOMINMAX` is defined consistently before `<windows.h>` and Catch2 headers on all Win32 test targets.

---

## 3. Part A: Migrating All 27 Existing `Tests/*Tests.cpp` Targets

### 3.1 Full Target Inventory

| Phase | Source File | Current CMake Target | Current CTest Name | Key Traits / Migration Notes |
| --- | --- | --- | --- | --- |
| A1 | `Tests/CallbackMeasurementTests.cpp` | `LightHostModernCallbackMeasurementTests` | `callback-performance-measurement` | Standalone C++17 |
| A1 | `Tests/MeterTests.cpp` | `LightHostModernMeterTests` | `audio-rms-peak-and-clipping` | Standalone C++17 |
| A1 | `Tests/RuntimeProfileTests.cpp` | `LightHostModernRuntimeProfileTests` | `runtime-profile-isolation` | Uses `ScenarioRunner.h`; argv test only |
| A1 | `Tests/OperationRegistryTests.cpp` | `LightHostModernOperationRegistryTests` | `ipc-operation-retention` | Uses `ScenarioRunner.h` |
| A1 | `Tests/IpcTests.cpp` | `LightHostModernIpcTests` | `ipc-lifetime-and-transport` | Standalone C++17 |
| A1 | `Tests/LegacyMigrationTests.cpp` | `LightHostModernLegacyMigrationTests` | `legacy-cleanup-boundaries` | Links `juce::juce_core` |
| A2 | `Tests/PreferenceMigrationTests.cpp` | `LightHostModernPreferenceMigrationTests` | `product-preference-migration` | Links `juce::juce_data_structures`, `juce::juce_cryptography` |
| A2 | `Tests/ProtocolTests.cpp` | `LightHostModernProtocolTests` | `ipc-versioned-protocol` | Links `juce::juce_core` |
| A2 | `Tests/StateSyncTests.cpp` | `LightHostModernStateSyncTests` | `state-events-and-immutable-snapshots` | Links `juce::juce_core` |
| A2 | `Tests/DevicePolicyTests.cpp` | `LightHostModernDevicePolicyTests` | `device-creation-policy` | Links `juce::juce_audio_devices` |
| A2 | `Tests/DeviceRecoveryTests.cpp` | `LightHostModernDeviceRecoveryTests` | `device-recovery-scenarios` | Uses `ScenarioRunner.h`, `Source/DeviceController.cpp` |
| A2 | `Tests/RealtimeTests.cpp` | `LightHostModernRealtimeTests` | `realtime-channels-segments-and-bypass` | Uses `PluginBusScenarios.h`; links `RealtimeAllocationAudit.cpp` |
| A2 | `Tests/PluginAutosaveTests.cpp` | `LightHostModernPluginAutosaveTests` | `plugin-autosave-during-playback` | Uses `ScenarioRunner.h`, `LightHostModernCore` |
| A3 | `Tests/WinUiTransportTests.cpp` | `LightHostModernWinUiTransportTests` | `winui-json-and-async-transport` | C++20 / WinRT; uses `WinUiStateScenarios.h`, `UiCoordinationScenarios.h` |
| A3 | `Tests/LateTransportTests.cpp` | `LightHostModernLateTransportTests` | `winui-late-operation-reconciliation` | C++20 / WinRT; optional live-pipe diagnostic arg |
| A4 | `Tests/PluginInstanceTests.cpp` | `LightHostModernPluginInstanceTests` | `plugin-instance-identity-and-legacy-adapter` | Exports `--write-*-fixture` CLI modes used by `.ps1` scripts |
| A4 | `Tests/SessionPersistenceTests.cpp` | `LightHostModernSessionTests` | `session-atomic-persistence-and-recovery` | Exports `--mark-session-failed` CLI mode used by `.ps1` script |
| A4 | `Tests/UpdateTests.cpp` | `LightHostModernUpdateTests` | `update-streaming-validation-and-application` | Exports `--verify-configured-manifest` + `--background-release` |
| A4 | `Tests/ScanCacheJournalTests.cpp` | `LightHostModernScanCacheTests` | `scanner-cache-journal-recovery` | Has `--hostile-xml` CLI mode |
| A4 | `Tests/ScanControllerTests.cpp` | `LightHostModernScanControllerTests` | `scanner-controller-results` | Has `--real-scan` CLI mode (`Tests/real-plugin-scan.py`) |
| A4 | `Tests/ScanProcessTests.cpp` | `LightHostModernScanProcessTests` | `scanner-process-lifetime` | Self-spawning `wmain` (`hang`, `productive`, `--long-watchdog`) |
| A4 | `Tests/UiProcessLifetimeTests.cpp` | `LightHostModernUiLifetimeTests` | `ui-process-lifetime` | Self-spawning `wmain` (`child <event>`) |
| A4 | `Tests/VerboseLogTests.cpp` | `LightHostModernVerboseLogTests` | `verbose-capture-lifecycle-and-export` | Self-spawning `wmain` (`--writer`) |
| A4 | `Tests/IsolatedPluginTests.cpp` | `LightHostModernIsolatedPluginTests` | `isolated-plugin-crash-hang-and-audio` | Positional worker path + `--capture-regressions`; `RealtimeAllocationAudit.cpp` |
| A4 | `Tests/UpdateHelperAuthorityTests.cpp` | `LightHostModernUpdateHelperAuthorityTests` | `updater-helper-launch-authority` | C++20 / WinRT; receives 5 positional exe paths |
| A5 | `Tests/RealPluginTests.cpp` | `LightHostModernRealPluginTests` | *(none; `EXCLUDE_FROM_ALL`)* | Invoked per-plugin by `Tests/real-plugin-processing.py` |
| A5 | `Tests/IsolatedRealPluginTests.cpp` | `LightHostModernIsolatedRealPluginTests` | *(none; `EXCLUDE_FROM_ALL`)* | Invoked per-plugin by `Tests/IsolatedRealPluginTests.ps1` |

### 3.2 Phased Execution for Part A

- **Phase A1 — Standalone C++17 unit tests (6 files):**
  - Link `Catch2::Catch2WithMain`.
  - Convert inline `require(...)` calls and `scenarios::Runner` blocks into `TEST_CASE` / `SECTION` / `REQUIRE`.
  - Register via `catch_discover_tests(... PROPERTIES LABELS "unit")`.
- **Phase A2 — JUCE & Core unit tests without external CLI callers (7 files):**
  - Link `Catch2::Catch2WithMain`.
  - Provide a shared JUCE test listener/fixture header (`Tests/Harness/JuceTestInit.h` using `Catch::EventListenerBase` or per-suite `ScopedJuceInitialiser_GUI` RAII) where message-manager / GUI initialization is required.
  - Keep `LightHostModernRealtimeTests` in its own executable due to `Source/RealtimeAllocationAudit.cpp`.
- **Phase A3 — C++20 / C++/WinRT transport tests (2 files):**
  - Link `Catch2::Catch2` with a WinRT `Catch::EventListenerBase` (or explicit `main`) calling `winrt::init_apartment(winrt::apartment_type::multi_threaded)` before any test runs.
  - For `Tests/LateTransportTests.cpp`, move the optional interactive live-pipe check behind a custom Catch2 CLI option (`--pipe`) or a small helper binary so `catch_discover_tests` runs cleanly with zero positional arguments.
- **Phase A4 — Dual-purpose CLI fixture writers, self-spawning `wmain` tests, and parameterized targets (10 files):**
  - **Extract shared fixture/verifier utilities (`LightHostModernTestFixturesLib` + `LightHostModernTestTool.exe`):**
    - Currently, `AuditIntegrationSuite.ps1`, `InstanceIntegrationTests.ps1`, `SessionIntegrationTests.ps1`, `StateIntegrationTests.ps1`, `ProfileDigestBenchmark.ps1`, `WinUI/ui-tests-large-lists.ps1`, `WinUI/ui-tests-scanner.ps1`, `PackageInspectionTests.ps1`, `UpdateSigningTests.ps1`, and `Tests/real-plugin-scan.py` invoke C++ test executables directly as CLI tools.
    - Move the fixture writers (`--write-legacy-fixture`, `--write-ui-fixture`, `--write-loaded-ui-fixture`, `--write-legacy-loaded-ui-fixture`, `--mark-session-failed`) and manifest/scan helpers (`--verify-configured-manifest`, `--real-scan`) into `LightHostModernTestFixturesLib` and expose them via a dedicated `LightHostModernTestTool.exe` (and in-process C++ calls from Catch2 integration tests).
    - Update remaining scripts (`WinUI/ui-tests-large-lists.ps1`, `WinUI/ui-tests-scanner.ps1`, `PackageInspectionTests.ps1`, `UpdateSigningTests.ps1`, `Tests/real-plugin-scan.py`) to call `LightHostModernTestTool.exe`.
    - Fold `--background-release` (`Tests/UpdateTests.cpp`) and `--hostile-xml` (`Tests/ScanCacheJournalTests.cpp`) directly into Catch2 `TEST_CASE`s.
  - **Self-spawning `wmain` tests (`ScanProcessTests.cpp`, `UiProcessLifetimeTests.cpp`, `VerboseLogTests.cpp`):**
    - *Critical pitfall:* `catch_discover_tests` invokes the test executable with Catch2 CLI flags (`--list-tests`, etc.). Any logic branching on `argc > 1` (such as `ScanProcessTests.cpp` currently does) breaks test discovery.
    - Fix by either extracting a tiny `LightHostModernProcessFixture.exe` helper for child roles (`hang`, `productive`, `productive-long`, `ui-child`, `verbose-writer`) or dispatching strictly on an explicit `--child-mode=<role>` prefix in `wmain` before delegating remaining arguments to `Catch::Session`.
    - Convert `--long-watchdog` in `Tests/ScanProcessTests.cpp` into a tagged `[.long]` / `[watchdog]` Catch2 test case.
  - **Positional-argument CTest targets (`IsolatedPluginTests.cpp`, `UpdateHelperAuthorityTests.cpp`):**
    - Pass `$<TARGET_FILE:...>` paths via CTest `ENVIRONMENT` variables (e.g., `LIGHTHOST_WORKER_FIXTURE=$<TARGET_FILE:LightHostModernWorkerFixture>`, `LIGHTHOST_HOST_EXE=...`) with optional Catch2 Clara CLI overrides.
    - This lets `catch_discover_tests` execute `--list-tests` cleanly without positional arguments while preserving exact target paths under CTest.
    - Keep `LightHostModernIsolatedPluginTests` separate due to `Source/RealtimeAllocationAudit.cpp`, and convert `--capture-regressions` into a Catch2 tag/test case.
- **Phase A5 — Opt-in real-plugin runners (`EXCLUDE_FROM_ALL`) & cleanup:**
  - Keep `LightHostModernRealPluginTests` and `LightHostModernIsolatedRealPluginTests` as `EXCLUDE_FROM_ALL`.
  - Evaluate keeping their focused JSON-output CLI contract unchanged for `Tests/real-plugin-processing.py` (which enforces per-plugin 60s subprocess deadlines) or converting internal checks to Catch2 assertions with JSON reporter output; do not force `catch_discover_tests` onto per-plugin manual runners.
  - Delete `Tests/ScenarioRunner.h` once all 9 consumers (`DeviceRecoveryTests.cpp`, `LateTransportTests.cpp`, `OperationRegistryTests.cpp`, `PluginAutosaveTests.cpp`, `PluginInstanceTests.cpp`, `RuntimeProfileTests.cpp`, `SessionPersistenceTests.cpp`, `UpdateHelperAuthorityTests.cpp`, `UpdateTests.cpp`) have migrated.

---

## 4. Part B: Reusable C++ Integration Test Harness (`Tests/Harness/`)

Create a static library target `LightHostModernIntegrationHarness` to replace `Tests/HostProtocol.ps1` for native integration tests:

- **`IsolatedHostFixture` (RAII):**
  - Creates a unique isolated profile under `out/test-profiles/<prefix>-<guid>/` and cleans up on scope exit.
  - Writes initial settings (`LightHostModern.settings`, `ui-settings.ini`) directly in C++ via `LightHostModernTestFixturesLib`.
  - Launches `LightHostModern.exe --test-profile=<name> --profile-root="<root>" [--no-audio]` hidden via `CreateProcessW` inside a Win32 Job Object (`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`) so crashed or aborted test runs never leak orphaned host/worker processes.
  - Polls `profile.json`, verifies PID ownership, and performs graceful `quit-host` shutdown (with timeout + fallback termination in destructor).
  - Resolves binary paths via environment variables injected by CTest (`LIGHTHOST_HOST_EXE`, `LIGHTHOST_SCENARIO_PLUGIN`, `LIGHTHOST_BASELINE_HELPER_EXE`, etc.) with sensible default build-dir fallbacks.
- **`NamedPipeIpcClient`:**
  - Win32 overlapped `PIPE_READMODE_MESSAGE` client implementing protocol v3/v4/v5 request/response framing, `"received"` receipt handshake, and the 4 MiB response guard.
  - High-level helpers `sendHostRequest(...)` and `waitHostOperation(...)` using JUCE JSON (`juce::JSON` / `juce::var`) or WinRT JSON.
  - Low-level handle/stream access for concurrency, unacknowledged-receipt, blocked-pipe, `-events` streaming, and `-meters` transport isolation tests.
- **`ProcessInspect` & file utilities:**
  - Win32 process enumeration (`CreateToolhelp32Snapshot`, `QueryFullProcessImageNameW`, PEB/WMI or job-object process query) to assert process absence/counts (e.g., verifying `LightHostModernWinUI.exe` was not launched for `--test-profile=<name>`).
  - SHA-256 hashing via `bcrypt`, reparse-point validation, and `juce::ZipFile` extraction for portable-package tests.

---

## 5. Part C: PowerShell Script Classification & Migration Plan

Every `.ps1` file across `Tests/` (43 scripts) and `WinUI/` (17 scripts) is accounted for in one of three tiers below.

### 5.1 Tier 1 — Migrate to Catch2 (`integration` CTest label)

*(13 scripts in `Tests/` + 1 wrapper in `WinUI/`)*

| Script | Target Catch2 Suite / File | Key Migration Notes |
| --- | --- | --- |
| `Tests/ProfileIntegrationTests.ps1` & `WinUI/host-integration-tests.ps1` | `Tests/Integration/ProfileIntegrationTests.cpp` | Verifies production `APPDATA`/`LOCALAPPDATA` hashes untouched; retires `WinUI/host-integration-tests.ps1` |
| `Tests/InstanceIntegrationTests.ps1` | `Tests/Integration/InstanceIntegrationTests.cpp` | Uses `LightHostModernTestFixturesLib` instead of shelling out to `PluginInstanceTests.exe` |
| `Tests/SessionIntegrationTests.ps1` | `Tests/Integration/SessionIntegrationTests.cpp` | Uses `LightHostModernTestFixturesLib` for fixture setup and failed-session marking |
| `Tests/StateIntegrationTests.ps1` | `Tests/Integration/StateIntegrationTests.cpp` | Exercises `snapshot-manifest`, `snapshot-page`, and async `-events` pipe concurrency |
| `Tests/ScanIntegrationTests.ps1` | `Tests/Integration/ScanIntegrationTests.cpp` | Exercises out-of-process scan lifecycle against isolated profile |
| `Tests/ProfileEditIsolationTests.ps1` | `Tests/Integration/ProfileEditIsolationTests.cpp` | Covers both protocol v4 legacy reproduction and protocol v5 isolation |
| `Tests/MixerIntegrationTests.ps1` | `Tests/Integration/MixerIntegrationTests.cpp` | Exercises mixer routing & color state mutations |
| `Tests/IsolatedHostIntegrationTests.ps1` | `Tests/Integration/IsolatedHostIntegrationTests.cpp` | Add CMake target dependency on `Tests/ScenarioPlugin` (`LHFixture`) and pass `.vst3` path via CTest env |
| `Tests/PluginPreferencesIntegrationTests.ps1` | `Tests/Integration/PluginPreferencesIntegrationTests.cpp` | Uses `LightHostModernTestFixturesLib` (`--write-ui-fixture` equivalent) |
| `Tests/HostCommandConcurrencyIntegrationTests.ps1` | `Tests/Integration/HostCommandConcurrencyTests.cpp` | Uses raw `NamedPipeIpcClient` handles to test 4-client cap & unacknowledged receipts |
| `Tests/MeterTransportIntegrationTests.ps1` | `Tests/Integration/MeterTransportIntegrationTests.cpp` | Self-contained with `IsolatedHostFixture`; verifies `-meters` isolation while command pipe is blocked |
| `Tests/SettingsResetIntegrationTests.ps1` | `Tests/Integration/SettingsResetIntegrationTests.cpp` | Attempt 1 uses `.factory-reset` marker; attempt 2 spawns `Utilities/Reset Settings.ps1` directly as the system under test |
| `Tests/BackgroundReleaseIntegrationTests.ps1` | `Tests/Integration/BackgroundReleaseIntegrationTests.cpp` | Uses `ProcessInspect` to confirm no `LightHostModernWinUI.exe` process launches for the profile |

### 5.2 Tier 2 — Migrate to Catch2 with Opt-In Hidden Tags

*(7 scripts in `Tests/` — excluded from default `ctest`, run explicitly via Catch2 tags or dedicated CTest fixtures)*

| Script | Catch2 Tag | Target / Notes |
| --- | --- | --- |
| `Tests/CallbackMeasurementIntegrationTests.ps1` | `[.hardware]` | Requires real audio hardware; writes diagnostic JSON report when requested |
| `Tests/HardwareIntegrationTests.ps1` | `[.hardware]` | Enumerates WASAPI/DirectSound/ASIO drivers with muted output |
| `Tests/IsolatedAudioIntegrationTests.ps1` | `[.hardware]` | Extended hardware audio stability run in isolated host |
| `Tests/PortableUpdateIntegrationTests.ps1` | `[.package]` | Requires packaged portable ZIP path via env/CLI; reuses `LightHostModernUpdateHelperBaselineFixture` + `juce::ZipFile` |
| `Tests/RealPluginIdentityIntegration.ps1` | `[.real-plugin]` | Requires verified external `PurestGain64` VST2 fixture and metadata cache |
| `Tests/ProfileDigestBenchmark.ps1` | `[.benchmark]` | Measures 4B vs 16 MiB state digest latency; uses Catch2 `BENCHMARK` or timing assertions |
| `Tests/IsolatedRealPluginTests.ps1` | `[.real-plugin]` | Fold multi-module loop + per-plugin timeout/report aggregation into `LightHostModernIsolatedRealPluginTests` (or keep thin wrapper if paired with `real-plugin-processing.py`) |

### 5.3 Tier 3 — Keep Out of Catch2

*(23 scripts in `Tests/` + 16 scripts in `WinUI/`)*

- **WinUI 3 UI Automation (10 in `Tests/` + 16 in `WinUI/`):**
  - `Tests/ChainAuditUiTests.ps1`, `Tests/ChainPointerScenarios.ps1`, `Tests/ChannelOptionsUiScenarios.ps1`, `Tests/DashboardUiTests.ps1`, `Tests/DialogInteractionUiScenarios.ps1`, `Tests/ModernizationUiSmoke.ps1`, `Tests/PluginBusUiScenarios.ps1`, `Tests/UiLifetimeIntegrationTests.ps1`, `Tests/VerboseLogUiIntegrationTests.ps1`, `Tests/CanvasResourceBenchmark.ps1`.
  - `WinUI/ui-tests-audio-selection.ps1`, `ui-tests-controls.ps1`, `ui-tests-global-controls.ps1`, `ui-tests-instance-controls.ps1`, `ui-tests-large-lists.ps1`, `ui-tests-layout-language.ps1`, `ui-tests-meter-response.ps1`, `ui-tests-meters.ps1`, `ui-tests-pages.ps1`, `ui-tests-plugin-workspace.ps1`, `ui-tests-redesign.ps1`, `ui-tests-responsive.ps1`, `ui-tests-scanner.ps1`, `ui-tests-session.ps1`, `ui-tests-themes-diagnostics.ps1`, `ui-tests-updater.ps1`.
  - *Why not Catch2:* These drive `LightHostModernWinUI.exe` through .NET `UIAutomationClient`, `winapp ui`, and `Utilities/Capture UI Review.ps1`. Rewriting COM `IUIAutomation` in C++ adds high boilerplate with little gain.
  - *Recommended follow-up:* Migrate these to a dedicated C# **.NET `xUnit` + `FlaUI`** test project after Catch2 adoption completes.
- **MSI / Installer / Signing / Packaging / Release Orchestration (8 in `Tests/`):**
  - `Tests/InstallerAuthoringTests.ps1`, `Tests/InstallerLifecycleTests.ps1`, `Tests/PackageInspectionTests.ps1`, `Tests/UpdateSigningTests.ps1`, `Tests/UpdateSigningBackupTests.ps1`, `Tests/ReleasePerformance.ps1`, `Tests/RunReleaseVmValidation.ps1`, `Tests/AuditIntegrationSuite.ps1`.
  - *Action:* Keep in PowerShell; update `AuditIntegrationSuite.ps1` to invoke `ctest --test-dir out/build/windows-vs2022 -C Release -L integration --output-on-failure` instead of calling retired Tier 1 `.ps1` scripts.
- **Support & Developer Helper Scripts (5 in `Tests/`):**
  - `Tests/HostProtocol.ps1` (retained while Tier 3 UI/MSI scripts depend on it), `Tests/StartIsolatedProfile.ps1`, `Tests/StopIsolatedProfile.ps1`, `Tests/InspectIsolatedProfile.ps1`, `Tests/CheckPowerShellSyntax.ps1`.

*(Note: Existing Python scripts in `Tests/`—`test_performance_analysis.py` registered in CTest, `AdaptComparisonBaseline.py`, `AnalyzeReleasePerformance.py`, `InspectWindowMetrics.py`, `PrepareComparisonBaseline.py`, `UiRedesignFakeHost.py`, `real-plugin-processing.py`, `real-plugin-scan.py`, and `scanner-manifest-regression.py`—remain in Python outside this PowerShell-to-Catch2 migration.)*

---

## 6. Rollout Sequence, Parity Validation & Verification

1. **Land Phase 0:** Wire Catch2 v3 into `CMakeLists.txt` and `Utilities/Build Environment.ps1`; verify existing build and `ctest` remain green.
2. **Land Part A (Phases A1 → A5):** Migrate `*Tests.cpp` targets in batches, extracting `LightHostModernTestFixturesLib` / `LightHostModernTestTool.exe` before converting Phase A4 targets, then removing `Tests/ScenarioRunner.h`.
3. **Land Part B:** Implement and unit-test `Tests/Harness/` (`LightHostModernIntegrationHarness`).
4. **Land Part C (Tier 1 → Tier 2):** For each PowerShell integration script, implement its Catch2 counterpart, run both the `.ps1` and Catch2 test side-by-side to verify identical assertions and failure modes, then delete the retired `.ps1` script and update `Tests/AuditIntegrationSuite.ps1`, `docs/build-and-release.md`, and `AGENTS.md`.

### Standard Verification Commands (per phase)

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File ".\Utilities\Build Windows.ps1"
ctest --test-dir out/build/windows-vs2022 -C Release -L unit --output-on-failure
ctest --test-dir out/build/windows-vs2022 -C Release -L integration --output-on-failure
ctest --test-dir out/build/windows-vs2022 -C Release --output-on-failure
& '.\Tests\CheckPowerShellSyntax.ps1'
```
