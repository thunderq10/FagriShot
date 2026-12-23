"""Player mods: folders of files the game reads instead of its own. The selected RomFS is never changed.

A mod is a folder below the FagriShot mods folder that holds romfs/, the layout emulators and the original port use.
mod.json (name, version, author, description) and thumb.png beside it are optional. Which mods are on and their order
are kept in settings/mods.json, so switching or sorting never renames a player's folders.

At Play the runtime gets one folder of links: the mods that are on, in their order, and the Arabic text after them. A text
table or layout that both change is combined (arabic_mods.py). Only romfs/ is linked. Code in a mod (exefs/) has to be compiled into the game or runs as a DLL with the player's rights.
FagriShot does neither, and the list says so.
"""
import base64
from collections import Counter
from dataclasses import dataclass
import json
import lzma
import os
from pathlib import Path
import re
import secrets
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import zipfile
import zlib

from .storage import OperationBusy, build_lock, write_json

PROGRAM_ID = "04007ef01f8ae000"
DEPTH = 4                                   # runtime/src/services/common.cpp, find_mods
MAX_FILES, MAX_BYTES = 100_000, 8 * 1024**3
MAX_PICTURE = 2 * 1024**2
MAX_PATH = 240                              # what the runtime opens without long-path support, with some room
SAMPLE = 2000                               # files looked up in the game to tell whether a mod belongs to it
LIMITS = {"name": 80, "version": 30, "author": 60, "description": 600}
WRAPPERS = {"atmosphere", "contents", "mods", "titles", "load", "romfs", "exefs"}
JUNK = {"__macosx", ".ds_store", "thumbs.db", "desktop.ini"}
RESERVED = re.compile(r"(?i)(con|prn|aux|nul|com[0-9]|lpt[0-9])(\..*)?")
UNSAFE = re.compile(r'[<>:"|?*\x00-\x1f]')
PICTURES = [(f"{stem}.{kind}", mime) for stem in ("thumb", "icon")
            for kind, mime in (("png", "image/png"), ("jpg", "image/jpeg"), ("jpeg", "image/jpeg"), ("webp", "image/webp"))]


@dataclass
class Mod:
    id: str
    path: Path
    romfs: Path | None
    exefs: Path | None
    on: bool = False


# ---- finding ----------------------------------------------------------------------------------------------------------

def folders(path):
    try:
        with os.scandir(path) as entries:
            return sorted((Path(e.path) for e in entries if e.is_dir()), key=lambda p: p.name.lower())
    except OSError:
        return []


def find(top, *, depth=DEPTH, include_top=False):
    """Every mod below top, by the runtime's rules. An archive can also be a mod itself (include_top)."""
    found = []

    def walk(path, parts):
        inside = folders(path)
        romfs, exefs = (next((c for c in inside if c.name.lower() == kind), None) for kind in ("romfs", "exefs"))
        if (parts or include_top) and (romfs or exefs):
            found.append(Mod("/".join(parts) or ".", path, romfs, exefs))
        elif len(parts) < depth:
            for child in inside:
                other_title = re.fullmatch(r"[0-9a-fA-F]{16}", child.name) and child.name.lower() != PROGRAM_ID
                if not child.name.startswith(".") and child.name.lower() not in JUNK and not other_title:
                    walk(child, [*parts, child.name])

    walk(Path(top), [])
    return found


def content(folder):
    """{path as the game compares it: size} of the files below a romfs folder."""
    files = {}
    if folder is not None:
        for base, _, names in os.walk(folder):
            for name in names:
                path = Path(base, name)
                try:
                    files[path.relative_to(folder).as_posix().lower()] = path.stat().st_size
                except OSError:
                    continue
    return files


def details(folder):
    """The optional mod.json: text only, cut to what the list can show."""
    try:
        path = folder / "mod.json"
        data = json.loads(path.read_text(encoding="utf-8-sig")) if path.stat().st_size <= 65536 else {}
    except (OSError, ValueError):
        data = {}
    data = data if isinstance(data, dict) else {}
    return {key: " ".join(data[key].split())[:size] if isinstance(data.get(key), str) else ""
            for key, size in LIMITS.items()}


