# Verification and handoff

The verification host ran Windows 11 x64 with a GeForce RTX 4090 Laptop GPU. FagriShot started from upstream `ba87770fece1066f736e11e81e36b714ec56df0d` and has contained the original project's release 0.6.1 (`3086483`) since version 0.5.0. The results below summarize the local playtests. Screenshots, player files and logs stay in the tester's private workspace.

| Milestone | Evidence or dependency |
| --- | --- |
| **M0 — Foundation established** | Verified host hardware and Vulkan, reviewed six candidate URLs, pinned the title-specific engine and toolchains, identified the executable profile, built native host components and tested intake. |
| **M1 — Actual game recompilation** | The six modules and descriptor matched the pinned update 131072 hashes. The local build linked a Windows x64 executable after translating 149,641 functions and 9,798,033 instructions, with zero instructions reported untranslated. |
| **M2 — Game boot and responsive menu** | The windowed game accepted Return at the Autosave prompt, played the opening movie and rendered the Casual/Classic menu and character creation. The project owner also reported a successful local playtest. |
| M3 — Gameplay | December 2026: the prologue and Cai's path as far as the capital were played through in Arabic, with tactical battles, enemy turns, chapter progression and the base. The later chapters and the other three paths have not been played. |
| M4 — Saves and stability | Campaign saves written by the game were loaded again in later sessions, and saves of 0.4.0 in 0.5.0 and 0.6.1. A save that another program had blocked was finished by the next save, by the next start, and by the first start after the update from 0.4.0. Sustained play of a whole path still needs verification. File-level backup tests use synthetic data. |
| M5 — Player features tested in game | The local 0.3.0 preview rendered Arabic in the Autosave notice and Fortuna’s opening dialogue. NVIDIA DLSS Super Resolution evaluated real scene frames on the test GPU. |
| M6 — Game release candidate | Further campaign, compatibility and recovery evidence is needed. The downloadable Windows player builds the game locally from the tested input pairing. |

## Component and feature matrix

In the local 0.3.0 preview, the opening 3D scene averaged 60 FPS in three consecutive ten-second samples with 4K DLSS output, experimental reflections and Arabic text enabled. The 1% lows in those samples ranged from 54.7 to 55.9 FPS. During the chapter transition the 1% low fell to 21.8 FPS. The window presented at 1280 × 720. Campaign battles and 120 FPS performance still need measurements.

