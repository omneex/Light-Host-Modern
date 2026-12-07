# LightHostModern final review fix plan

The final review compared upstream `12cef28` with fork `24281381`. This documentation branch starts from `omneex/Light-Host-Modern` `master` at `2428138148acfb08b1d41c1099c41a9904104a3f`. The changes and regression checks below are proposed.

## P1 · Persist the latest plugin state before reporting a successful flush

**Finding.** An in-process plugin can return valid bytes from `getStateInformation` while notifying the host of another state change. The capture queues newer state but can still return `captureComplete = true`, so a caller can receive a successful flush with stale bytes on disk. A second attempt during destruction cannot guarantee durability. [In-process capture and completion](Source/AudioEngine.cpp#L980-L1007) · [Explicit flush](Source/AudioEngine.cpp#L1088-L1104)

**Fix.** Treat a new dirty notification during capture as incomplete and report that outcome to the explicit flush caller. Keep the pending state available for a later explicit retry. Report success only after capturing and persisting the latest state, and preserve the last recoverable session on incomplete capture or write failure.

**Acceptance.** Use an in-process test plugin that returns stale bytes and raises a dirty notification during its first capture. Verify the first explicit flush reports incomplete and the prior session remains readable. Stabilize the plugin and run a second explicit flush. Verify it succeeds, the newer bytes are on disk, and reopening restores them.

## P2 · Keep settings frozen while host quit is pending

**Finding.** The close flow restores input when the initial one-second quit request returns pending. Settings can then queue behind quit. If the host accepts quit, it stops draining the mutation queue and those edits can be lost. [WinUI close flow](WinUI/LightHostModern.WinUI/MainWindow.xaml.cpp#L5409-L5439) · [Host mutation queue](Source/HostIpcServer.cpp#L526-L543)

**Fix.** Keep mutation controls and handlers frozen while WinUI reconciles the original quit request. Restore their prior state if the host refuses quit. Finish closing the shell if the host accepts quit or exits.

**Acceptance.** Delay quit past one second and attempt a settings change using mouse and keyboard. Verify no settings mutation is submitted and repeated close attempts issue only one quit request. On refusal, verify the window stays open and a subsequent edit persists. On success, verify the window closes and no edit is queued behind quit.

## P2 · Keep public release discovery available from source and loose builds

**Finding.** Release checks verify the package layout and host before reading public metadata. An unprofiled source build or a shell launched from a loose layout supported by the tray can therefore fail before it learns whether a release exists. [Release check](WinUI/LightHostModern.WinUI/UpdateService.h#L82-L96) · [Layout verification](Source/UpdateIdentity.h#L20-L34) · [Tray launch paths](Source/IconMenu.cpp#L419-L427)

**Fix.** Let the shell check public release metadata and offer the official release page independently of package authority. Require all existing package, host, pipe-peer, and helper checks for in-app package actions and helper launch.

**Acceptance.** With a newer release available, verify an unprofiled source build and a supported loose layout show the release and browser action. Verify canonical packaged layouts still support in-app updates with valid authority. With mismatched host identity, pipe peer, or helper identity, verify public release discovery still works and the applicable in-app action is refused before an unverified helper can launch.

## P3 · Return retained mutation results during quit grace

**Finding.** Once quit is accepted, a duplicate mutation receives `shutting_down` before the operation registry checks its ID or content. The IPC contract says repeating a retained ID with the same command retrieves the existing operation. [Mutation admission](Source/HostIpcServer.cpp#L491-L506) · [IPC operation contract](docs/architecture-and-ipc.md#L70)

**Fix.** During quit grace, look up existing operation IDs without admitting work. Return the retained operation for matching content, preserve the existing rejection for conflicting content, and reject fresh mutation IDs with `shutting_down`.

**Acceptance.** Complete a mutation, confirm its terminal result through `operation-status`, and hold the host in quit grace. Resend the original ID and content and verify it returns the same result with a single execution total. Reuse the ID with different content and verify the existing conflict error. Send a fresh ID and verify `shutting_down` and no new operation record.
