# Windows player package

Download the complete **FagriShot-Windows-x64.zip** for Windows 11 x64 and extract it into its own writable folder. The ZIP includes the launcher, compiler, Python, shader translator, validator and Arabic translation pack. The launcher uses Microsoft Edge WebView2, and the game requires a Vulkan 1.3-capable graphics driver. [Download the Windows player](https://github.com/thunderq10/FagriShot/releases/latest/download/FagriShot-Windows-x64.zip)

1. Extract the complete ZIP and open **FagriShotLauncher.exe**. Browse to the **ExeFS** and merged **RomFS** from your own copy of update **131072**, or place them beside the launcher as `exefs` and `romfs` for automatic selection.
2. Click **Build game code** to check your files, compile the game locally and prepare its shaders. Checking the folders can take several minutes.
3. For Arabic, select **Arabic text preview** in **Game setup**. Click **Play**. On later visits open the same launcher and click **Play** again.

The Arabic text for 0.6.0 covers all 64,503 visible message entries: 4,510 in the edited catalog and 59,993 retranslated from English (10,110 of the interface, 49,883 of the story, battles, support talks and quests). All of it is machine-produced. None of it has been checked by a human reviewer. The first Arabic launch builds the text, fonts and illustrations from your files. The guides cover native 4K, frame-rate targets, optional NVIDIA DLSS and experimental ray-traced reflections. [English player guide](../README.md) · [دليل التشغيل بالعربية](../README.ar.md)

## Saves and updates

**Local files** shows the paths to your logs, saves and backups.

From 0.6.0 on the launcher installs new versions itself. It asks GitHub for the newest release, downloads `FagriShot-Windows-x64.zip` into the folder `.update` beside the launcher, compares it with the SHA-256 that GitHub gives for it, and unpacks it there. Every file has to match `player-package.json`, the package's own list, and the new version has to start once. Only then does the window close, and a helper exchanges the entries of the package by renaming them. If anything stands in the way, the exchange is undone and the installed version opens again. After a crash or a power cut in the middle, the next start does the same. What does not belong to the package stays where it is, such as `exefs`, `romfs` and `upscalers`. A file of yours inside one of the package's folders goes back to its place in the new one, or to `kept-from-<version>` if the new version brings a file with that name. A file of the package that you changed is kept there as well, except under `tools` and `licenses`.

To install a version by hand, extract the new player into a fresh folder and use the same Windows account. Older releases kept the build in the extracted player. Keep that folder available so the new launcher can import a compatible build from the location used on your last Play. If you built with an older release and never opened the game, open the game once from that release before upgrading, or extract the update into that installation with its `work/private` folder in place. [Save backup and recovery](storage.md)

## Packaging from source

The Windows release builder is `scripts/package_player.py`. Its `--arabic-campaign <folder>` option takes a campaign manifest and the compressed translation tables. It checks each table against its SHA-256. The extracted-player verification reads every table with the bundled Python. Reviewed entries in `fagrishot/arabic_data/*.json` take precedence when the source fingerprints match.

To build the same Arabic catalog into a player, extract the official release and pass its `fagrishot/arabic_data/campaign` folder to the builder. From a checkout with the native launcher, runtime and packaging prerequisites built, replace the example folder with your extracted player path.

```powershell
python scripts/package_player.py --arabic-campaign "D:\FagriShot\fagrishot\arabic_data\campaign"
```

To verify an existing player ZIP from a prepared source checkout, run the following command with the path to your download.

```powershell
python scripts/package_player.py --verify-only .\FagriShot-Windows-x64.zip
```

### What later versions have to keep

An installed version fetches, checks and exchanges the next one with its own code. A release that changes one of these points has to set another number under `update` in `player-package.json` (`package_player.py`, `updates.py`). Older versions then ask the player to install it by hand once.

- The tag is `fagrishot-vX.Y.Z`, the file is `FagriShot-Windows-x64.zip`, and the list with the SHA-256 of every file is `player-package.json`.
- `scripts/fagrishot.py update-test`, run with the package's own Python, prints `{"version": "X.Y.Z"}` and writes nothing.
- `FagriShotLauncher.exe` is a single program without files beside it that it needs. Called as `FagriShotUpdate.exe --apply-update <folder> <text>`, a copy of it in `.update` exchanges the files as `.update/plan.json` says and opens the launcher.
- Two versions never have the same launcher. Its size and CRC-32 tell an unfinished exchange from a finished one.
- `exefs`, `romfs` and `upscalers` belong to the player and never become part of the package.

The archive includes the source revision in `SOURCE.txt` and the third-party notices in `licenses/`. [Build from source](BUILDING.md) · [Credits](foundation.md) · [License](../LICENSE)