| Area | Status | Verification or dependency |
| --- | --- | --- |
| Input validation, isolated player settings and saves | Implemented and verified with fixtures | Module build IDs, full-file hashes, NPDM, optional base/update CNMT, tree hashing, wrong versions, directory separation and corruption tests. [Input profile](inputs.md) |
| CPU lifter, flags and ABI | Implemented and verified for named fixtures | AArch64 code compiled to native x64 and compared with Unicorn. Includes an unsupported-instruction case with guest PC and instruction bits. [CPU results](cpu-verification.md) |
| Runtime, filesystem, threading, audio, input and Vulkan | Implemented and verified for documented host tests | Windows loaded the runtime ABI. Synthetic GPU draws, readback, service, audio and controller fixtures ran. [Runtime results](runtime-verification.md) |
| Shader translation and disk caches | Verified on the supplied game files and synthetic fixtures | All 11,977 required NVN shaders translated. All 12,009 emitted modules passed Vulkan 1.3 validation. [Shader results](shader-verification.md) |
| GUI setup, file selection, CLI | Implemented and verified in part | The actual Windows WebView2 launcher displayed setup, blocked Play, saved selections under an isolated profile, displayed diagnostics and showed credits. Picker uses the native folder dialog. |
| Updates from within the launcher | Verified with real packages | The launcher downloads, checks, tries out and installs a new version, and undoes an exchange that stops halfway. The records of December 26 and 28 list the trials, the later one with an update that brings a new engine. [How an update works](package.md#saves-and-updates) |
| Game executable and rendering | Windowed Vulkan presentation and keyboard confirmation verified | The guest mounted 252,686 files. With the validated shader outputs, the RTX 4090 Laptop GPU displayed the Autosave prompt and opening cinematic. Private trial receipts identify the enrolled content by its full fingerprints. |
| Backups and restoration | Implemented and verified with fixtures | Atomic replacement, restore recovery, previous-destination backup, retention and corruption checks. In-game save/load, reboot and save-format validation await M4. |
| Launcher graphics settings | Verified in the native Windows launcher | Output resolution, internal render scale, gameplay FPS target, upscaler and screen-space reflections persist across launches. A 60 or 120 FPS target depends on the scene, graphics settings and hardware. |
| NVIDIA DLSS Super Resolution | Verified in game | The RTX 4090 Laptop GPU evaluated scene color, depth and motion using the official Streamline 2.14.16 runtime. Two profiles upscaled 1280 × 720 to 2560 × 1440 and 2560 × 1440 to 3840 × 2160. The latter used a 60 FPS gameplay target and presented the 4K game image in a 1280 × 720 test window. |
| Experimental hardware ray-traced reflections | Verified on the RTX test GPU | The runtime builds a mesh from camera-visible depth and traces Vulkan rays against it before upscaling. With Arabic text and 4K DLSS output enabled, one opening-scene frame produced 5,101 sampled rays, 1,190 triangle intersections and 1,173 changed sampled colors. Geometry outside the camera depth buffer cannot appear in these reflections. |
| Arabic text preview | Verified in game as far as the capital | All 64,503 visible entries have Arabic text. The prologue and Cai's path as far as the capital were read in the running game: dialogue, battles, base, shops, quests and tutorials. Dialogue, help boxes and quest texts start at the right; epilogues and theatre texts got the same setting without having been seen. The rest was checked as text only. No human reviewer has read it. Audio uses the game’s voice language. |
| Mods | Verified in game | The runtime took a replaced title logo from a mod with Arabic text off. With Arabic text on, two mods loaded and the Arabic files stayed on top. A mod that changed one message kept that message, and all others stayed Arabic. Two published mods were downloaded with Find mods and played with Arabic text on: Weapon Durability (game data, .zip) and NoOutlines (shader settings, .7z). Archives, order, switches, downloads and unsafe archives have automated tests. Other published mods have not been tried. [Mods](player-mods.md) |
| Launcher in Arabic | Verified in the native Windows launcher | Every text exists in both languages. The window test opens each page from right to left. |
| Upstream save import, DLC, multiple compatible profiles | Blocked by format and version evidence | Need matching local files and a verified round-trip. |
| Linux and Steam Deck | Unsupported in the current package | The integrated game target links for Windows. Wine/Proton compatibility and a native Linux build have separate verification requirements. |

Apart from the comparison of 0.5.0 with 0.4.0 below, no game benchmark or frame-rate claim is available. Record the revision, input hash, save/scene, machine and driver, resolution, settings and cache state when the first timed game scene runs.

## Session record, December 28, 2026: version 0.6.1

This version brings a new engine, built from commit `5f0d389` with the same pinned sources as before (`fefw_rt.dll`, SHA-256 `76f72860be856d8df7fc992e7a86fffd54c70e868b6867ea2e9c17282100d41e`). The recompiler and the shader extraction changed as well. Every player therefore builds the game once more.

An automated scan of commit `5d9e2ff` had reported six weaknesses in code that reads files. Each one was checked by reading the code. No harmful files were made or run, so the effects below follow from the code. All six mistakes were real, and this version fixes them. Playing does not lead to any of them, and nothing that FagriShot downloads or installs brings such a file along. Only the second one could follow from an accident: a power cut or a full drive while the game writes that file.

| Reported | What was wrong | What it takes | Now |
| --- | --- | --- | --- |
| Shader pack | A position and a length were added up before they were compared with the size of the file. A very large position made the sum small again, and the engine then read outside its memory. | A changed `spirv.preload.pack`. The engine writes this file itself. | The sum is never formed. Every part has to lie inside the file. |
| Pipeline key file | Counts and buffer numbers from `pipeline_keys.bin` were used as they were, for reading and for writing next to an array of 16. The game could fail at every start. | A changed file, or one whose last write was cut short. | Every key has to be one that a draw can ask for. A damaged file is written again with its good keys. |
| Folders in circles in a `.nup` package | The shader extraction followed them without end. | A changed package. FagriShot takes extracted folders only and compares them with known fingerprints first. | A walk ends when it needs more entries than the package has. |
| Folders listed again and again in a `.nup` package | The engine listed their contents each time, more with every level. | The same. | The same rule in the engine, and in `nup.rs`, which is not part of the FagriShot launcher. |
| Very deep save folders | The backup before Play called itself for every level, up to Python's limit. Play then stopped with an unreadable error. The saves stayed as they were. | About 500 folders inside each other, or paths longer than Windows allows by default. The game makes three folders with short names. | The depth does not matter any more, and neither do long paths. Where other folders are nested too deeply, the launcher says so. |
| Cut-off tables in a game module | The recompiler stopped with an internal error. | A damaged module. The launcher compares all modules with known fingerprints before it builds. | The error names the damaged part. |

Three small engine corrections came along. A save is decided also when another program has locked the old file at that very moment, and is finished when the file is free. Arabic dialogue keeps being typed from the right after many skipped scenes. The list of saves no longer stops at a folder above the saves whose name contains `.work.`.

| Run | Result |
| --- | --- |
| Project tests | 276 Python tests, 1 skipped, none failed. 16 tests of the native launcher code and the window test in the real launcher, off screen. |
| Native tests | All 172 groups passed with the programs of the final engine build: 1,169 and 707 cases, none failed. 30 and 111 cases were skipped, most because they need the shaders of another game. |
| Save code | All 26 long tests passed. They compare what the game was told with what is on disk while other programs hold, lock and delete files and the process is killed: 447 kills while saving and more than 850 random histories. No save was mixed, and none was lost without a reported error. |
| Real files | None of 1,363 recorded pipelines, 36,027 packed shaders and six game modules is refused. The recompiler makes the same code from three modules as before, byte for byte. Thirteen folders of real saves came back the same from backups of 0.6.0 and of the new code, with their times. |
| Update from 0.6.0 | A copy of a real 0.6.0 installation with a built game, settings, backups and saves updated itself in its own window, off screen, in 22 seconds. The new window said that the game has to be built again. **Build game code** then took under 8 minutes, because all 232 compiled parts of the earlier build were used again. Saves, settings and backups stayed the same, byte for byte. **Play** started the game with the Arabic title screen, without an error in the log. A first build in a new profile took 19 minutes with half of the processor, and that game started as well. |
| Unpleasant updates | Twelve cases with the real packages of 0.6.0 and 0.6.1 and a stand-in for GitHub on the same PC: a cancelled download, the launcher killed while downloading and while unpacking, a file in use, a running game, a second open window, the launcher copy beside the built game, a helper that is ended, a new launcher that disappears, something extracted over a stopped update, a folder of 150 characters without long paths, and 40 crashes at random moments of the exchange. Each ended with one complete version and all of the player's files. |
| Play | Off screen, with the final engine and the game that the update had built: a new game up to the first conversation in Arabic, an older battle save loaded, saved, closed and loaded again, and two later saves (the cave, Kai's battle). A save that another program had blocked was finished by the next save and by the next start, also when 0.4.0 or 0.6.0 had left it waiting. Then 21 minutes of automatic play on three saves: one went through Kai's battle to its end and into the talk after it, one fought several rounds, one stayed in menus. Apart from the saves that were blocked on purpose there was no error in the logs. 60 FPS with a target of 60, and no stall over a quarter of a second. |
| Review | Three AI reviewers read the code, each on its own: two the findings of the scan and their fixes, one the other engine corrections. No human reviewer took part. |

That a damaged file is refused was checked in the code and in tests of the limits, not with such files. A real power cut, another PC, exFAT and network drives were not tried.

## Session record, December 26, 2026: version 0.6.0

The engine is the one of 0.5.0, byte for byte (`fefw_rt.dll`, SHA-256 `5ee2f5e38796565e51e629504422fa838c265b1d049d90599d0833b9e49f4035`), so a game built with 0.5.0 stays ready to play.

| Run | Result |
| --- | --- |
| Audit | AI reviewers went through the core and saves, the mods, the Arabic text, the engine, the launcher and the new update code, each on its own, and tried out what they suspected. No human reviewer took part. The two most serious faults were in the save backups: a **Restore** that was interrupted could end with empty saves, and with a wrong clock the newest backup could be the first to go. Both are fixed, and so is nearly everything else. Left for later: four small points of the engine, and 13 names in the theatre menu with a dash that the Arabic title font does not have. |
| Project tests | 266 Python tests, 1 skipped, none failed. 16 tests of the native launcher code. The window test went through 50 steps in the real launcher, off screen, with a complete update among them. |
| Updates with real packages | Twelve cases with packages of 211 MB, a stand-in for GitHub on the same PC, and an installation of its own for each, with files, settings and saves of a player: a normal update, a cancelled one, the launcher killed during the download and during unpacking, a file in use, a running game, a second open window, the launcher copy beside the built game, a helper that is ended at once or while it waits, the new launcher removed before and in the middle of the exchange, something extracted over a stopped update, and a folder of 150 characters with a Python that has no long paths. Every case ended with one complete version and all of the player's files, and the next try installed the update. |
| Crashes during the exchange | 40 at random moments. Afterwards one of the two versions was there completely, every time. |
| Download from GitHub | A copy that took itself for 0.4.9 fetched the published 0.5.0 in 30 seconds and found its checksum right. It then left its own version alone, because 0.5.0 cannot be tried out before it is installed. |
| Play | An untouched 0.5.0 profile was ready to play without a new build. The game started off screen with the new code and showed the Arabic title screen. |

A real power cut, a virus scanner that steps in, exFAT and network drives, and another PC were not tried.

## Session record, December 24, 2026: the engine of version 0.5.0

The engine was built from commit `e93f4b4` with SDL 3.4.20, link-time optimization and the original's optimization profile (`fefw_rt.dll`, SHA-256 `5ee2f5e38796565e51e629504422fa838c265b1d049d90599d0833b9e49f4035`). Everything ran on the test PC named above.

| Run | Result |
| --- | --- |
| Native tests | All 165 groups passed with the programs of the final engine build: 1,165 and 703 cases, none failed. Three groups that depend on time (`crash`, `kernel_threads`, `tt_live`) failed first while other tests kept the PC busy, and passed when repeated alone. 30 and 111 cases were skipped: most need the shaders of another game (Metroid Prime Remastered), the rest an integrated GPU or a second drive. The eight cases of the shader preparation passed in a separate run with this game's shaders. |
| Save code | All 166 cases passed but one, which needs a second drive and was skipped. The long versions compare what the game was told with what is on disk while other programs hold, lock, change or delete files and the process is killed: 411 kills while saving, 5,432 commits in 679 random histories, 1,900 remounts, two processes at once, and more than 1,000 saves in the way this game saves beside programs that hold its files. No save was mixed, and none was lost without a reported error. Three AI reviewers read the code in three rounds each and added their own tests. A real power cut and FAT or exFAT drives were not tried. |
| Another program holds the save file | Tried in the game with a 0.4.0 save. The game says "Saved" each time. A save that has to wait is finished by the next access to the save, the next save or the next start. A save made while the one before it still waits is not kept; the one after that has everything again. 0.4.0 quits in that case, this version plays on. A program that locks the file completely for more than a second also costs that one save. |
| Update from 0.4.0 | A package of an earlier commit (`3e281df`) updated an untouched 0.4.0 installation: it asked for **Build game code**, finished after 19 minutes and was ready to play. All 8 save files and 12 settings files stayed the same, byte for byte. The released package repeats this test; its time is in the release notes. |
| Play | Off screen with the final engine: a new game up to the first conversation in Arabic, a 0.4.0 battle save loaded, saved, closed and loaded again, and two later 0.4.0 saves (the cave, Kai's battle). No errors in the log. An automated play test of 67 minutes with the engine of `0864ff0`, before the last repair of the save code, went through 95 battle rounds and 4 saves without an error. |
| Speed | At the main base in 1080p with a 120 FPS target, off screen, 0.4.0 averaged 82.5 FPS and the new engine 85.5; the slowest 1% were 70.1 and 68.9 FPS. Two runs each in turn, with an earlier build of the same graphics code (`27da9e7`), while the PC was also used for other work. |
| Project tests | 205 Python tests, 1 skipped, none failed. The launcher's window test passed. |

## Session record, November 22, 2026

| Run | Result |
| --- | --- |
| Native launcher | The release PE reports product FagriShot, version 0.1.0. `node scripts/verify_launcher.mjs` executed its WebView2 flow under disposable player state. |
| Runtime | Two separate build directories generated the real DLL. Windows resolved all 16 exports. Of the selected tests, 347 cases passed and the integrated-GPU case skipped. The NVIDIA windowed and offscreen test scenes each ran for 300 frames. |
| Translator | All 15 upstream O2 programs matched Unicorn. The original CPU fixture also checked registers, vectors, NZCV and four writable regions. The upstream arithmetic flags test ran 23,757,120 checks. |
| Shaders | 46 stand-alone synthetic modules passed Vulkan 1.3 validation. For cache integration, a separate synthetic input passed through extraction, batch translation and validation. |
| Project regression suite | `python -m unittest discover -s tests -p "test_*.py" -v` passed 23 tests. See `work/project-tests.log`. |
| Initial build before game inputs arrived | The production graph configured and Ninja reported the missing `main` module. The subsequent full build using the supplied files reached M1. |
| Deliverable | `python scripts/package_tools.py` rebuilds the local host tools, archives the clean source revision's allowlist, verifies hashes and smoke-tests a fresh extraction. The adjacent verification JSON names the revision and actual package digest. |

## Pre-test verification

The Windows launcher was exercised with a disposable profile. It recovered damaged folder settings, retained unsaved edits while managing backups, and restored the selected snapshot's exact bytes. A separate cancellation check stopped both the test operation and its child process, then completed another operation in the same window. After the direct-entry, input and shader-cache changes, all 50 project regression tests passed. The log is `work/verification/direct-project-tests.log`.

All 40 project regression tests and all 146 native runtime test groups passed. The controller group exercised all nine cases using an SDL virtual controller and the Fortune’s Weave adapter. Individual native cases that require an unavailable shader corpus, another game profile, or a different GPU can skip. The shader toolchain separately validated 46 synthetic modules for Vulkan 1.3.

Double-click `work/private/game/FagriShot.exe` for a verified play attempt. Open `work/tools/FagriShotLauncher.exe` for setup, diagnostics and backups. The native direct-entry test and the release launcher’s WebView2 tests cover a successful handoff, visible file-check progress and the startup-failure diagnostic.

## Resume

Open the Windows player launcher, select both folders, click **Build game code**, then **Play**. For developers testing an uncatalogued local pairing, the source checkout supports private input enrollment. The next gameplay milestone requires a tactical action and an enemy turn. [Player guide](../README.md) · [Developer input enrollment](inputs.md)

Verification outputs and compiler products live in ignored directories. `work/cpu/` holds the CPU-oracle and game-graph logs, `work/runtime-release/Testing/Temporary/LastTest.log` has CTest cases, `tools/shaders/build/verification/` has SPIR-V evidence, and `work/launcher/ui-*/` contains the actual launcher screenshot and UI test record. The private build writes its own command log under `work/private/logs/` after inputs validate.
