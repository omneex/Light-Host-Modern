# LightHostModern stability and security audit

**Reviewed December 3, 2026.** Local revision `12cef28abb48a6df98a37de8254f3efd7e919db7` on `master`. The audit covered the Windows host as a potential replacement for the original Light Host in a live audio pipeline.

**Adoption decision.** Keep this revision out of the primary audio path. At startup the app can briefly output unprocessed input, routine plugin state capture can interrupt the whole stream, and a WinUI crash triggers audio-host shutdown. There is also a local trust gap in the in-app updater.

## Audio routing and realtime processing

### 1. High — Startup can output unprocessed input

When the host opens a saved audio device before restoring the chain, it can register the device callback before it publishes the processing graph. Until a snapshot exists, the callback can leave device input in the output buffer. With an unmuted Chain, this can send raw input through even when the saved graph would process that input or leave the route disconnected. Slow in-process plugin initialization and state restore can extend the window. [Saved-device startup](Source/DeviceController.cpp#L432) · [Callback registration](Source/AudioEngine.cpp#L213) · [Plugin restore](Source/AudioEngine.cpp#L658) · [Callback routing](Source/RealtimeHostProcessor.cpp#L395)

### 2. High — Plugin autosave can silence the whole stream

A plugin state change can schedule autosave after roughly one second. For an in-process plugin, the host suspends all audio processing while calling the plugin's `getStateInformation`. Callbacks emit zeros during suspension. A slow plugin can cause an audible dropout during an ordinary edit, and a plugin that hangs in state capture can leave audio silent. Direct execution is the default. [Autosave timer](Source/AudioEngine.cpp#L1293) · [State capture](Source/AudioEngine.cpp#L951) · [Callback during suspension](Source/RealtimeHostProcessor.cpp#L381) · [Default plugin execution](docs/plugin-isolation.md#L3)

### 3. High on multichannel setups — Changing active channels can briefly route audio to the wrong ports

The device can resume callbacks with the new channel mask before the host republishes the graph's mapping from callback buffers to physical ports. If an enabled channel takes the packed buffer position formerly held by another channel, a callback in that window can carry the old routing to the new physical output. The same ordering can briefly associate an input with the old graph route. Whether a callback lands in this window depends on the driver and timing. [Device reconfiguration](Source/DeviceController.cpp#L373) · [Callback preparation](Source/HostAudioPlayer.h#L15) · [Graph channel mapping](Source/OperatingProfiles.cpp#L120) · [Graph output](Source/RoutingRuntime.h#L218)

### 4. Medium — Chain mode can forward a partially processed block after a plugin fault

When a plugin throws during processing, the graph marks the plugin failed and clears the node's routing buffer. It can then copy the plugin's working buffer back into that node in the same callback if the bus layout remains stable. Any finite samples the plugin wrote before throwing can continue downstream. The invalid-sample path can also retain other samples from the failed block. Later blocks silence the failed Chain node. [Graph fault handling](Source/RoutingRuntime.h#L182) · [Output copy after fault](Source/RoutingRuntime.h#L207)

### 5. Medium — A rejected latency-buffer change can leave a working stream silent

Preparing a new processing snapshot clears the shared buffer-readiness flag. The global bypass delay can then fail its memory check when total latency and active channel count require a large buffer, even though individual plugin delays were accepted. The previous snapshot can remain selected, but callbacks return silence because the flag was never restored. The periodic latency refresh also prepares this delay without a local exception handler around that call. This is most relevant to higher channel counts or unusually large cumulative latency. [Snapshot publication](Source/RealtimeHostProcessor.cpp#L234) · [Readiness flag](Source/RealtimeHostProcessor.cpp#L508) · [Global delay preparation](Source/RealtimeHostProcessor.cpp#L571) · [Delay limit](Source/DryDelay.h#L20) · [Latency refresh](Source/RealtimeHostProcessor.cpp#L212)

### 6. Medium — Device selection can report success with different settings or no active stream

The named device-selection path verifies the device name, backend and open state. It can report success without confirming that the driver started streaming or that the effective sample rate, buffer size and channel masks match the request. The state response separately reports the effective configuration and whether processing is available. Existing device-recovery fixtures echo requested settings and provide limited coverage of driver substitutions. [Selection validation](Source/DeviceController.cpp#L195) · [Effective state](Source/DeviceController.cpp#L245) · [Success path](Source/DeviceController.cpp#L390) · [Device fixture](Tests/DeviceRecoveryTests.cpp#L26)

## Windows lifecycle and persistence

### 7. High — A WinUI crash stops the audio host

An unacknowledged shell exit triggers host shutdown even with Close to tray enabled. If orderly shutdown stalls, the watchdog forcibly terminates the host after ten seconds, ending the audio stream and potentially losing pending session edits. The behavior also applies to Windows Taskbar End Task. It is documented, and the existing lifetime test explicitly expects the shutdown callback after an abrupt exit. [UI process monitor](Source/UiProcessLifetime.h#L54) · [Host shutdown watchdog](Source/IconMenu.cpp#L475) · [Lifetime test](Tests/UiProcessLifetimeTests.cpp#L40) · [Documented behavior](docs/architecture-and-ipc.md#L48)

### 8. Medium — Quit, restart or update can silently save stale plugin settings

A plugin state capture that throws, exceeds its size budget or fails in a worker can leave the previous plugin state in the session. `flushSession()` captures state and then reports whether the session snapshot reached storage. It does not check the recorded capture failures. A quit, restart or update can succeed while newer plugin edits are lost. Profile saving checks capture failures and preserves the previous profile when that happens. [Failed capture handling](Source/AudioEngine.cpp#L915) · [In-process capture failure](Source/AudioEngine.cpp#L962) · [Session flush](Source/AudioEngine.cpp#L1057) · [Quit and flush consumers](Source/HostIpcServer.cpp#L1364) · [Profile save guard](Source/OperatingProfiles.cpp#L308)

### 9. Medium — Close-to-quit can leave the host and audio running

When the window is set to quit the host on close, WinUI gives the quit request a one-second deadline, discards the response and acknowledges an orderly shell exit. A host that refuses to quit because session saving or capture failed can continue running with the window gone. The normal-close acknowledgment prevents the unexpected-exit shutdown policy from intervening. This finding concerns a failed quit. A delayed quit can still complete after the window closes. [WinUI quit request](WinUI/LightHostModern.WinUI/MainWindow.xaml.cpp#L5370) · [Close acknowledgment](WinUI/LightHostModern.WinUI/MainWindow.xaml.cpp#L5399) · [Host capture barrier](Source/HostIpcServer.cpp#L519) · [Host quit handling](Source/HostIpcServer.cpp#L1370)

### 10. Medium — A damaged portable version can block retries of the same update

The updater can download and verify a fresh copy, then reject the update because the destination for the same version and inventory already exists and fails verification. That damaged directory remains in place. Automatic pruning only deletes versions it can verify, so retries of the same release can keep failing. The previously confirmed version can still be usable. The portable test suite covers tamper rejection. Repair after a successful redownload is a separate condition. [Staging and verification](Source/PortableUpdate.h#L91) · [Retired version pruning](Source/PortableLayout.h#L169) · [Tamper test](Tests/PortableUpdateScenarios.h#L147)

### 11. Medium — An interrupted legacy preferences migration can block later launches

If migration stops after freezing a copy but before committing its manifest, and the older app subsequently changes that file, the next migration reuses the stale copy. The hash mismatch can block startup on every retry, even after the older app has closed. The original data is retained. The existing interruption test starts after the manifest has been committed. [Migration copy and hash check](Source/PreferenceMigration.h#L32) · [Host startup error path](Source/HostStartup.cpp#L78) · [Existing interruption test](Tests/PreferenceMigrationTests.cpp#L45)

## Local security findings

### 12. High potential impact — The updater trusts host identity from an unverified local pipe

The WinUI shell opens the host's named pipe without verifying that the peer is the expected host process. The updater then trusts a process identity from the pipe snapshot when resolving the helper executable. If another local process can impersonate the expected peer, an in-app update could run code with the account running WinUI. An applicable signed update and the user's selection of the in-app update path are required. The manifest signature and package digest protect the download. Helper provenance is a separate trust decision. The code establishes the missing peer check and the helper-selection path. Cross-account Windows behavior was not tested. Bind the shell to the known host and resolve the helper from independent, trusted installation information. [Host pipe](Source/HostIpcServer.cpp#L341) · [Client connection](WinUI/LightHostModern.WinUI/HostTransport.h#L119) · [Snapshot identity](WinUI/LightHostModern.WinUI/MainWindow.xaml.cpp#L2769) · [Update verification](WinUI/LightHostModern.WinUI/UpdateService.h#L159) · [Helper selection](WinUI/LightHostModern.WinUI/UpdateService.h#L318)

### 13. Low — A stalled local client can delay other commands

Each host endpoint handles one connection at a time and waits up to five seconds at individual I/O stages. A connected client that stalls can delay subsequent requests on that endpoint. Meter and event traffic have separate endpoints, and the command pipe waits outside the realtime audio callback. Effective permissions for an unrelated local Windows account were outside runtime verification. [Host pipe loop](Source/HostIpcServer.cpp#L341) · [Read and acknowledgment deadlines](Source/HostIpcServer.cpp#L357)

## Operational limits and trial conditions

- **Native plugin trust.** In-process plugins can crash or hang the host. The scanner uses child processes, and the optional experimental per-plugin worker can contain crashes during processing. Workers still execute with the user's authority. App-wide mute and bypass keep the active plugins processing, so either control can leave a plugin fault in the audio callback. [Scanner process lifetime](Source/ScanProcess.h#L34) · [Plugin isolation](docs/plugin-isolation.md#L3) · [Global controls](docs/audio-processing.md#L47)
- **Worker latency and scheduling.** Each isolated plugin adds two worker blocks plus its own reported latency. At 48 kHz with a 64-sample device buffer, the documented additional worker latency is 256 samples, or 5.33 ms per isolated plugin. Serial instances add their delays, and scheduling pressure can still cause missed blocks. [Worker latency](docs/plugin-isolation.md#L9)
- **Trial setup.** Use a separate Windows account or VM for an initial trial and keep the current audio path available. A portable extraction still uses the ordinary user profile, and the built-in isolated test profile forces audio off. Before switching your primary path, validate cold startup, plugin edits during playback, sleep and resume, and device or channel changes with your actual interface, driver, buffer settings and plugins. Use particular care with speaker or monitor routing until the startup and reconfiguration behavior is fixed. Avoid the in-app updater on the reviewed revision. [Portable settings](README.md#L78) · [Test profile behavior](Source/RuntimeProfile.h#L71)

## Verification

Three subagents reviewed realtime audio, Windows lifecycle and recovery, and security. The security worker returned an initial lead before its review ended. The lead was checked against the local source and recorded in the Codex Security workbench.

Eight standalone native regressions built and passed with Visual Studio 2022. They covered callback measurement, audio meters, profile isolation, IPC operation retention, IPC transport, UI process lifetime, WinUI JSON and transport, and late-operation reconciliation. All 72 PowerShell scripts parsed without errors. The UI lifetime test confirms the unexpected-exit policy. The other audio issues above are source findings with driver and plugin behavior still to validate.

A full Release build and CTest run, production host launch, hardware/audio tests, real-plugin tests, installer and updater execution, and provenance verification of published binaries were outside the completed checks.
