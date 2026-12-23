# FagriShot

**English** · [العربية](README.ar.md)

Play *Fire Emblem: Fortune’s Weave* on Windows using files extracted from your own legally owned copy of the game. FagriShot supports the tested Nintendo Switch 2 update **131072** and its matching merged RomFS.

**[Download FagriShot 0.5.0 for Windows x64](https://github.com/thunderq10/FagriShot/releases/latest/download/FagriShot-Windows-x64.zip)**

## Start playing

1. Extract the entire ZIP to a folder you can write to. Open **`FagriShotLauncher.exe`**.
2. Use **Browse** to select your **ExeFS** and **RomFS** folders on any accessible drive. Alternatively, place folders named `exefs` and `romfs` beside the launcher before opening it to have them selected automatically. ExeFS contains `main` and `main.npdm`. RomFS contains the game content merged with update 131072.
3. Click **Build game code** and wait for it to finish. The launcher checks your files, builds the game on your PC and prepares the shaders.
4. Click **Play**. On later visits, open the same launcher and click **Play** again. At the first Autosave notice, press **Enter** or **Space**.

**Updating from an earlier version:** version 0.5.0 has a new engine. After you extract it, open its launcher and click **Build game code** once more. Your saves, settings and mods stay as they are.

### What the laptop needs

- **Windows x64.** The tested configuration is Windows 11 x64. The ZIP includes Python, the Zig compiler and the shader tools. Extract the entire ZIP before opening the launcher, keeping its `tools` folder beside the executable.
- **Microsoft Edge WebView2 Runtime** displays the launcher. If Windows reports it missing, install Microsoft's Evergreen Runtime, then reopen FagriShot. [Microsoft WebView2 download](https://developer.microsoft.com/en-us/microsoft-edge/webview2/#download)
- **A Vulkan 1.3-capable GPU and graphics driver** are required to play. If Vulkan is missing, install the current graphics driver from your laptop or GPU manufacturer. **Local files** shows the Windows Vulkan loader check and available space for the build and caches.

The first build verifies the complete game and prepares its shaders. Later launches reuse the completed build and shader cache under your Windows account. Keep your original game folders accessible. Changed inputs or a filesystem that cannot reliably identify unchanged files may need a full check again.

If setup stops, the launcher shows which step needs attention. For a folder mismatch, check that both folders come from the supported update. **Local files** shows your logs, saves and backup options. [Input details](docs/inputs.md) · [Save recovery](docs/storage.md)

## Arabic text

In **Game setup**, select **Arabic text preview** before clicking **Play**. On the first Arabic launch, FagriShot generates the translated resources from your verified RomFS. Clear the checkbox before launching to return to your usual text language. Voices use the audio language you selected.

The Arabic text for 0.5.0 covers all **64,503 visible message entries** in update 131072. **4,510 entries are in the edited catalog**. The other **59,993 were retranslated from English**: 10,110 interface entries (names, menus, tutorials, items and skills), and 49,883 entries of story, battle, support and quest text, which were then read against the English a second time. All of this text is machine-produced, the second reading included. None of it has been checked by a human reviewer. Dialogue appears from right to left and starts at the right edge of its window. The release also translates the title logo, lettering in all 316 US-English tutorial illustrations, and place names in five map films. Small lettering inside some tutorial screenshots can still appear in English.

The launcher itself is available in English and Arabic. It follows the language of Windows, and you can switch it in the side bar. The in-game settings menu (**F1**) is in Arabic while **Arabic text preview** is on.

## Mods

Open **Mods** and drop a `.zip`, `.7z` or `.rar` file on the window, or choose **Add mod**. The launcher shows what is inside before it adds anything. You can switch each mod on or off and sort the list: if two mods change the same file, the game uses the one further down. The Arabic text always comes last, so it stays complete. Only a text that a mod adds or changes keeps the mod's words. Your own RomFS is never changed.

**Find mods** lists what players share on GameBanana and says for each file, before you download it, whether FagriShot can use it. Mods that replace game files work. Mods that depend on program code (`exefs`, DLL files) do not work yet. [Mods in detail](docs/player-mods.md)

## Graphics settings

Open **Graphics settings** beside **Play** to choose a window or full screen, output resolution, 3D render scale, gameplay frame-rate target and upscaler. For native 4K, select **3840 × 2160 (4K)** and **100% (native)**. Click **Save graphics settings**, then start the game. In-game, **F1 → Graphics → Live render state** shows the actual render and output sizes. The 60 and 120 FPS settings are targets. Performance varies by scene and hardware.

**Experimental ray-traced reflections** is off by default. It requires a Vulkan GPU with hardware ray-query support and traces surfaces visible to the current camera. **Screen-space reflections** controls the game's original reflection effect separately.

For **NVIDIA DLSS**, download the official Streamline 2.14.16 SDK. From its `bin/x64` folder, copy `sl.interposer.dll`, `sl.common.dll`, `sl.dlss.dll` and `nvngx_dlss.dll` into `upscalers/streamline` next to `FagriShotLauncher.exe`. Reopen **Graphics settings**, choose **NVIDIA DLSS** and save. A compatible RTX GPU and driver are required. [NVIDIA Streamline 2.14.16 SDK download](https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip)

## What goes online

FagriShot plays offline. The game itself never goes online. The launcher uses the internet only when you ask it to: **Check for updates** asks GitHub for the newest version, and **Find mods** asks GameBanana. Neither sends anything about you or your game.

## About the project

FagriShot is maintained by **thunderq10** and builds on Goldoire and contributors’ Fortune’s Weave port (release 0.6.1) and drakolordx7’s nxrecomp. The prologue and Cai’s path as far as the capital were played through in Arabic, with battles, saving and loading. The later chapters and the other three paths have not been played in this edition. [Test results](docs/status.md) · [Build from source](docs/BUILDING.md) · [Upstream and credits](docs/foundation.md) · [License](LICENSE) · [Legal](LEGAL.md)
