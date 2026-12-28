"""FagriShot local input, build and launch commands."""
import argparse
import configparser
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys

from . import UPSTREAM, VERSION
from .build import (CATALOG, EXE, PLAYER_PACKAGE, PRIVATE, ROOT, VENV, build_game, sha,
                    source_state, verify_player_installation)
from .inputs import (InputError, check_executable, check_input_roots, check_local_trial, check_support,
                     inspect_exefs, inspect_inputs, local_trial_receipt, local_trial_scope_matches)
from .storage import build_lock, check_separation, locations, write_json


def selections(opts, dirs):
    config = dirs["settings"] / "launcher.json"
    warning = None
    try:
        settings = json.loads(config.read_text(encoding="utf-8-sig"))
    except FileNotFoundError:
        settings = {}
    except ValueError:
        settings = None
    if isinstance(settings, dict) and settings.get("schema", 1) != 1:
        raise ValueError(f"Unsupported settings version in {config}. Use the matching launcher version.")
    if not isinstance(settings, dict) or any(
        value is not None and (not isinstance(value, str) or "\0" in value)
        for value in (settings.get("exefs"), settings.get("romfs"))
    ):
        settings = {}
        warning = f"Could not read the saved folder locations in {config}. Select both folders and choose Build game code again."
        can_repair = opts.command in ("configure", "build-and-prepare") and opts.exefs is not None and opts.romfs is not None
        if opts.command not in ("status", "doctor") and not can_repair:
            raise ValueError(warning) from None
    locations_saved = bool(settings.get("exefs") and settings.get("romfs"))
    adjacent = {key: ROOT / key for key in ("exefs", "romfs")}
    def present(pair):
        return ((pair["exefs"] / "main").is_file() and (pair["exefs"] / "main.npdm").is_file()
                and pair["romfs"].is_dir())

    explicit = any(getattr(opts, key, None) is not None for key in adjacent)
    detected = False
    if not explicit and not warning and present(adjacent):
        if not locations_saved or not present({key: Path(settings[key]) for key in adjacent}):
            settings = {}
            locations_saved = False
            detected = True
    paths = {k: Path(getattr(opts, k, None) or settings.get(k) or adjacent[k]).absolute()
             for k in ("exefs", "romfs")}
    return paths, warning, locations_saved, detected


def parser():
    p = argparse.ArgumentParser(prog="FagriShot", description=__doc__)
    commands = p.add_subparsers(dest="command", required=True)
    commands.add_parser("status").add_argument("--json", action="store_true")
    commands.add_parser("doctor")
    commands.add_parser("backups")
    commands.add_parser("backup")
    commands.add_parser("restore").add_argument("backup_id")
    from .graphics import OPTIONS
    graphics = commands.add_parser("graphics", help="Read or update player graphics settings")
    for name, choices in OPTIONS.items():
        graphics.add_argument("--" + name, choices=choices)
    commands.add_parser("updates", help="Look for a newer player on GitHub")
    commands.add_parser("update-prepare", help="Download the newest player and make it ready beside this one")
    commands.add_parser("update-finish", help="Tidy up after an update and tell what became of it")
    commands.add_parser("update-test", help="Load every part of this player once")
    commands.add_parser("mods", help="List or change the player's mods").add_argument(
        "request", nargs="?", default="{}", help="A request of the launcher as JSON. Without it, the list.")
    commands.add_parser("arabic-status").add_argument("--json", action="store_true")
    commands.add_parser("arabic-set").add_argument("--enabled", choices=("on", "off"), required=True)
    for cmd in ("configure", "inspect", "build-code", "enroll-local", "prepare", "play", "build-and-prepare"):
        sub = commands.add_parser(cmd)
        sub.add_argument("--exefs", type=Path)
        sub.add_argument("--romfs", type=Path)
        if cmd in ("inspect", "enroll-local", "prepare", "play", "build-and-prepare"):
            sub.add_argument("--base-cnmt", type=Path)
            sub.add_argument("--update-cnmt", type=Path)
        if cmd in ("build-code", "prepare", "build-and-prepare"):
            sub.add_argument("--jobs", type=int, choices=range(1,33), metavar="1..32",
                             default=min(8, os.cpu_count() or 1))
    return p


