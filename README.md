# x360-native

[Português (Brasil)](README.pt-BR.md) · [Setup guide](https://fabegalo.github.io/native-projects/tutorials/#x360-native) · [Downloads](https://github.com/fabegalo/x360-native/releases) · [Test results](STATUS.md)

Run the original Xbox 360 dashboard and selected games on a PC. x360-native compiles PowerPC code ahead of time with ReXGlue.

<p align="center">
  <img src="docs/assets/screenshots/forza-horizon-driving.jpg" alt="Forza Horizon on a mountain road" width="49%" />
  <img src="docs/assets/screenshots/minecraft-tutorial-world.jpg" alt="Minecraft tutorial world" width="49%" />
</p>

<p align="center">
  <img src="docs/assets/screenshots/keflings-gameplay.png" alt="Building on the ice in A World of Keflings" width="49%" />
  <img src="docs/assets/screenshots/most-wanted.png" alt="Green car in Need for Speed Most Wanted" width="49%" />
</p>

*Forza Horizon and Minecraft above. A World of Keflings and Need for Speed Most Wanted below, captured on December 19 and 20, 2026.*

## Current status

Windows x64 with Direct3D 12 has demonstrated the full route from Dashboard 17559 into a game and back. Other platforms have build checks. Compatibility depends on the exact title and revision.

## Getting started

1. Download the archive for your OS and CPU. Check its SHA-256 against the release, then extract it into an empty folder.
2. Launch `x360-native.exe` on Windows or `./x360-native` from a terminal on Linux or macOS. Keep `data/` beside the launcher.
3. Import Dashboard 17559, both console fonts and your game. Prepare the dashboard and the title locally, then launch the dashboard. The first preparation may download build tools with your consent.

For add-ons, select your dashboard, then open **Library → game → DLCs & updates**. Choose **Install DLC** for an original Xbox 360 marketplace package or **Install DLC folder** for a collection. The launcher checks the game ID and skips unrelated files. Start the game from that dashboard. Some add-ons require a particular game update or license.

To update a game, choose **Install Title Update**, select the original package for your edition and click **Prepare** again. The launcher preserves the original game and saves. Initial support covers automatically prepared games with one executable and packages containing only `default.xexp`.

**License mask** sets the runtime's `license_mask` for the selected game: the license bits reported when the game asks for its licenses. Use it only for licenses you own. The runtime default is `0`; **Use default** removes your value. The game package is never changed, and the change applies from the next session.

Use only files you have permission to use. Games, console firmware and keys are not included.

[Compatibility](docs/compatibility.md) · [Dashboard](docs/dashboard.md) · [Saves](docs/save-storage.md) · [Performance](docs/performance.md) · [Documentation](docs/README.md) · [Contributing](CONTRIBUTING.md)

Project code is licensed under [BSD-3-Clause](LICENSE). Dependencies keep their own licenses; see [third-party notices](THIRD_PARTY_NOTICES.md) and the [license audit](docs/reports/maintenance/LICENSE_AUDIT.md). x360-native is independent and not affiliated with or endorsed by Microsoft. Xbox names and marks belong to their owners. Recompilation does not grant rights to redistribute original software or assets.

Thanks to the [ReXGlue project](https://github.com/rexglue/rexglue-sdk) and its contributors, and to the Xenia work on which ReXGlue's compatibility runtime is based.
