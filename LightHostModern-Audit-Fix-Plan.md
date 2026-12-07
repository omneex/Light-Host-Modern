# LightHostModern audit fix plan

**December 3, 2026 · Reviewed revision `12cef28`.** The plan covers 12 fixes. Each numbered entry scopes one pull request and names the regression check that closes it. Numbers match the [original audit](LightHostModern-Audit.md).

**Decision on #7.** Retain the current GUI and host lifecycle. An unexpected GUI exit shuts down the background host. An ordinary window close follows the user's Close to tray or quit preference. This resolves #7 as a product decision. PR #9 covers the separate case where the user requests a quit and the host refuses it. [Documented lifecycle](docs/architecture-and-ipc.md)

**Suggested order.** Start with #1, #2 and #12. Follow #1 with #3 so channel changes can reuse the startup output guard where appropriate. Land #8 before #9 so the shell can handle a reliable save failure. The other PRs can proceed independently.

## Audio routing and processing

| PR | Change | Acceptance check |
| --- | --- | --- |
| **#1 Silence startup until routing is ready** | Hold device output silent until the initial processing graph is ready. | With nonzero input and a delayed plugin restore, a saved disconnected Chain stays silent from the first callback. A connected Chain begins producing processed audio once ready. |
| **#2 Keep autosave from silencing playback** | Change how ordinary edits trigger in-process plugin state capture. Keep an edit pending whenever capture must be deferred to protect playback. | A slow state capture triggered by an edit causes no stream-wide dropout. The latest edit is captured at the next safe opportunity and survives a reload. |
| **#3 Make channel-mask changes safe** | Keep callbacks from using a physical port mapping that belongs to the previous device configuration. | Switch the active input and output separately while signal is present. Every callback during each transition is silent or uses the correct route. |
| **#4 Contain a plugin fault in the current Chain block** | Discard the failed node's output for the entire block when processing throws or produces invalid samples. | A plugin that writes samples before throwing, or emits a NaN among finite samples, contributes silence for that block. An independent route continues playing. |
| **#5 Preserve playback after a rejected latency change** | Keep the last working audio configuration usable when a proposed global delay exceeds its buffer budget. Cover both graph publication and periodic latency refresh. | Trigger the limit through each path. The host reports the rejection, and subsequent callbacks continue producing audio through the last working configuration. |
| **#6 Report named device selection accurately** | Check whether the stream started and expose differences between explicitly requested and effective settings. Allow the driver to choose values the user left at default. | A simulated driver that stays stopped or substitutes a rate, buffer size or channel mask produces a command result consistent with the effective device state. |

## Session, shutdown and recovery

| PR | Change | Acceptance check |
| --- | --- | --- |
| **#8 Propagate plugin capture failures through session flush** | Report stale plugin state to quit, restart and update callers while preserving the last valid state. | A thrown capture, oversized state or completed worker error makes the flush report failure. The previous valid state remains recoverable, and the caller can stop before shutdown or update. |
| **#9 Honor a rejected close-to-quit request** | When the user selects quit on close, keep the shell available after a refusal and reconcile a request whose outcome is still pending. | A save refusal leaves the window open with an actionable error. A delayed successful quit closes it once. Close to tray still follows its existing behavior. |
| **#10 Repair a damaged inactive portable version** | Allow a freshly verified package to repair a damaged staging directory for the same version. | A retry of the same release succeeds. Interrupting the repair still leaves the previously confirmed version launchable. |
| **#11 Recover interrupted preference migration** | Recover incomplete staging when the legacy file changes after its copy was frozen and before the manifest was committed. | A retry migrates the newer preferences and preserves the original file. The existing post-manifest resume case also passes. |

## Updater and local IPC

| PR | Change | Acceptance check |
| --- | --- | --- |
| **#12 Bind the updater to a trusted host and helper** | Verify the shell's host peer and resolve the helper from trusted installed or portable layout information. Cover the first validation launch as well as apply. | A host or helper identity mismatch stops the update before any helper runs. Valid installed and portable layouts pass the identity checks. |
| **#13 Keep an idle IPC client from delaying other commands** | Let the command endpoint serve a healthy client while another connection is idle. Bound concurrent work and preserve mutation ordering. | A second client receives a response before the idle connection's deadline expires. Mutations execute in order, and shutdown cancels outstanding I/O. |
