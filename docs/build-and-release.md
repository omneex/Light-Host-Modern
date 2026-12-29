# Build and release

## Requirements

Use Windows x64 with Visual Studio 2022 and import the repository's [.vsconfig](../.vsconfig) through Visual Studio Installer. It includes the native desktop and UWP C++ tools, NuGet, and Windows SDKs 10.0.22621.0 and 10.0.26100.0. Use CMake 3.22 or later, Git, Windows PowerShell 5.1, full Visual Studio MSBuild 17.x, and a .NET SDK that MSBuild can use for NuGet SDK resolution. The hosted workflow records the runner image and installed versions. WiX SDK and the WiX UI extension are restored by MSBuild at the versions in [the installer project](../Installer/LightHostModern.wixproj). A separate global WiX installation is unnecessary.

Open Developer PowerShell for VS 2022 and run the commands from the repository root. NuGet restores the WinUI dependencies from the feed in [NuGet.Config](../NuGet.Config) into `WinUI/packages`. MSBuild runs WinUI tooling under Windows PowerShell. CMake restores pinned native source dependencies under the build tree and applies the repository's source patches.

## Build the host and WinUI shell

```powershell
msbuild WinUI/LightHostModern.WinUI.sln -t:Restore -p:RestorePackagesConfig=true
cmake --preset windows-vs2022
cmake --build --preset windows-vs2022-release
msbuild WinUI/LightHostModern.WinUI.sln -p:Configuration=Release -p:Platform=x64
ctest --preset windows-vs2022-release
```

[VERSION](../VERSION) sets the native, WinUI, and distribution versions. Each field is a canonical decimal integer. MSI limits the major and minor fields to 255 and the patch field to 65535. Windows four-part file versions append a zero. After changing only `VERSION`, rerun the build and staging commands to update the generated files. Use fresh stage and package directories when comparing versions.

CTest runs isolated native unit and host integration tests. Use `ctest --preset windows-vs2022-release -L unit` or `-L integration` to narrow a run. Opt-in Catch2 cases live in `out/build/windows-vs2022/Release/LightHostModernIntegrationTests.exe`. Run `--list-tests --list-tags` there to see cases such as `[.hardware]`, `[.real-plugin]`, `[.package]` and `[.benchmark]` supported by the checkout. See [real plugin validation](real-plugin-validation.md) and [performance validation](performance-validation.md) for fixture and benchmark instructions.

CMake defaults to `BUILD_TESTING=ON` and obtains the pinned Catch2 3.8.1 release for test targets. To use an existing source checkout, configure with `-DLIGHTHOST_CATCH2_DIR=C:/path/to/Catch2`.

### Isolated global-control UI check

Run this from an interactive Windows desktop with `winapp` UI automation installed, after building the host and WinUI.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File ".\WinUI\ui-tests-global-controls.ps1" -OutputDirectory "out\ui-global-controls"
```

The script starts a real host and shell with a fresh isolated profile, checks the mute and bypass controls and keyboard focus, and reopens the shell against the same host. It writes results and screenshots below the output directory and shuts down its isolated host. See [persistence and recovery](persistence-and-recovery.md) for the behavior of an ordinary user profile.

## VST2 configuration

`LIGHTHOST_ENABLE_VST2` selects `AUTO`, `ON`, or `OFF`. The Windows preset selects pinned Xaymar headers. To configure with known VST2 support required, use `cmake --preset windows-vs2022 -DLIGHTHOST_ENABLE_VST2=ON`. To use a local legacy SDK, set `LIGHTHOST_VST2_PROVIDER=LEGACY` and supply `LIGHTHOST_VST2_SDK_DIR`. The runtime **Enable VST2 plugins** setting controls use of VST2 hosting when it is present.

## Stage and package a distribution

Use an unused stage directory for each candidate.

```powershell
$stage = Join-Path $PWD 'out/stage'
cmake --install out/build/windows-vs2022 --config Release --component Runtime --prefix $stage
msbuild WinUI/LightHostModern.WinUI/LightHostModern.WinUI.vcxproj -t:StageRuntime -p:Configuration=Release -p:Platform=x64 "-p:RuntimeStage=$stage"