def plain_name(text):
    """A folder or file name without the marks that only sort it or switch it off."""
    text = re.sub(r"^[-_]+", "", text)
    return re.sub(r"^\d{1,3}[-_. ]+(?=\S)", "", text).replace("_", " ").strip() or text


def display_name(mod, fallback):
    for part in reversed([] if mod.id == "." else mod.id.split("/")):
        if part.lower() not in WRAPPERS and not re.fullmatch(r"[0-9a-fA-F]{16}", part):
            return plain_name(part)
    return plain_name(fallback)


def title(mod):
    return details(mod.path)["name"] or display_name(mod, mod.path.name)


def picture(folder):
    for name, mime in PICTURES:
        try:
            path = folder / name
            if 0 < path.stat().st_size <= MAX_PICTURE:
                return f"data:{mime};base64," + base64.b64encode(path.read_bytes()).decode("ascii")
        except OSError:
            continue
    return None


# ---- the player's choices ----------------------------------------------------------------------------------------------

def load_state(settings):
    try:
        state = json.loads((settings / "mods.json").read_bytes())
    except (FileNotFoundError, ValueError):
        state = {}
    if not isinstance(state, dict) or state.get("schema") != 1:
        state = {}
    order, on, pages = state.get("order"), state.get("on"), state.get("pages")
    return {"schema": 1, "enabled": state.get("enabled") is not False,
            "order": [i for i in order if isinstance(i, str)] if isinstance(order, list) else [],
            "on": {k: v for k, v in on.items() if isinstance(v, bool)} if isinstance(on, dict) else {},
            # The GameBanana number of a mod that was found there.
            "pages": {k: v for k, v in pages.items() if isinstance(v, int)} if isinstance(pages, dict) else {}}


def installed(dirs, state=None):
    """The mods in load order. A folder the player put there by hand is on, unless its name starts with - or _."""
    state = state or load_state(dirs["settings"])
    place = {key: index for index, key in enumerate(state["order"])}
    mods = find(dirs["mods"])
    mods.sort(key=lambda m: (place.get(m.id, len(place)), m.id.lower()))
    for mod in mods:
        mod.on = state["on"].get(mod.id, not any(part[0] in "-_" for part in mod.id.split("/")))
    return mods


def save_state(dirs, state, mods):
    known = [m.id for m in mods]
    write_json(dirs["settings"] / "mods.json", {**state, "order": known, **{
        part: {k: v for k, v in state[part].items() if k in known} for part in ("on", "pages")}})


def pick(mods, key):
    mod = next((m for m in mods if m.id == key), None)
    if mod is None:
        raise ValueError(f"The mod {key} is no longer in the mods folder. Choose Refresh.")
    return mod


# ---- what the launcher shows -------------------------------------------------------------------------------------------

def belongs(files, romfs):
    """How many of the mod's files the game has. None when the game folder is not available."""
    if romfs is None or not Path(romfs).is_dir():
        return None
    return sum((Path(romfs) / name).is_file() for name in list(files)[:SAMPLE])


