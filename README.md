<div align="center">
  <img src="docs/assets/x360-native-banner.png" alt="Abstract illustration of a classic console becoming native processor code" width="100%" />

  # x360-native

  **An open research platform for running Xbox 360 software through static PowerPC recompilation.**

  [![Latest release](https://img.shields.io/github/v/release/fabegalo/x360-native?label=release)](https://github.com/fabegalo/x360-native/releases/latest)
  [![Packages: Windows, Linux, macOS](https://img.shields.io/badge/packages-Windows%20%7C%20Linux%20%7C%20macOS-555)](#download)
  [![CI/CD](https://img.shields.io/github/actions/workflow/status/fabegalo/x360-native/ci.yml?branch=main&event=push&label=CI%2FCD)](https://github.com/fabegalo/x360-native/actions/workflows/ci.yml?query=branch%3Amain)
  [![Evidence: Windows x64](https://img.shields.io/badge/evidence-Windows%20x64-107c10)](#current-status)
  [![Experimental](https://img.shields.io/badge/status-experimental-orange)](#current-status)
  [![BSD-3-Clause](https://img.shields.io/badge/license-BSD--3--Clause-blue)](LICENSE)

  [English](README.md) · [Português (Brasil)](README.pt-BR.md) · [Documentation](docs/README.md) · [Contributing](CONTRIBUTING.md)
</div>

> **Experimental software.** Windows x64 is the only platform with end-to-end evidence, results depend on the exact dashboard and game version, and no game is certified as fully functional. Version 1.45.8 is the current release on the stable channel; stable names the release channel, not a compatibility claim.

## See it running

| Original Dashboard 17559 · Home | Dashboard 17559 · Games tab |
|---|---|
| ![Dashboard 17559 home screen](docs/evidence/native-n2-2026-10-14/xenos-home.png) | ![Dashboard 17559 games tab with the My Games tile](docs/evidence/native-n2-2026-10-14/native-games.png) |
| **Castle Crashers** · main menu | **Forza Horizon** · open road with HUD |
| ![Castle Crashers main menu](docs/assets/screenshots/castle-crashers-menu.jpg) | ![Forza Horizon car on a mountain road with HUD and minimap](docs/assets/screenshots/forza-horizon-driving.jpg) |
| **Forza Horizon 2** · title screen (Generic AOT) | **Minecraft** · tutorial world (Generic AOT) |
| ![Forza Horizon 2 title screen](docs/assets/screenshots/forza-horizon-2-title.jpg) | ![Minecraft Xbox 360 Edition tutorial world](docs/assets/screenshots/minecraft-tutorial-world.jpg) |

<sub>Real captures from local test sessions, 13–27 October 2026, with the default Xenos D3D12 backend. The Games tab capture uses the experimental Native D3D12 backend. They show states that were reached, not certified gameplay or performance. Game and dashboard imagery belongs to its respective owners.</sub>

## What is x360-native?

x360-native analyzes the original PowerPC code **before** launch, generates C++ and compiles it into a native PC executable. No JIT or instruction interpreter runs in the main path. A compatibility runtime, built on [ReXGlue v0.12.0](https://github.com/rexglue/rexglue-sdk/releases/tag/v0.12.0), still recreates the console services and translates Xenos graphics work to the host GPU. Compiling a game does not make it playable.

The **original Xbox 360 dashboard** is a target in its own right: boot, navigation, My Games, launching a prepared game and returning to the dashboard are tracked as compatibility flows. The desktop app imports and prepares your local content; it does not replace the dashboard.

<a id="current-status"></a>

## Current status

Primary configuration: **Windows x64 with the Xenos D3D12 backend.** Release 1.45.8 also ships packages for Windows ARM64, Linux x64 (including Steam Deck), Linux ARM64 and macOS (Apple Silicon and Intel), each built and checked on a matching GitHub-hosted runner. A package is not runtime evidence: no dashboard or game flow has been demonstrated on those targets.

| Target | Reached | Not yet certified |
|---|---|---|
| **Dashboard 17559 (Metro)** | Original intro and audio, navigation, My Games, local profiles, Guide, game launch and return | Several system services and settings are partial; one local user in slot 0 |
| **Castle Crashers** | Launch from 17559, menu, input, rendering, return to the dashboard | Campaign, entitlement, save/load |
| **Forza Horizon** | Driving with input and audio, Guide/Xbox Home return to 17559 | Campaign, save/load |
| **Minecraft** | Trial tutorial, movement and block breaking (Generic AOT) | Save/reload, sustained play |
| **Forza Horizon 2** | Initial drive with HUD, minimap and input (Generic AOT) | Campaign, save/reload, sustained play |
| **Motocross Madness** | Tutorial movement and objectives | Full My Games/profile/Guide flow, races, save/load |
| **Charlie Murder** | AOT preparation and My Games routing; reached NetCF bootstrap | XNA initialization, rendering, gameplay |
| **Dashboard 6717 (Blades)** | Builds; historical navigation | Matching font/resource missing; diagnostic only |
| **Native D3D12 / Vulkan** | Experimental execution and synthetic GPU contracts | Gameplay performance; Xenos results do not transfer |

**No listed game is certified as Playable or Fully Functional.** The [compatibility matrix](docs/compatibility.md) has the evidence and limits per title and version, and [STATUS.md](STATUS.md) the dated log.

<details><summary><strong>What the compatibility labels mean</strong></summary>

| Label | Meaning |
|---|---|
| **Identified / Imported** | Content was recognized or added to the local library. |
| **Compiled** | A native build completed. The program may still fail at launch. |
| **Boots** | The original program started; nothing more is implied. |
| **Renders** | A visual scene was observed. Input, audio, progression and persistence may be missing. |
| **In-game** | Some gameplay was reached. This does not imply sustained playability. |
| **Playable** | Sustained gameplay and progression were validated, including input and persistence. No game has this yet. |
| **Fully Functional** | All relevant end-to-end flows are verified. No game or dashboard is claimed fully functional. |

</details>

## Download

**[Download x360-native 1.45.8](https://github.com/fabegalo/x360-native/releases/tag/v1.45.8)** · [release notes](docs/releases/1.45.8.md)

| System | Architecture | Package |
|---|---|---|
| Windows | x64 | `x360-native-1.45.8-windows-x64.zip` |
| Windows | ARM64 | `x360-native-1.45.8-windows-arm64.zip` |
| Linux / Steam Deck | x64 | `x360-native-1.45.8-linux-x64.tar.gz` |
| Linux | ARM64 | `x360-native-1.45.8-linux-arm64.tar.gz` |
| macOS | Apple Silicon / ARM64 | `x360-native-1.45.8-macos-arm64.zip` |
| macOS | Intel / x64 | `x360-native-1.45.8-macos-x64.zip` |

1. Download the archive for your system from the Release page (not GitHub's "Source code" archive). Check its SHA-256 against the digest shown by GitHub for that asset.
2. Extract the whole archive into an empty folder and start the launcher: `x360-native.exe` on Windows, `./x360-native` on Linux (X11 or Wayland) and on macOS (from Terminal; the package is not notarized). Keep the `data/` folder next to it: it holds your library, preparations and settings.
3. Import the dashboard files and games you are authorized to use. The app identifies them and reports what is missing or unsupported.
4. Prepare the dashboard and the games you want to try. Pinned tools are downloaded with your consent and the code is compiled locally; some Microsoft C++ build components may need their official installer.
5. Start the original dashboard, open **My Games** and launch a prepared game.

On Windows the installation folder can be deep and use Unicode names (checked at 337 characters, 363 bytes); a network share or a file system without junctions can import but not prepare titles.

The package contains no Xbox content. Imported or prepared does not mean a game will run, and first use on a clean Windows install is not yet verified. More in the [preparation guide](docs/guides/desktop-preparation.md).

**Updating:** the launcher checks the public GitHub Releases list and offers newer stable versions, keeping profiles, saves and imported content. To update by hand, back up `data/` and extract into a new folder rather than over an active installation. Prepared titles may need to be prepared again when the SDK or runtime changes.

**Storage (development builds):** the launcher's **Storage** page measures file sizes in GB by category, including external build caches and configured user folders. It offers confirmed deletion of logs, one content's preparation, or its complete user data; use the Library to remove imported games. Original sources and the shared SDK are protected.

**User backups (development builds):** **Back up user data** creates a new folder, verifies every file with SHA-256 and records the stores in `backup.json`. Complete user folders include their profiles, avatars, saves, caches and content copies; separate originals and builds are excluded. On another PC, use **Import backup**, select the backup folder and a store, then **Restore folder**. The current PC's storage paths are used. Replacing a store requires confirmation and preserves its previous data in a sibling `before-restore` folder. Close console sessions before backup, restore or cleanup.

## How it works

![x360-native architecture: local content is statically recompiled, then runs with compatibility services and host graphics translation](docs/assets/architecture.svg)

1. **Bring your own files.** Inputs are identified by SHA-256 and matched to a dashboard or title profile.
2. **Recompile ahead of time.** PowerPC code becomes C++ and then a native build.
3. **Run with the compatibility runtime.** Kernel/XAM services, storage, input and audio are reimplemented; Xenos commands and shaders are translated to the host GPU. The original Microsoft kernel and firmware are not booted.
4. **Validate the real flow** for each dashboard version and game build.

More: [architecture and decisions](docs/architecture.md) · [universal library](docs/guides/universal-library.md) · [content layout](docs/guides/content-layout.md)

## Roadmap

Goals, not promises:

- Dependable first-time installation and preparation on a clean Windows system.
- More original dashboard versions, each with its own matching resources and evidence.
- Better profiles, Guide, XAM services and real game save/load.
- More titles through generic AOT improvements.
- Linux, macOS and ARM64 as separate targets with their own end-to-end validation.

Progress lives in the [functional checklist](docs/CHECKLIST_FUNCIONAL_x360-native.md).

## FAQ

<details><summary><strong>Does "native" mean no emulation?</strong></summary>
No. The game's PowerPC code is compiled ahead of time, but console services and the Xenos graphics pipeline still need compatible implementations; GPU commands and shaders are translated for the host.
</details>

<details><summary><strong>Can I play every Xbox 360 game?</strong></summary>
No. Importing, identifying or compiling a game does not mean it boots or is playable. Check the exact title and version in the compatibility matrix.
</details>

<details><summary><strong>Can I use any dashboard files I find?</strong></summary>
No. Use legally obtained files, and keep each dashboard's original modules with its matching version profile. A component from another version may be incompatible even when its filename or exports match.
</details>

<details><summary><strong>Does it support Linux, macOS or ARM?</strong></summary>
Release 1.45.8 has packages for Windows ARM64, Linux x64/ARM64 and macOS ARM64/x64, but current end-to-end evidence is for Windows x64 only. A package that builds and passes its checks on another platform does not establish runtime support there, and Steam Deck gameplay is not certified.
</details>

<details><summary><strong>Are saves, Xbox Live, multiplayer and peripherals supported?</strong></summary>
Local profile and storage flows are implemented in part, but commercial game save/load is not certified. Xbox Live, online multiplayer and special peripherals are out of scope.
</details>

<details><summary><strong>Why does a title stop after compiling?</strong></summary>
It may depend on a missing PowerPC function, an unimplemented XAM/kernel export, an unsupported resource or runtime behavior not yet reproduced. These failures stay visible instead of being treated as compatibility.
</details>

<details><summary><strong>Does the project distribute Xbox software?</strong></summary>
No. Never submit games, dashboards, XEX files, fonts, firmware, saves, proprietary assets or code generated from proprietary binaries.
</details>

## Contributing

Documentation, reproducible bug reports, synthetic tests, compatibility evidence and focused fixes are welcome. Read [CONTRIBUTING.md](CONTRIBUTING.md) first. When reporting a compatibility issue, include the exact content version/hash, project revision, platform, steps and sanitized logs, never proprietary content or personal data. Use Conventional Commits (`docs(readme): clarify compatibility status`). Security reports follow [SECURITY.md](SECURITY.md).

## Documentation

| Start here | What it covers |
|---|---|
| [Project status](STATUS.md) | Current evidence, recent changes and known limits |
| [Compatibility matrix](docs/compatibility.md) | Per-dashboard and per-game results |
| [Architecture](docs/architecture.md) | Static recompilation, runtime boundaries and process model |
| [Dashboard](docs/dashboard.md) | Original interface, modules, profiles and launch/return evidence |
| [Build guide](docs/guides/BUILDING.md) | Developer prerequisites and local build workflow |
| [Performance](docs/performance.md) | Measurement policy and roadmap |
| [Documentation index](docs/README.md) | All engineering documents and reports |

## License

Project code is licensed under [BSD-3-Clause](LICENSE). Dependencies keep their own licenses; see [third-party notices](THIRD_PARTY_NOTICES.md) and the [license audit](docs/reports/maintenance/LICENSE_AUDIT.md). x360-native is independent and not affiliated with or endorsed by Microsoft. Xbox names and marks belong to their owners. Recompilation does not grant rights to redistribute original software or assets.

Thanks to the [ReXGlue project](https://github.com/rexglue/rexglue-sdk) and its contributors, and to the Xenia work on which ReXGlue's compatibility runtime is based.