$sha = git rev-parse HEAD
./Utilities/Distribution.ps1 -Mode RecordStage -Stage $stage -OutputDirectory out/candidate -SourceSha $sha
./Utilities/Distribution.ps1 -Mode VerifyStage -Stage $stage -OutputDirectory out/candidate -SourceSha $sha
./Utilities/Distribution.ps1 -Mode Build -Stage $stage -OutputDirectory out/packages -SourceSha $sha
./Utilities/Distribution.ps1 -Mode Finalize -OutputDirectory out/packages -SourceSha $sha
./Tests/DistributionInspection.ps1 -PackageDirectory out/packages -SourceSha $sha -Stage $stage -Smoke
```

The stage contains the native executables, self-contained WinUI shell, required runtime files, and licensing notices. Launch `out/stage/LightHostModern.exe` locally. Use `--safe-mode` for recovery. Automated smoke checks use an isolated profile.

The two package files are `LightHostModern-X.Y.Z-Setup.msi` and `LightHostModern-vX.Y.Z-Portable.zip`. The output also includes `SHA256SUMS.txt` and `release-artifacts.json`. The installer establishes the new x64 per-machine omneex upgrade family. Both distributions contain the same runtime files. Extract the portable ZIP into a user-writable directory and launch the root `LightHostModern.exe`. Close the shell and host before replacing a portable. Extract the new contents into a fresh directory, launch them with the same Windows user, and retain the old directory until the replacement is verified.

**Windows build and package** runs these commands on pull requests and main. Pull requests touching installer or packaging files also rebuild with an alternate version and run the two-version MSI lifecycle suite. Download the unsigned artifacts using the original version and tested commit in the artifact name. On failure, fetch the corresponding diagnostic artifact for CTest, MSBuild, WiX, and MSI logs.

## GitHub Actions and releases

The [release workflow](../.github/workflows/release.yml) accepts only stable tags that equal `v` plus `VERSION` and resolve to a commit on the default branch. It builds and tests that commit once and passes the stage, its inventory, and its SHA-256 digest to a protected packaging job.

With all seven Azure signing variables unset or blank, the workflow builds an unsigned release. With all seven set, it signs the inventoried first-party executables and DLLs, then signs the final MSI before generating the checksums. Partial configuration, Azure authentication or signing errors, and signature verification failures stop the release. The GitHub release notes and the `release-signing.txt` file inside both distributions state the signing status. The `signingStatus` field in `release-artifacts.json` records `signed` or `unsigned` for automated checks.

Both modes verify the extracted MSI and ZIP against the packaged runtime inventory and run the packaged smoke tests. The publishing job re-downloads the draft assets to compare them against the verified hashes before publishing.

### Repository and provider setup

- The omneex fork restricts creation of `v*` tags to the repository owner and prohibits updates and deletion. Immutable releases are enabled.
- The `release-signing` and `release-publishing` environments allow deployments from `v*` tags only. The workflow further restricts tags to stable versions matching `VERSION`. The fork has no independent maintainer to serve as a required reviewer. [Deployment protection rules](https://docs.github.com/en/actions/reference/workflows-and-actions/deployments-and-environments)
- At cutover, require **Windows build and package / Windows x64 Release** on `main` after the hosted cold build and package checks pass. Protect `main` before running the release rehearsal.
- The approved MSI product is **LightHostModern**, manufactured by **omneex**. To enable signing, approve the Azure provider cost and confirm the Authenticode certificate subject for that publisher. Set up an Azure Artifact Signing account and a publicly trusted certificate profile, then scope the **Artifact Signing Certificate Profile Signer** role to that profile. In Microsoft Entra, configure a federated credential with issuer `https://token.actions.githubusercontent.com`, audience `api://AzureADTokenExchange`, and subject `repo:OWNER/REPO:environment:release-signing`. [Azure Artifact Signing integrations](https://learn.microsoft.com/en-us/azure/artifact-signing/how-to-signing-integrations)
- For signed releases, set `AZURE_CLIENT_ID`, `AZURE_TENANT_ID`, `AZURE_SUBSCRIPTION_ID`, `AZURE_SIGNING_ENDPOINT`, `AZURE_SIGNING_ACCOUNT`, `AZURE_SIGNING_PROFILE`, and `AZURE_SIGNER_SUBJECT` in `release-signing`. The last value is the exact Windows `SignerCertificate.Subject` for the approved publisher identity. The provider rotates leaf certificates, so verification checks the trusted signature, the timestamp, and the approved subject. Configure the regional HTTPS signing endpoint from Azure. The action uses OIDC through Azure CLI and RFC 3161 SHA-256 timestamping.
- Leave the repository variable `ENABLE_PUBLIC_RELEASE` unset through qualification. A manual **Release** dispatch on a protected tag leaves an unpublished draft regardless of the variable. After qualification, set the repository variable to `true` to enable publication on stable tag pushes. Use a new version tag for the first public build after a rehearsal.