def overview(dirs, romfs=None, arabic=()):
    """The list for the launcher. arabic: paths of the Arabic text when it is on; it is laid over every mod."""
    from .arabic_mods import combinable
    state = load_state(dirs["settings"])
    mods = installed(dirs, state)
    names, files, winner = {}, {}, {}
    for mod in mods:
        about = details(mod.path)
        names[mod.id] = {**about, "name": about["name"] or display_name(mod, mod.path.name)}
        files[mod.id] = content(mod.romfs)
        if mod.on:
            winner.update(dict.fromkeys(files[mod.id], mod.id))
    arabic = {path.lower() for path in arabic}
    combined = {path for path in arabic if combinable(path)}
    winner.update(dict.fromkeys(arabic - combined, None))
    listed = []
    for mod in mods:
        lost = Counter(winner[path] for path in files[mod.id] if winner[path] != mod.id) if mod.on else Counter()
        listed.append({"id": mod.id, **names[mod.id], "on": mod.on, "files": len(files[mod.id]),
                       "size": sum(files[mod.id].values()), "code": mod.exefs is not None,
                       "in_game": belongs(files[mod.id], romfs), "picture": picture(mod.path), "page": state["pages"].get(mod.id),
                       "arabic_files": lost.pop(None, 0),
                       "combined": sum(winner[path] == mod.id for path in files[mod.id] if path in combined) if mod.on else 0,
                       "replaced": [{"name": names[key]["name"], "files": n} for key, n in lost.most_common()]})
    return {"folder": str(dirs["mods"]), "enabled": state["enabled"], "mods": listed}


# ---- Play --------------------------------------------------------------------------------------------------------------

def link(source, target):
    if sys.platform == "win32":
        import _winapi
        # A junction needs no administrator rights, unlike a symbolic link.
        _winapi.CreateJunction(str(source.resolve()), str(target))
    else:
        target.symlink_to(source.resolve(), target_is_directory=True)


def clear_links(folder):
    """Remove the links of the last start. They are removed themselves, never followed."""
    for entry in folders(folder):
        for inner in list(entry.iterdir()):
            if not (inner.is_symlink() or inner.is_junction()):
                raise ValueError(f"Unexpected files in {entry}. Move them away and choose Play again.")
            os.unlink(inner)
        entry.rmdir()


def shared_files(chosen, arabic):
    """{path: file} of what the chosen mods and the Arabic text both change and can be combined. The last mod counts."""
    from .arabic_mods import combinable
    found = {}
    for mod in chosen:
        for path in content(mod.romfs):
            if combinable(path) and (arabic / path).is_file():
                found[path] = mod.romfs / path
    return found


def compose(dirs, private, arabic=None, romfs=None):
    """The folder for the runtime's [fs] mods at this start, and the names of the mods in it.

    arabic is the folder with the generated Arabic text, or None. Without mods it is passed on as it is.
    """
    state = load_state(dirs["settings"])
    chosen = [m for m in installed(dirs, state) if m.on and m.romfs is not None] if state["enabled"] else []
    target = private / "mod-set"
    clear_links(target)
    if not chosen:
        return arabic, []
    names = [title(m) for m in chosen]
    layers = [*zip(names, (m.romfs for m in chosen))]
    if arabic:
        from .arabic_mods import combine
        text, both = arabic / "Arabic" / "romfs", private / "mod-text"
        layers.append(("Arabic", text))
        failed = combine(romfs, text, shared_files(chosen, text), both)
        if failed:
            print(f"Could not combine {', '.join(failed)} with the Arabic text. The Arabic version is used.", flush=True)
        if both.exists():
            layers.append(("Arabic with mods", both))
    width = max(3, len(str(len(layers))))
    try:
        for number, (name, source) in enumerate(layers, 1):
            folder = target / f"{number:0{width}d}-{folder_name(name)[:40].rstrip(' .')}"
            folder.mkdir(parents=True)
            link(source, folder / "romfs")
    except OSError as exc:
        raise ValueError(f"Windows could not set up the mods for this start ({exc}). Turn off Play with mods and try again.") from exc
    return target, names


# ---- adding ------------------------------------------------------------------------------------------------------------

def folder_name(text):
    text = " ".join(UNSAFE.sub(" ", text.replace("/", " ").replace("\\", " ")).split()).strip(" .")
    text = re.sub(r"^[-_.]+", "", text)[:LIMITS["name"]].strip(" .")
    return "Mod" if not text else "Mod " + text if RESERVED.fullmatch(text) else text


