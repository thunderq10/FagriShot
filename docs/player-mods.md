# Mods

FagriShot can lay the files of mods over the game. Your extracted RomFS stays as it is: at each **Play**, the game gets a list of folders to look in first.

## Using mods

- **Add mod** takes a `.zip`, `.7z` or `.rar` file, **Add folder** an unpacked folder. You can also drop either on the window. The launcher unpacks it to a private place, checks it and shows what is inside. Nothing is added until you confirm.
- **Play with mods** switches all mods at once. If the game misbehaves, turn it off and try again. Every start also keeps a [backup of your saves](storage.md).
- The list is the load order. When two mods change the same file, the game uses the one further down. **Details** shows how many files come from another mod instead.
- With **Arabic text preview** on, the Arabic text comes after all mods. Where a mod changes the same text table or menu layout, both are combined: a text that the mod adds or changes keeps the mod's words, all others are Arabic. Arabic fonts and lettering replace those of a mod.
- **Remove** moves the mod's folder to the Recycle Bin. You cannot add or remove mods while the game runs. Switching and sorting apply at the next start.

**Find mods** shows what players share for this game on [GameBanana](https://gamebanana.com/games/26274). The launcher contacts the site only while you use that page. For each file it reads the site's list of contents and says whether it can be used:

| Label | Meaning |
| --- | --- |
| Can be used | The file contains game files only. |
| Partly usable | It contains game files and program code. The code is left out, so parts may not work. |
| Cannot be used | It contains program code only. |
| Contents unknown | The site does not show a mod inside. The launcher checks the file after the download. |

A file can be downloaded only when GameBanana's own scan calls it clean, and it is used only when its checksum matches. When an archive says nothing about itself, your list shows the name, version and author from its page. Mods that carry a content warning are left out. The labels describe the contents of a file. They are no promise that a mod works well, or together with another one.

## What is not supported

Program code in a mod is never run: `exefs` patches (`.ips`, `.pchtxt`), replaced modules such as `subsdk9`, and DLL files. FagriShot compiles the game ahead of time, and a DLL would run with all rights of your Windows account. Archives with a password, links to other places or unsafe file names are refused.

New shaders are not supported either. FagriShot prepares the game's shaders when it builds the game. A mod that only changes settings in the shader files works. One that brings new shader code can leave parts of a scene undrawn.

## For people who make mods

The layout is the one emulators and the [original port](foundation.md) use:

```text
My Mod/
  mod.json          optional
  thumb.png         optional picture, up to 2 MB (.png, .jpg or .webp)
  romfs/
    UI/...          files at the same path as in the game's RomFS
```

```json
{ "name": "My Mod", "version": "1.0", "author": "You", "description": "What it changes." }
```

An archive can hold one mod or several folders like this. The player then chooses which ones to add. A newer version with the same name replaces the installed one and keeps its place in the list. The old copy goes to the Recycle Bin.

The folder is `%LOCALAPPDATA%\FagriShot\mods`. Mods can also be placed there by hand, up to four levels deep. A new folder is on, unless its name starts with `-` or `_`. The launcher keeps the order and the switches in `settings\mods.json` and never renames your folders.