### Qualification and recovery

1. On a clean machine with only the documented tools installed, run the direct commands above. Exercise the staged shell and host, then rebuild after changing only `VERSION` and compare the generated metadata. Confirm the fork PR build passes on a fresh hosted runner.
2. In **Windows build and package**, dispatch the branch under review with the `lifecycle` input enabled to repeat the version-only rebuild and two-version MSI suite on a disposable hosted runner. To qualify two independently built candidates locally, collect their MSIs and run on a clean disposable Windows VM from an elevated shell.

   ```powershell
   ./Tests/DistributionLifecycle.ps1 -PreviousMsi 'C:\candidates\older.msi' -CurrentMsi 'C:\candidates\newer.msi' -OutputDirectory out/msi-lifecycle -DisposableComputerName $env:COMPUTERNAME
   ```

   This suite also checks upgrade, downgrade rejection, rollback, and user-data preservation. Rerun it after installer behavior or identity changes. Keep the log directory with the candidate SHA-256 hashes.
3. Extract the portable to a fresh directory and exercise session and settings persistence. On an interactive Windows machine, run the isolated UI checks, verify host shutdown, and exercise audio routing and representative plugins with supported devices. Record machine and device details and the candidate hashes.
4. On an authorized rehearsal tag, run `gh workflow run release.yml --ref vX.Y.Z` with the rehearsal tag in place of `vX.Y.Z`. Check the downloaded draft assets against the verified candidate and confirm that the packages, metadata, and release notes report the selected signing status. Verify that the draft stays unpublished. Exercise recovery by rerunning only the publish job of the same run if a draft upload is interrupted. Rehearse a mismatched tag, altered candidate asset, and partial signing configuration in a test repository. For signed releases, also rehearse Azure signing authorization failure. Each failure must stop before public publication. Enable the public workflow after qualifying the intended signing mode.

Retry a failed publish job from the same Actions run while the release artifact is still retained. The job checks the signing note, candidate marker, and existing draft asset bytes, uploads missing assets, and downloads the complete draft before publishing. A draft with mixed, unexpected, or changed assets blocks the retry. Review such a draft in GitHub before removing it and use an existing verified candidate or a fresh release version. The workflow compares the raw remote tag object and its peeled commit again before upload and before publishing. Published tags and assets are preserved. Ship fixes under a new version.

## Building from GitHub source downloads

Extract the archive into a fresh directory, then use the documented restore, configure, build, test, and stage steps. CMake obtains the same pinned source dependencies as a Git checkout. To record a local package's provenance, obtain the exact source commit from the archive's release tag and supply that hash as `-SourceSha`. [License and source distribution details](licensing.md)

## Application updates

The fork release baseline uses manual updates. Download the fork's release packages and review their verification data before installing the MSI upgrade or replacing a portable. See [GitHub releases](https://github.com/omneex/Light-Host-Modern/releases). The [update protocol](update-contract.md) describes the separate signed update feed contract.

To exercise the legacy in-app updater, use a signed versioned portable fixture and the files `release-artifacts.json`, `update-manifest.json`, and `update-manifest.sig` from the same fixture. Run the opt-in native `[.package]` cases with `LIGHTHOST_PORTABLE_PACKAGE_DIRECTORY` set to that directory. On an interactive desktop with `winapp` available, run `./WinUI/ui-tests-updater.ps1 -PackageDirectory C:/path/to/fixture` from Developer PowerShell after building Release. The UI test stages a disposable legacy baseline and runs cancellation, corrupt-package rejection, window shutdown, and successful application scenarios.

## Repository layout

- `CMakePresets.json` and `CMakeLists.txt` define the native build, tests, and runtime install.
- `WinUI/LightHostModern.WinUI.sln` and the WinUI project define the shell build and stage.
- `Installer/` defines the WiX installer.
- `Utilities/Distribution.ps1` inventories the stage, builds packages, and records hashes.
- `Tests/DistributionInspection.ps1` and `Tests/DistributionLifecycle.ps1` qualify packages.