def member_parts(name):
    """The path of an archive member as safe parts, or None for one to leave out."""
    parts = [p for p in name.replace("\\", "/").split("/") if p not in ("", ".")]
    if (name.startswith(("/", "\\")) or not parts or any(
            p == ".." or UNSAFE.search(p) or RESERVED.fullmatch(p) or p[-1] in " ." for p in parts)):
        raise ValueError(f"The archive has a file name that is not safe on Windows: {name[:120]!r}. Nothing was added.")
    return None if any(p.lower() in JUNK for p in parts) else parts


def too_large():
    return ValueError(f"The mod has more than {MAX_FILES:,} files or {MAX_BYTES // 1024**3} GB. Nothing was added.")


def unpack_zip(source, folder):
    written = 0
    with zipfile.ZipFile(source) as archive:
        members = archive.infolist()
        if len(members) > MAX_FILES or sum(m.file_size for m in members) > MAX_BYTES:
            raise too_large()
        for member in members:
            if member.flag_bits & 1:
                raise ValueError("The archive is protected with a password. Unpack it yourself, then choose Add folder.")
            if stat.S_ISLNK(member.external_attr >> 16):
                raise ValueError("The archive contains a link to another place. Nothing was added.")
            parts = member_parts(member.filename)
            if parts is None or member.is_dir():
                continue
            target = folder.joinpath(*parts)
            target.parent.mkdir(parents=True, exist_ok=True)
            # The sizes in an archive are only a claim. Count what comes out of it.
            with archive.open(member) as packed, target.open("xb") as out:
                while block := packed.read(1024 * 1024):
                    written += len(block)
                    if written > MAX_BYTES:
                        raise too_large()
                    out.write(block)


def usage(folder):
    count = size = 0
    for base, _, names in os.walk(folder):
        for name in names:
            count += 1
            try:
                size += os.lstat(os.path.join(base, name)).st_size
            except OSError:
                continue
    return count, size