def diagnostic(dirs, paths):
    from .requirements import PLAYER_TOOLS, vulkan_loader
    print(f"FagriShot {VERSION} | {platform.platform()} | {platform.machine()}")
    print(f"Python {platform.python_version()} | {os.cpu_count()} logical processors")
    print(f"Engine {UPSTREAM}")
    for name, path in paths.items():
        print(f"{name}: {path} ({'directory present' if path.is_dir() else 'missing'})")
    for name, path in dirs.items():
        print(f"{name}: {path} ({'directory present' if path.is_dir() else 'missing'})")
    if PLAYER_PACKAGE.is_file():
        for label, rel in PLAYER_TOOLS.items():
            path = ROOT / rel
            print(f"{label}: {path} ({'present' if path.is_file() else 'missing; re-extract the complete Windows ZIP'})")
        print(vulkan_loader()[1])
    else:
        print(f"Development Python: {VENV}")
    print(f"Game executable: {EXE}" if EXE.is_file() else "Game executable: created when Build game code finishes.")
    if dirs["caches"].is_dir():
        print(f"Available space on the cache drive: {shutil.disk_usage(dirs['caches']).free / 1024**3:.1f} GiB")
    from .mods import overview
    mods = overview(dirs)
    names = ", ".join(m["name"] for m in mods["mods"] if m["on"])
    print(f"Mods: {'used' if mods['enabled'] else 'not used'} at Play | on: {names or 'none'} | installed: {len(mods['mods'])}")
    print("Updates: choose Check for updates under About.")


def linked_record():
    stamp = PRIVATE / "linked.json"
    if not EXE.is_file():
        return None
    try:
        record = json.loads(stamp.read_text(encoding="utf-8"))
    except (FileNotFoundError, ValueError):
        return None
    if (isinstance(record, dict) and record.get("product") == "FagriShot"
            and isinstance(record.get("input"), dict) and isinstance(record.get("exe_sha256"), str)):
        return record
    return None


def ensure_exe(inv):
    record = linked_record()
    repair = "Choose Build game code in the launcher." if PLAYER_PACKAGE.is_file() else "Run build-code again."
    if record is None:
        raise ValueError(f"A complete game build is required. {repair}")
    if record["input"].get("exefs") != inv["exefs"] or record["exe_sha256"] != sha(EXE):
        raise ValueError(f"The linked game differs from this ExeFS or has changed. {repair}")
    try:
        prepared = inspect_exefs(PRIVATE / "prepared-exefs")["exefs"]
    except (OSError, InputError):
        prepared = None         # The private copy is damaged, not the player's own files.
    if not _compatible_build(record) or prepared != record.get("prepared_exefs"):
        raise ValueError(f"The runtime source or prepared module set changed. {repair}")
    if PLAYER_PACKAGE.is_file():
        from .player_build import verify_player_runtime
        verify_player_runtime(record)
    return record


def _compatible_build(linked):
    if PLAYER_PACKAGE.is_file():
        from .player_build import compatible_link
        return compatible_link(linked)
    return linked.get("source") == source_state()


def remember_ready(paths, linked, cache):
    write_json(PRIVATE / "play-ready.json", {
        "paths": {k: str(p.resolve()) for k, p in paths.items()},
        "source": linked["source"], "package": source_state() if PLAYER_PACKAGE.is_file() else linked["source"],
        "exe_sha256": linked["exe_sha256"], "cache_key": cache.name})


def play_ready(paths, dirs, linked):
    if not linked or not (paths["exefs"] / "main").is_file() or not paths["romfs"].is_dir():
        return False
    try:
        try:
            ready = json.loads((PRIVATE / "play-ready.json").read_bytes())
        except FileNotFoundError:
            # Older players discarded this hint on any failed launch. Recover from the
            # independently committed build and shader receipts; Play still verifies the inputs.
            if not PLAYER_PACKAGE.is_file() or not _compatible_build(linked):
                return False
            saved = json.loads((dirs["settings"] / "launcher.json").read_bytes())
            if any(Path(saved[k]).resolve() != p.resolve() for k, p in paths.items()):
                return False
            from .shaders import shader_cache
            return (shader_cache(linked["input"], dirs) / "ready.json").is_file()
        key = ready["cache_key"]
        if (not isinstance(key, str) or len(key) != 64 or any(c not in "0123456789abcdef" for c in key)
                or not all(Path(ready["paths"][k]) == p.resolve() for k, p in paths.items())
                or ready["exe_sha256"] != linked["exe_sha256"] or ready["source"] != linked["source"]
                or not _compatible_build(linked)):
            return False
        if PLAYER_PACKAGE.is_file() and ready.get("package", ready["source"]) != source_state():
            from .shaders import shader_cache
            if shader_cache(linked["input"], dirs).name != key:
                return False
        return (dirs["caches"] / "shaders" / key / "ready.json").is_file()
    except (OSError, ValueError, KeyError, TypeError):
        return False


