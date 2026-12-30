# Building

OmniStats targets 64-bit Windows 10 or newer. The default Visual Studio 2022 presets work with CMake 3.22 or newer. Install Visual Studio's Desktop development with C++ workload, a Windows SDK, Git and vcpkg. A public build needs neither the private modules nor the Discord Social SDK.

Install stable Rust with Cargo for the `x86_64-pc-windows-msvc` target. CMake looks for `cargo` during configuration and builds the replay library even when tests are off. Run `cargo test --release --locked` from `replay-analysis/` to test it with the same static runtime settings.

There's no native Linux build. To run OmniStats on Linux, see the [Linux guide](LINUX.md).

## Set up vcpkg

Use a current bootstrapped vcpkg checkout. Local builds intentionally do not force the repository to contain a particular historical vcpkg commit, so existing developer installations continue to work.

```powershell
git clone https://github.com/microsoft/vcpkg.git "$HOME\src\vcpkg"
& "$HOME\src\vcpkg\bootstrap-vcpkg.bat" -disableMetrics
$env:VCPKG_ROOT = "$HOME\src\vcpkg"
```

The dependency baseline is pinned in `vcpkg.json`.

## Optional Discord Social SDK

CMake enables Rich Presence on first configure if it detects the SDK or its archive. Set `-DOMNISTATS_ENABLE_DISCORD=OFF` to omit the SDK, runtime DLL and Rich Presence controls. To add the SDK to an existing build tree, reconfigure with `-DOMNISTATS_ENABLE_DISCORD=ON`.

The SDK files can be placed under `Client/third_party/discord-social-sdk/discord_social_sdk`, or provided as `DiscordSocialSdk-1.10.19337.zip`. CMake looks in `third_party/discord-social-sdk` first, then `%USERPROFILE%\Downloads` by default. For another location, set the `OMNISTATS_DISCORD_SDK_ARCHIVE` environment variable or pass `-DOMNISTATS_DISCORD_SDK_ARCHIVE=<path>` when configuring. If using the archive, CMake verifies SHA-256 `d784097504685953849cc2842561d8a8013326fe0b8df65a1de63ddefde62045` before extracting the Windows x64 release headers, library, DLL, and notices.

The application uses desktop Rich Presence through local Discord IPC without calling `Client::Connect`, requesting OAuth scopes, or handling Discord tokens. The SDK runtime `discord_partner_sdk.dll` is copied beside the application and included in the MSI. Voice libraries and noise-suppression models are not used or packaged.

GitHub Actions runs formatting and secret scans only. Build and test locally. The maintainer's `deploy.ps1` builds the Windows release and runs its offline tests before packaging. Do not commit the SDK archive or credentials to the repository.

## Configure, build, and test

```powershell
cmake --preset windows-release -DOMNISTATS_ENABLE_DISCORD=OFF -DOMNISTATS_USE_PRIVATE_SERVICES=OFF -DOMNISTATS_USE_PRO_MODULE=OFF
cmake --build --preset windows-release
ctest --preset windows-release --output-on-failure
```

For Visual Studio 2026, use CMake 4.2 or newer and the matching presets below. These use `out/windows-release-vs26/`, separate from the Visual Studio 2022 build in `out/windows-release/`.

```powershell
cmake --preset windows-release-vs26 -DOMNISTATS_ENABLE_DISCORD=OFF -DOMNISTATS_USE_PRIVATE_SERVICES=OFF -DOMNISTATS_USE_PRO_MODULE=OFF
cmake --build --preset windows-release-vs26
ctest --preset windows-release-vs26 --output-on-failure
```

The normal test suite is offline and deterministic. Tracker parsing and worker behavior remain covered without making live third-party requests during tests.

### Release checks

To check the public build without either private module, run this from the client repository. It uses a separate build tree so it won't disable modules in your normal build.

```powershell
Import-Module .\tools\release\ReleaseChecks.psm1
Invoke-ReleaseBuild $PWD.Path "$PWD\out\public-check" -Public
.\tests\integration\Test-ReleaseChecks.ps1
```

The maintainer's deployment script checks a clean client checkout, the exact Pro and private service commits recorded in it, and the clean Web commit used for the frontend refresh. It requires `resources/whats-new.txt` to start with the version in `vcpkg.json`. Both build configurations must pass CTest. The official build also requires the Pro and service suites and runs the Rust tests. For installer or updater changes, run the Windows upgrade lab against the previous release and the signed candidate before publication.