def unpack_other(source, folder):
    """.7z and .rar through Windows' own tar, which keeps every file below the folder it unpacks into."""
    tool = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "tar.exe"
    advice = "Unpack it yourself, then choose Add folder."
    if not tool.is_file():
        raise ValueError(f"This version of Windows cannot unpack {source.suffix} files. {advice}")
    with tempfile.TemporaryFile() as errors:
        process = subprocess.Popen([tool, "-xf", source, "-C", folder], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                   stderr=errors, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        try:
            while process.poll() is None:
                time.sleep(0.25)
                count, size = usage(folder)
                if count > MAX_FILES or size > MAX_BYTES:
                    raise too_large()
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
        if process.returncode:
            errors.seek(0)
            reason = errors.read(2000).decode("utf-8", "replace").strip().splitlines()
            raise ValueError(f"Windows could not unpack {source.name}. {advice}" + (f" ({reason[-1]})" if reason else ""))
    if not usage(folder)[0]:
        # tar also ends without an error on some damaged archives.
        raise ValueError(f"Windows found no files in {source.name}. {advice}")


def refuse_links(folder):
    for base, inside, names in os.walk(folder):
        for name in [*inside, *names]:
            path = Path(base, name)
            if path.is_symlink() or path.is_junction():
                raise ValueError("The mod contains a link to another place. Nothing was added.")


def check_tree(folder):
    """What was unpacked or copied: ordinary files and folders only, within the limits."""
    refuse_links(folder)
    count = size = 0
    for base, _, names in os.walk(folder):
        for name in names:
            count, size = count + 1, size + Path(base, name).stat().st_size
    if count > MAX_FILES or size > MAX_BYTES:
        raise too_large()
    if not count:
        raise ValueError("There are no files in it. Nothing was added.")


def loose_content(folder, romfs):
    """The shallowest folder that looks like the inside of romfs/, for a mod packed without that folder."""
    if romfs is None or not Path(romfs).is_dir():
        return None
    game = {p.name.lower() for p in folders(romfs)}
    level = [folder]
    for _ in range(DEPTH):
        for path in level:
            inside = {p.name.lower() for p in folders(path)} - JUNK
            if inside and inside <= game and belongs(content(path), romfs):
                return path
        level = [child for path in level for child in folders(path)]
    return None


def staging(dirs):
    return dirs["caches"] / "mod-staging"


def session_folder(dirs, session):
    if not re.fullmatch(r"[0-9a-f]{16}", str(session)) or not (staging(dirs) / session / "session.json").is_file():
        raise ValueError("This selection has expired. Choose the mod again.")
    return staging(dirs) / session


def inspect(dirs, source, romfs=None, page=None):
    """Unpack or copy the chosen file to a private place and say what is in it. Nothing is added yet."""
    source = Path(source)
    for old in [*folders(staging(dirs)), *folders(dirs["caches"] / "mod-downloads")]:
        if time.time() - old.stat().st_mtime > 3600:
            shutil.rmtree(old, ignore_errors=True)
    is_folder = source.is_dir()
    if not is_folder and not source.is_file():
        raise ValueError(f"Could not open {source.name or source}.")
    if not is_folder and source.suffix.lower() not in (".zip", ".7z", ".rar"):
        raise ValueError("Choose a .zip, .7z or .rar file, or a folder.")
    if is_folder and source.resolve().is_relative_to(dirs["mods"].resolve()):
        raise ValueError("This folder is already in the mods folder. Choose Refresh to see it.")
    session = secrets.token_hex(8)
    area = staging(dirs) / session
    unpacked = area / "content"
    unpacked.mkdir(parents=True)
    try:
        if is_folder:
            refuse_links(source)
            count, size = usage(source)
            if count > MAX_FILES or size > MAX_BYTES:
                raise too_large()
            shutil.copytree(source, unpacked, dirs_exist_ok=True, symlinks=True)
        elif source.suffix.lower() == ".zip":
            unpack_zip(source, unpacked)
        else:
            unpack_other(source, unpacked)
        check_tree(unpacked)
        found = find(unpacked, depth=DEPTH + 2, include_top=True)
        loose = None if found else loose_content(unpacked, romfs)
        if loose is not None:
            found = [Mod(loose.relative_to(unpacked).as_posix(), loose, loose, None)]
        if not found:
            if any(re.fullmatch(r"01[0-9a-fA-F]{14}|04[0-9a-fA-F]{14}", p.name) and p.name.lower() != PROGRAM_ID
                   for p in unpacked.rglob("*") if p.is_dir()):
                raise ValueError("This mod was made for another game. Nothing was added.")
            raise ValueError("No mod was found in it. A mod has a romfs folder with the files it changes.")
        label = source.name if is_folder else source.stem
        present = {title(m).lower() for m in find(dirs["mods"])}
        offers = []
        for mod in found:
            about, files = details(mod.path), content(mod.romfs)
            name = about["name"] or display_name(mod, label)
            offers.append({"id": mod.id, **about, "name": name, "files": len(files), "size": sum(files.values()),
                           "code": mod.exefs is not None, "in_game": belongs(files, romfs), "loose": loose is not None,
                           "installed": name.lower() in present})
        write_json(area / "session.json", {"offers": offers, "page": page})
        return {"session": session, "source": source.name, "offers": offers}
    except (zipfile.BadZipFile, zlib.error, lzma.LZMAError, NotImplementedError, EOFError) as exc:
        shutil.rmtree(area, ignore_errors=True)
        raise ValueError(f"{source.name} is damaged or uses an unsupported format. Download it again.") from exc
    except FileExistsError as exc:
        shutil.rmtree(area, ignore_errors=True)
        raise ValueError("The archive has two files with the same name. Nothing was added.") from exc
    except BaseException:
        shutil.rmtree(area, ignore_errors=True)
        raise


def free_name(folder, name, taken=()):
    """A new folder must not land on something else the player keeps there, or on another mod of the same pack."""
    taken = {t.lower() for t in taken}
    number, target = 2, folder / name
    while target.exists() or target.name.lower() in taken:
        number, target = number + 1, folder / f"{name} ({number})"
    return target


def discard(dirs, session):
    shutil.rmtree(session_folder(dirs, session), ignore_errors=True)


def install(dirs, private, session, picks):
    """Add the chosen mods. One that is already there is replaced and keeps its place and its switch."""
    area = session_folder(dirs, session)
    saved = json.loads((area / "session.json").read_bytes())
    offers = {o["id"]: o for o in saved["offers"]}
    if not isinstance(picks, list) or not picks or any(p not in offers for p in picks):
        raise ValueError("Choose at least one mod to add.")
    plan, new = [], []
    with game_closed(private), build_lock(dirs["settings"] / "mods.lock"):
        dirs["mods"].mkdir(parents=True, exist_ok=True)
        present = {title(m).lower(): m.path for m in find(dirs["mods"])}
        # Look at every chosen mod before the first one is moved.
        for number, key in enumerate(dict.fromkeys(picks)):
            offer = offers[key]
            if not offer["files"]:
                raise ValueError(f"{offer['name']} contains only code, which FagriShot cannot use.")
            source = area / "content" if key == "." else (area / "content").joinpath(*key.split("/"))
            if not source.is_dir():
                raise ValueError("This selection has expired. Choose the mod again.")
            target = present.get(offer["name"].lower())
            if target is None:
                target = free_name(dirs["mods"], folder_name(offer["name"]), new)
                new.append(target.name)
            elif target in (t for _, _, t, _ in plan):
                raise ValueError(f"Two of the chosen mods are called {offer['name']}. Add them one at a time.")
            longest = max(len(p.relative_to(source).as_posix()) for p in source.rglob("*")) + (6 if offer["loose"] else 0)
            if len(str(target)) + 1 + longest > MAX_PATH:
                raise ValueError(f"The file paths in {offer['name']} are too long for Windows. Rename its folder to something shorter.")
            plan.append((offer, source, target, area / f"old-{number}"))
        for offer, source, target, old in plan:
            if offer["loose"]:
                wrapped = area / "wrapped"
                wrapped.mkdir()
                source.rename(wrapped / "romfs")
                source = wrapped
            if target.exists():
                target.rename(old)
            try:
                source.rename(target)
            except OSError:
                if old.exists():
                    old.rename(target)
                raise
        placed = [target.relative_to(dirs["mods"]).as_posix() for _, _, target, _ in plan]
        state = load_state(dirs["settings"])
        state["on"].update(dict.fromkeys(new, True))
        for key in placed:
            state["pages"].pop(key, None)
        if saved.get("page"):
            state["pages"].update(dict.fromkeys(placed, saved["page"]))
        mods = installed(dirs, state)
        save_state(dirs, state, [m for m in mods if m.id not in new] + [m for m in mods if m.id in new])
    shutil.rmtree(area, ignore_errors=True)
    return [offer["name"] for offer, _, _, _ in plan]


# ---- changing ----------------------------------------------------------------------------------------------------------

class game_closed:
    """Hold the lock Play holds while the game runs, with a message a player can act on."""

    def __init__(self, private):
        self.lock = build_lock(private / "build.lock")

    def __enter__(self):
        try:
            self.lock.__enter__()
        except OperationBusy as exc:
            raise ValueError("The game is running or being built. Close it first, then change your mods.") from exc

    def __exit__(self, *error):
        return self.lock.__exit__(*error)


def recycle(path):
    """Move a folder to the Windows Recycle Bin, so that a mod removed by mistake can be brought back."""
    if sys.platform != "win32":
        shutil.rmtree(path)
        return
    import ctypes
    from ctypes import wintypes

    class Operation(ctypes.Structure):
        _fields_ = [("window", wintypes.HWND), ("function", wintypes.UINT), ("source", wintypes.LPCWSTR),
                    ("target", wintypes.LPCWSTR), ("flags", ctypes.c_ushort), ("aborted", wintypes.BOOL),
                    ("names", ctypes.c_void_p), ("title", wintypes.LPCWSTR)]

    # The list of paths ends with an empty one. FO_DELETE; FOF_ALLOWUNDO, NOCONFIRMATION, SILENT, NOERRORUI.
    names = ctypes.create_unicode_buffer(str(path) + "\0")
    operation = Operation(None, 3, ctypes.cast(names, wintypes.LPCWSTR), None, 0x40 | 0x10 | 0x4 | 0x400, False, None, None)
    if ctypes.windll.shell32.SHFileOperationW(ctypes.byref(operation)) or operation.aborted or path.exists():
        raise ValueError(f"Windows could not move {path.name} to the Recycle Bin. Close any program that uses its files.")


def remove(dirs, private, key):
    with game_closed(private), build_lock(dirs["settings"] / "mods.lock"):
        state = load_state(dirs["settings"])
        mods = installed(dirs, state)
        mod = pick(mods, key)
        if mod.path.is_junction() or mod.path.is_symlink():
            os.unlink(mod.path)
        elif mod.path.resolve().is_relative_to(dirs["mods"].resolve()):
            recycle(mod.path)
        else:
            raise ValueError("This mod is outside the mods folder. Remove it in Explorer.")
        save_state(dirs, state, [m for m in mods if m is not mod])


def change(dirs, *, enabled=None, key=None, on=None, order=None):
    """Switch all mods or one mod, or set the order. Takes effect at the next Play."""
    with build_lock(dirs["settings"] / "mods.lock"):
        state = load_state(dirs["settings"])
        mods = installed(dirs, state)
        if enabled is not None:
            state["enabled"] = bool(enabled)
        if key is not None:
            state["on"][pick(mods, key).id] = bool(on)
        if order is not None:
            if sorted(order) != sorted(m.id for m in mods):
                raise ValueError("The mods folder has changed. Choose Refresh and sort again.")
            mods.sort(key=lambda m: order.index(m.id))
        save_state(dirs, state, mods)


def request(dirs, private, text, romfs=None, arabic=()):
    """One request of the launcher, as JSON. Every answer carries the list as it is now."""
    try:
        ask = json.loads(text)
    except ValueError:
        ask = None
    if not isinstance(ask, dict):
        raise ValueError("Unknown request for mods.")
    action, answer = ask.get("action", "list"), {}
    if action in ("find", "about", "download"):
        from . import browse
        number = ask.get("id") if isinstance(ask.get("id"), int) else 0
        if action == "find":
            return browse.find(ask.get("page", 1), ask.get("sort"), ask.get("text"))
        if action == "about":
            return browse.about(number, {p.name.lower() for p in folders(romfs)} if romfs else ())
        file = ask.get("file") if isinstance(ask.get("file"), int) else 0
        packed = browse.download(dirs["caches"] / "mod-downloads", number, file, browse.report)
        try:
            answer["offer"] = inspect(dirs, packed, romfs, number)
        finally:
            shutil.rmtree(packed.parent, ignore_errors=True)
    elif action == "inspect":
        answer["offer"] = inspect(dirs, str(ask.get("source", "")), romfs)
    elif action == "install":
        answer["added"] = install(dirs, private, ask.get("session"), ask.get("picks"))
    elif action == "discard":
        discard(dirs, ask.get("session"))
    elif action == "remove":
        remove(dirs, private, ask.get("id"))
    elif action == "use":
        change(dirs, enabled=ask.get("on") is True)
    elif action == "switch":
        change(dirs, key=ask.get("id"), on=ask.get("on") is True)
    elif action == "order":
        order = ask.get("order")
        change(dirs, order=order if isinstance(order, list) and all(isinstance(i, str) for i in order) else [])
    elif action != "list":
        raise ValueError("Unknown request for mods.")
    return {**overview(dirs, romfs, arabic), **answer}