def setup_game(opts, paths, dirs, source_checkout):
    from .shaders import prepare_shaders
    packaged = PLAYER_PACKAGE.is_file()
    if not packaged and not source_checkout:
        raise ValueError("Download and extract the FagriShot Windows player ZIP to build the game.")
    with build_lock(PRIVATE / "build.lock"):
        print("[setup 1/3] Checking game files", flush=True)
        check_input_roots(paths["exefs"], paths["romfs"])
        if packaged:
            from .requirements import check_tools, vulkan_loader
            check_tools(ROOT)
            can_play, graphics_message = vulkan_loader()
            if can_play is False:
                print(f"Graphics driver check: {graphics_message} You can still build the game code.", flush=True)
        check_executable(inspect_exefs(paths["exefs"]), CATALOG)
        inv = inspect_inputs(**paths, base_cnmt=opts.base_cnmt, update_cnmt=opts.update_cnmt,
                             romfs_cache=PRIVATE / "verified-romfs.json", refresh=True)
        write_json(dirs["logs"] / "input-inventory.json", inv)
        check_support(inv, CATALOG)
        if packaged:
            print("Verifying the bundled build tools.", flush=True)
            verify_player_installation()
        for directory in dirs.values():
            directory.mkdir(parents=True, exist_ok=True)
        write_json(dirs["settings"] / "launcher.json", {"schema": 1, **{k: str(v) for k, v in paths.items()}})
        print("[setup 2/3] Building game code", flush=True)
        if packaged:
            from .player_build import build_player
            build_player(paths["exefs"], inv, opts.jobs)
        else:
            build_game(paths["exefs"], inv, opts.jobs)
        linked = ensure_exe(inv)
        print("[setup 3/3] Preparing shaders", flush=True)
        cache = prepare_shaders(paths, inv, dirs, opts.jobs)
        remember_ready(paths, linked, cache)
        print("Build complete. Choose Play to start the game.", flush=True)


def read_trial():
    try:
        return json.loads((PRIVATE / "local-trial.json").read_text(encoding="utf-8"))
    except (FileNotFoundError, ValueError):
        return None


def launch(paths, cache, dirs):
    from . import arabic, mods
    from .graphics import Ini
    ini_file = dirs["settings"] / "fefw.ini"
    ini = Ini(ini_file)
    if not ini_file.exists():
        ini.set("fefw", "fps60", "0")
        ini.set("fefw", "output", "console")
        ini.set("boot", "gfx", "window")
    prepared = PRIVATE / "prepared-exefs"
    managed = {"fs": {"exefs": prepared, "main": prepared / "main", "romfs": paths["romfs"],
                      "save_dir": dirs["saves"], "dll_mods": "false", "mods": ""},
               "nvn": {"shader_cache": cache / "spirv", "bc7_cache": cache / "bc7",
                       "pipeline_cache": cache / "pipeline_cache.bin"},
               "log": {"path": dirs["logs"] / "FagriShot.log"}}
    for section, values in managed.items():
        for key, value in values.items():
            # The runtime treats whitespace followed by # or ; as an inline comment outside quotes.
            ini.set(section, key, f'"{value.as_posix()}"' if isinstance(value, Path) else value)
    ini.save()
    from .saves import snapshot
    snapshot(dirs, reuse_latest=True)
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith(("NXRT_", "FEFW_"))}
    env["NXRT_LAUNCHER_DIR"] = str(ROOT)
    text = None
    if arabic.enabled(dirs["settings"]):
        try:
            text = arabic.prepare(paths["romfs"], PRIVATE, cache.name, ROOT)
        except (OSError, ValueError, KeyError, TypeError) as exc:
            raise ValueError(f"The Arabic text could not be prepared. {exc}") from exc
        env["NXRT_FEFW_ARABIC_REVEAL"] = "1"
        movie_map = ROOT / "fagrishot/arabic_art/map-films.bin"
        if movie_map.is_file():
            env["NXRT_FEFW_ARABIC_MOVIE_MAP"] = str(movie_map.resolve())
        env["NXRT_SYSTEM_LANGUAGE"] = "AmericanEnglish"
        if ini.get("gfx", "ui_language").lower() in ("", "auto"):
            env["NXRT_GFX_UI_LANGUAGE"] = "ar"      # The F1 menu. A language the player wrote into the ini stays.
    layers, names = mods.compose(dirs, PRIVATE, text, paths["romfs"])
    if layers:
        env["NXRT_FS_MODS"] = str(layers)
    if names:
        print(f"Mods in use: {', '.join(names)}.", flush=True)
    print("Starting FagriShot.", flush=True)
    subprocess.run([EXE, "--ini", ini_file], cwd=dirs["settings"], env=env, check=True)


