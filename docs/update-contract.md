# Release discovery and manual updates

LightHostModern checks for stable releases published by [this fork](https://github.com/omneex/Light-Host-Modern/releases). In Settings, **GitHub download** opens the verified release page in the default browser. Users download and install the selected package themselves.

## Discovery

The host checks at startup and every six hours while **New release notifications on Windows** is enabled. A failed request retries after five minutes. The request uses HTTPS, rejects redirects, limits the response to 4 MiB, and has a 20-second deadline. WinUI can also check while the shell is open.

Both checks require a newer stable tag with a lowercase `v` prefix and a matching canonical release URL under `omneex/Light-Host-Modern`. Drafts and prereleases are excluded. Host and WinUI notifications share per-process deduplication for Windows notifications. Neither release check downloads package files or update manifests.

## Installing a release

- For the MSI installed from this release line, close LightHostModern and run the newer x64 MSI. Use Windows Installer for repair or uninstall.
- For the portable ZIP, close LightHostModern, extract the complete archive to a fresh user-writable folder, and launch `LightHostModern.exe` from that folder. Settings and sessions stay in the user profile.

The release workflow validates signed packages and publishes checksums for the exact distributed files. See [Build and release](build-and-release.md) for package checks and publication.

## Isolated updater tests

The host accepts local `Temp/background-release-fixture.json` metadata under an isolated profile. WinUI uses `Temp/update-fixture.json` plus a local package and signed fixture manifest when exercising the legacy updater. Isolated profiles without fixtures skip remote discovery and never post real Windows notices. The update helper restricts package application to portable isolated-profile tests. These tests cover package validation, cancellation, and the previous portable launcher behavior.
