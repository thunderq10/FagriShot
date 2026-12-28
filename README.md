# FagriShot

**English** · [العربية](README.ar.md)

**Play Fire Emblem: Fortune's Weave in Arabic on Windows.**<br>
A project by [thunderq10](https://github.com/thunderq10)

FagriShot runs the game from the files of your own copy and puts all of its text into Arabic: the story, battles, menus and support conversations, down to the title logo and the tutorial pictures. If you'd rather have the original text, it's one switch in the launcher.

The launcher is available in Arabic and English, with a mods page and settings for 4K, 60 and 120 FPS.

**[Download FagriShot 0.6.1 for Windows](https://github.com/thunderq10/FagriShot/releases/latest/download/FagriShot-Windows-x64.zip)** · [What's new](https://github.com/thunderq10/FagriShot/releases/latest)

![The FagriShot launcher in English, ready to play](https://raw.githubusercontent.com/thunderq10/FagriShot/master/docs/images/launcher-en.png)

## Getting started

1. Extract the whole ZIP and open **FagriShotLauncher.exe**.
2. Select your **ExeFS** and **RomFS** folders. Both have to come from update **131072**: ExeFS with `main` and `main.npdm`, RomFS with the update merged in.
3. Click **Build game code**. The launcher checks your files, builds the game and prepares the shaders. Depending on your hardware, this can take 15 minutes or more.
4. Turn on **Arabic text preview** and click **Play**.

After that, you just open the launcher and click **Play**. Leave the two game folders where they are, because the game reads from them every time you play. On the first start the game shows a notice about autosaving. Press **Enter** to continue.

You can play with a controller or the keyboard. The keys are listed under **Game setup**. The launcher follows the language of Windows, and you can switch it in the side bar.

### Updating

FagriShot updates itself. When a new version is out, an **Update** button appears in the launcher. One click downloads and installs it, and FagriShot opens again. Your saves, settings, mods and game files stay as they are.

Some versions bring a new game engine, like 0.6.1. The launcher then asks you to click **Build game code** once more before you can play.

Versions before 0.6.0 can't do this yet. Extract the new version into its own folder once and open its launcher.

### What you need

- Your own copy of the game for Nintendo Switch 2. FagriShot doesn't include any game files.
- Windows x64, tested on Windows 11.
- A graphics card and driver with Vulkan 1.3. So far, only an RTX 4090 laptop has been tested.
- The [Microsoft Edge WebView2 Runtime](https://developer.microsoft.com/en-us/microsoft-edge/webview2/#download). It is part of Windows 11.

If something goes wrong, the launcher shows which step needs attention. **Local files** opens your logs, saves and backups. [Supported game files](docs/inputs.md) · [Saves and backups](docs/storage.md)

## The Arabic version

All of the game's text is translated, 64,503 entries in total. Dialogue runs from right to left, and the place names on the story maps are in Arabic too. The voices stay in the language you choose. While the Arabic text is on, the settings menu inside the game (**F1**) is in Arabic as well.

The translation is machine-made and nobody has proofread it yet, so it may contain mistakes. Some small lettering in the tutorial pictures is still in English. The prologue and Cai's path up to the capital have been played through in Arabic. The later chapters and the other three paths are translated, but haven't been played in Arabic yet.

## Mods

Drop a `.zip`, `.7z` or `.rar` file on the **Mods** page, or use **Find mods** to see what others share on GameBanana. The launcher shows you what's inside before it adds anything. You can switch mods on and off and change their order. If two of them change the same file, the game uses the lower one.

Mods work together with the Arabic text, and your own game files are never changed. Mods with new shaders can leave parts of a scene missing, and mods with program code (`exefs`, DLL files) aren't supported yet. [More about mods](docs/player-mods.md)

## Graphics

**Graphics settings**, next to **Play**, has the window mode, resolution, render scale, frame rate and upscaler. For native 4K, choose **3840 × 2160 (4K)** and **100% (native)**. 60 and 120 FPS are targets. The actual frame rate depends on the scene and your hardware.

Ray-traced reflections are experimental and off by default. They need a graphics card with hardware ray tracing.

<details>
<summary><b>Setting up NVIDIA DLSS</b></summary>

You need an RTX card and four files from NVIDIA. DLSS was last tested with version 0.3.0.

1. Download the [Streamline 2.14.16 SDK](https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip).
2. From its `bin/x64` folder, copy `sl.interposer.dll`, `sl.common.dll`, `sl.dlss.dll` and `nvngx_dlss.dll` into `upscalers/streamline` next to `FagriShotLauncher.exe`.
3. Open **Graphics settings** again, choose **NVIDIA DLSS** and save.

</details>

## What goes online

The game itself never goes online. When the launcher opens, it asks GitHub whether there is a newer version. You can switch that off under **About**. It goes online for anything else only when you click it: an update from GitHub, or **Find mods** on GameBanana. It sends nothing about you or your game.

## About

FagriShot is developed and maintained by **thunderq10**. It's free software under the [GPL-3.0](LICENSE) and builds on the PC port of Fortune's Weave by Goldoire, its fork maintainers and contributors, and on nxrecomp by drakolordx7. [Credits](docs/foundation.md) · [Build it yourself](docs/BUILDING.md) · [Test results](docs/status.md)

This is an unofficial fan project and not affiliated with Nintendo or Intelligent Systems. [Legal](LEGAL.md)