def inspect_selected(opts, paths, dirs):
    print("Checking the selected ExeFS and RomFS.", flush=True)
    inv = inspect_inputs(**paths, base_cnmt=opts.base_cnmt, update_cnmt=opts.update_cnmt,
                         romfs_cache=PRIVATE / "verified-romfs.json" if opts.command in ("play", "prepare") else None,
                         refresh=opts.command != "play")
    write_json(dirs["logs"] / "input-inventory.json", inv)
    candidate = check_executable(inv, CATALOG)
    print(f"Executable modules match {candidate['version']}. Inventory saved to {dirs['logs'] / 'input-inventory.json'}.", flush=True)
    return inv


def supported_inventory(opts, paths, dirs, source_checkout):
    inv = inspect_selected(opts, paths, dirs)
    try:
        check_support(inv, CATALOG)
    except InputError:
        trial = read_trial() if source_checkout else None
        if trial is None:
            raise
        check_local_trial(inv, CATALOG, trial, checkout=ROOT, paths=paths, source=source_state())
        print("The complete input fingerprints match the private local test pairing.", flush=True)
    else:
        print("Executable and content fingerprints match the compatibility record.", flush=True)
    return inv


def execute(opts):
    cmd = opts.command
    if cmd == "update-test":
        from .updates import self_test
        print(json.dumps(self_test(VERSION)))
        return
    dirs = locations()
    if PLAYER_PACKAGE.is_file() and cmd in ("status", "doctor", "build-and-prepare", "prepare", "play"):
        from .player_build import open_player_build
        open_player_build(dirs["settings"])
    if cmd in ("arabic-status", "arabic-set"):
        from . import arabic
        result = (arabic.status(dirs["settings"], ROOT) if cmd == "arabic-status"
                  else arabic.set_enabled(dirs["settings"], ROOT, opts.enabled == "on"))
        print(json.dumps(result, ensure_ascii=False))
        return
    if cmd in ("updates", "update-prepare", "update-finish"):
        from . import updates
        print(json.dumps(updates.check(VERSION, ROOT) if cmd == "updates" else updates.finish(ROOT, PRIVATE) if cmd == "update-finish"
                         else {"version": updates.prepare(ROOT, PRIVATE, VERSION, updates.report)}, ensure_ascii=False))
        return
    if cmd == "mods":
        from . import arabic, mods
        try:
            romfs = selections(opts, dirs)[0]["romfs"]
        except ValueError:
            romfs = None                # Game setup reports damaged folder settings. Mods can still be listed.
        text = arabic.overlay_files(ROOT) if arabic.enabled(dirs["settings"]) else ()
        print(json.dumps(mods.request(dirs, PRIVATE, opts.request, romfs, text), ensure_ascii=False))
        return
    if cmd == "graphics":
        from .graphics import OPTIONS, preferences
        changes = {k: getattr(opts, k) for k in OPTIONS if getattr(opts, k) is not None}
        print(json.dumps(preferences(dirs["settings"], EXE.parent, ROOT, changes), ensure_ascii=False))
        return
    if cmd in ("backup", "backups", "restore"):
        from .saves import list_backups, recover, restore, snapshot
        with build_lock(dirs["settings"] / "save.lock"):
            recover(dirs)
            if cmd == "backups":
                print("\n".join(list_backups(dirs)) or "No backups yet.")
            elif cmd == "backup":
                print(snapshot(dirs) or "There are no FagriShot saves to back up.")
            else:
                restore(dirs, opts.backup_id)
                print("Restored the verified snapshot.")
        return
    paths, warning, locations_saved, locations_detected = selections(opts, dirs)
    source_checkout = (ROOT / "recomp/games/fefw/config.py").is_file()
    if cmd == "status":
        from .requirements import check_tools
        from .saves import list_backups
        setup_error = None
        if PLAYER_PACKAGE.is_file():
            try:
                check_tools(ROOT)
            except ValueError as exc:
                setup_error = str(exc)
        trial = read_trial() if source_checkout else None
        linked = linked_record()
        result = {"version": VERSION, **{k: str(p) for k,p in paths.items()},
                  "exefs_present": (paths["exefs"] / "main").is_file(), "romfs_present": paths["romfs"].is_dir(),
                  "settings": str(dirs["settings"]), "saves": str(dirs["saves"]),
                  "logs": str(dirs["logs"]), "mods": str(dirs["mods"]), "exe_built": linked is not None,
                  "build_available": source_checkout or PLAYER_PACKAGE.is_file(),
                  "play_ready": play_ready(paths, dirs, linked),
                  "source_checkout": source_checkout, "settings_warning": warning, "locations_saved": locations_saved,
                  "locations_detected": locations_detected,
                  "setup_error": setup_error,
                  "backup_ids": list_backups(dirs),
                  "has_pair": bool(json.loads(CATALOG.read_text("utf-8"))["supported"]),
                  "local_trial": bool(trial and local_trial_scope_matches(
                      trial, checkout=ROOT, paths=paths, source=source_state()))}
        print(json.dumps(result, ensure_ascii=False, indent=None if opts.json else 2))
        return
    if cmd == "doctor":
        if warning:
            print(warning)
        diagnostic(dirs, paths)
        return
    inputs = [paths["exefs"]] if cmd == "build-code" else paths.values()
    check_separation(inputs, [*dirs.values(), ROOT / "work", ROOT / "tools", ROOT / "game-build"])
    if cmd == "build-and-prepare":
        setup_game(opts, paths, dirs, source_checkout)
        return
    if cmd == "configure":
        check_input_roots(paths["exefs"], paths["romfs"])
        for directory in dirs.values():
            directory.mkdir(parents=True, exist_ok=True)
        write_json(dirs["settings"] / "launcher.json", {"schema": 1, **{k: str(v) for k,v in paths.items()}})
        print("Saved the two input locations.")
        return
    if cmd == "build-code":
        if not source_checkout:
            raise ValueError("Build game code from the FagriShot source checkout. See SOURCE.txt in this tools package.")
        print("Checking the ExeFS against update 131072.", flush=True)
        inv = inspect_exefs(paths["exefs"])
        check_executable(inv, CATALOG)
        with build_lock(PRIVATE / "build.lock"):
            build_game(paths["exefs"], inv, opts.jobs)
        return
    if cmd == "enroll-local" and not source_checkout:
        raise ValueError("Enroll a local game test from the source checkout containing the private game build.")
    if cmd == "enroll-local":
        inv = inspect_selected(opts, paths, dirs)
        with build_lock(PRIVATE / "build.lock"):
            linked = ensure_exe(inv)
            receipt = local_trial_receipt(inv, CATALOG, checkout=ROOT, paths=paths, source=linked["source"])
            write_json(PRIVATE / "local-trial.json", receipt)
        print("Enrolled these exact folders for a local game test in this checkout.")
        return
    if cmd == "inspect":
        supported_inventory(opts, paths, dirs, source_checkout)
        return
    for directory in dirs.values():
        directory.mkdir(parents=True, exist_ok=True)
    with build_lock(PRIVATE / "build.lock"):
        if cmd == "prepare":
            from .shaders import prepare_shaders
            inv = supported_inventory(opts, paths, dirs, source_checkout)
            linked = ensure_exe(inv)
            cache = prepare_shaders(paths, inv, dirs, opts.jobs)
            remember_ready(paths, linked, cache)
        else:
            from .saves import recover
            from .shaders import require_ready
            if PLAYER_PACKAGE.is_file():
                from .requirements import vulkan_loader
                available, message = vulkan_loader()
                if available is False:
                    raise ValueError(message)
            inv = supported_inventory(opts, paths, dirs, source_checkout)
            linked = ensure_exe(inv)
            cache = require_ready(inv, dirs, verified_link=linked)
            remember_ready(paths, linked, cache)
            with build_lock(dirs["settings"] / "save.lock"):
                recover(dirs)
                launch(paths, cache, dirs)


def main():
    if sys.platform == "win32":
        # Pipes and redirected files otherwise use the legacy Windows code page.
        for stream in (sys.stdout, sys.stderr):
            if hasattr(stream, "reconfigure") and not stream.isatty():
                stream.reconfigure(encoding="utf-8")
    try:
        execute(parser().parse_args())
        return 0
    except KeyboardInterrupt:
        print("Cancelled. Rerun the interrupted stage.", file=sys.stderr)
        return 130
    except RecursionError:
        print("FagriShot: The folders are nested too deeply to be read.", file=sys.stderr)
        return 2
    except (OSError, ValueError, KeyError, configparser.Error, subprocess.CalledProcessError) as exc:
        print(f"FagriShot: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