Use `-PrepareOnly` for a signed candidate without publishing. Set `OMNISTATS_SIGNING_DIR` to the signing directory outside the workspace. Keep `out/releases/vX.Y.Z/` and the matching verification tool under `out/official/vX.Y.Z/Release/`. The signed manifest records the source revisions. To publish or resume after an interruption, rerun the same command without `-PrepareOnly` from those revisions. It verifies the saved files without signing again. If the bundle is missing, restore it rather than rebuilding a published version. Changed installer bytes require a new version.

`OMNISTATS_OFFICIAL_RELEASE=ON` requires both private modules, Discord, tests and the updater. The public build is for local use and cannot supply the installer inputs.

CMake generates `THIRD_PARTY_NOTICES.txt` using the locked Windows Cargo dependency tree. The file distinguishes build tools from runtime crates and references identical license texts by number. When a published crate omits the text, check its `.cargo_vcs_info.json` revision and preserve the original terms and attribution in `cmake/licenses/`. The source links and version checks live in `cmake/ThirdPartyNotices.cmake`. An unknown missing or empty license stops configuration.

### Optional live network tests

The `CurlRealNetworkTest` cases contact `httpbin.org` and are skipped by default. Run them explicitly when validating the HTTP stack:

```powershell
$env:OMNISTATS_RUN_NETWORK_TESTS = "1"
ctest --preset windows-release --output-on-failure
Remove-Item Env:\OMNISTATS_RUN_NETWORK_TESTS
```

## Editing the UI without rebuilding

Release builds embed `resources/rml/*.rml` and `omnistats.rcss`. To iterate on them, point OmniStats at a folder of editable copies and press **Ctrl+Shift+R** in the OmniStats window to reload:

```powershell
$env:OMNISTATS_RML_DIR = "$PWD\resources\rml"
.\out\windows-release\Release\OmniStats.exe
```

Debug builds read from the source tree automatically. The hotkey reloads the stylesheet, reapplies the theme colors, and reloads the Insights and first-run documents. Widget markup built in C++ still needs a rebuild.

## Useful CMake options

| Option | Default | Purpose |
| --- | --- | --- |
| `BUILD_TESTING` | `ON` | Builds the unit and integration test executable. |
| `OMNISTATS_ENABLE_DISCORD` | Auto-detected | Includes Rich Presence and requires the Discord SDK. |
| `OMNISTATS_OFFICIAL_RELEASE` | `OFF` | Requires the installer components and test targets. |
| `OMNISTATS_BUILD_BENCHMARKS` | `OFF` | Builds the Google Benchmark executable. |
| `OMNISTATS_BUILD_FUZZER` | `OFF` | Builds the fuzzing executable. Requires the clang-cl toolset on Windows (`-T ClangCL`); plain `cl.exe` cannot link libFuzzer. |
| `OMNISTATS_BUILD_UPDATER` | `ON` | Builds `OmniStatsUpdater.exe`. |
| `OMNISTATS_ENABLE_LOW_LEVEL_HOOK` | `OFF` | Enables the retired low-level keyboard-hook path for local testing only. |
| `CMAKE_DISABLE_PRECOMPILE_HEADERS` | `OFF` | Disables the RmlUi PCH. RmlUi sources explicitly include the shared header, so both configurations are supported. |
| `ENABLE_SANITIZERS` | `OFF` | Enables supported sanitizer instrumentation. |
| `ENABLE_TSAN` | `OFF` | Enables ThreadSanitizer on supported non-MSVC toolchains. |
| `ENABLE_COVERAGE` | `OFF` | Enables coverage instrumentation on supported non-MSVC toolchains. |

The supported installer definition is under `tools/installer/wix`. Release binaries should be built and tested from a clean commit before packaging.

## Developer tooling

Release signing tools live under `tools/release/`. Signing keys and certificates stay outside the repository. Benchmarks live under `tests/benchmarks/` and build separately from the unit tests when `OMNISTATS_BUILD_BENCHMARKS=ON`.

To enable the staged-file formatting hook, run this from the client repository:

```powershell
git config core.hooksPath .github/hooks
```
