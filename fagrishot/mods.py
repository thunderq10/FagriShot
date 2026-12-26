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
import contextlib
from dataclasses import dataclass
import errno
import json
import lzma
import os
from pathlib import Path
import re
import secrets
import sys
import time
import zipfile
import zlib

from .mod_files import (CannotUnpack, JUNK, MAX_NAME, check_tree, copy_folder, copy_tree, delete, folder_name, is_link, long_form,
                        recycle, refuse_links, unpack, whole)
from .storage import OperationBusy, build_lock, write_json

PROGRAM_ID = "04007ef01f8ae000"
DEPTH = 4                                   # runtime/src/services/common.cpp, find_mods
MAX_PICTURE = 2 * 1024**2
MAX_PATH = 240                              # what the runtime opens without long-path support, with some room
SAMPLE = 5000                               # files looked up in the game to tell whether a mod belongs to it
LIMITS = {"name": MAX_NAME, "version": 30, "author": 60, "description": 600}
WRAPPERS = {"atmosphere", "contents", "mods", "titles", "load", "romfs", "exefs"}
REPLACED = ".replaced-"                     # the old copy of a mod while a new one takes its place; .replaced-1a2b3c4d-Name
ADDING = ".adding-"                         # a new mod just before it gets its name; .adding-1a2b3c4d
PICTURES = [(f"{stem}.{kind}", mime) for stem in ("thumb", "icon")
            for kind, mime in (("png", "image/png"), ("jpg", "image/jpeg"), ("jpeg", "image/jpeg"), ("webp", "image/webp"))]


@dataclass
class Mod:
    id: str
    path: Path
    romfs: Path | None
    exefs: Path | None
    on: bool = False
    name: str = ""                          # what decides whether a new mod is this one, see older


# ---- finding ----------------------------------------------------------------------------------------------------------

def folders(path):
    def is_folder(entry):
        try:
            return entry.is_dir()
        except OSError:
            return False                    # A link to a drive that is not ready must not hide everything beside it.

    try:
        with os.scandir(path) as entries:
            inside = [Path(e.path) for e in entries if is_folder(e)]
    except OSError:
        return []
    # A name with half a character cannot be told to the launcher.
    return sorted((p for p in inside if p.name == whole(p.name)), key=lambda p: p.name.lower())


def other_game(name):
    """Whether a folder is named after the title id of another game."""
    return bool(re.fullmatch(r"[0-9a-fA-F]{16}", name)) and name.lower() != PROGRAM_ID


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
                if not child.name.startswith(".") and child.name.lower() not in JUNK and not other_game(child.name):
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
    except (OSError, ValueError, RecursionError):
        data = {}
    data = data if isinstance(data, dict) else {}
    return {key: " ".join(whole(data[key]).split())[:size] if isinstance(data.get(key), str) else ""
            for key, size in LIMITS.items()}


def plain_name(text):
    """A folder or file name without the marks that only sort it or switch it off, such as _01-Name.

    Only a number with a leading zero sorts. In "60 FPS" it is part of the name.
    """
    plain = re.sub(r"^0\d{0,2}[-_. ]+(?=\S)", "", re.sub(r"^[-_]+", "", text)).replace("_", " ").strip()
    return plain or text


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
    """mods are in their new order. One that is away, such as on a drive that is not connected, keeps its place and its switch."""
    here = [m.id for m in mods]
    rest = iter(here)
    order = [next(rest) if key in here else key for key in dict.fromkeys(state["order"])]
    write_json(dirs["settings"] / "mods.json", {**state, "order": [*order, *rest]})


def forget(state, key):
    state["order"] = [i for i in state["order"] if i != key]
    for part in ("on", "pages"):
        state[part].pop(key, None)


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
    files = list(files)
    return sum((Path(romfs) / name).is_file() for name in files[::len(files) // SAMPLE + 1])


def overview(dirs, romfs=None, arabic=()):
    """The list for the launcher. arabic: paths of the Arabic text when it is on; it is laid over every mod."""
    from .arabic_mods import MENU_PICTURES, combinable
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
        shared = [path for path in files[mod.id] if path in combined and winner[path] == mod.id] if mod.on else []
        listed.append({"id": mod.id, **names[mod.id], "on": mod.on, "files": len(files[mod.id]),
                       "size": sum(files[mod.id].values()), "code": mod.exefs is not None,
                       "in_game": belongs(files[mod.id], romfs), "picture": picture(mod.path), "page": state["pages"].get(mod.id),
                       "arabic_files": lost.pop(None, 0),
                       # Of the menu pictures, the title is always the Arabic one, also if the mod changes it.
                       "combined": sum(path != MENU_PICTURES for path in shared), "arabic_title": MENU_PICTURES in shared,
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
            if not is_link(inner):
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
    for mod in list(chosen):
        try:
            refuse_links(mod.romfs)
        except ValueError:
            # The game would leave out the whole mod and say so only in its log.
            print(f"{title(mod)} is not used. Its romfs folder contains a link to another place. Put the files themselves there.", flush=True)
            chosen.remove(mod)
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

def loose_content(folder, romfs):
    """For mods packed without their romfs folder: the shallowest places with folders of the game, each as a list of these folders."""
    if romfs is None or not Path(romfs).is_dir():
        return []
    game = {p.name.lower() for p in folders(romfs)}
    level = [folder]
    for _ in range(DEPTH):
        places = [parts for path in level if (parts := [p for p in folders(path) if p.name.lower() in game]) and belongs(content(path), romfs)]
        if places:
            return places
        level = [child for path in level for child in folders(path)]
    return []


def wrap_loose(folder, romfs):
    """Give mods that were packed without their romfs folder one. What is not the game's, like mod.json or screenshots, stays beside it."""
    for parts in loose_content(folder, romfs):
        inside = parts[0].with_name("romfs")
        inside.mkdir()
        for part in parts:
            part.rename(inside / part.name)
    return find(folder, depth=DEPTH + 2, include_top=True)


def staging(dirs):
    return dirs["caches"] / "mod-staging"


def downloads(dirs):
    return dirs["caches"] / "mod-downloads"


def tidy(dirs):
    """Delete what cancelled or interrupted work left in the cache. What a window still offers is younger than an hour."""
    for old in folders(staging(dirs)):
        with contextlib.suppress(OSError):
            if time.time() - old.stat().st_mtime > 3600:
                delete(old)
    with contextlib.suppress(OperationBusy), build_lock(dirs["settings"] / "mod-download.lock"):
        for old in folders(downloads(dirs)):
            delete(old)


def session_folder(dirs, session):
    if not re.fullmatch(r"[0-9a-f]{16}", str(session)) or not (staging(dirs) / session / "session.json").is_file():
        raise ValueError("This selection has expired. Choose the mod again.")
    return long_form(staging(dirs) / session)


def owned(dirs, path):
    """Whether a mod's folder, or the link to it, lies in the mods folder itself. Behind a link it is the player's own."""
    return path.parent.resolve().is_relative_to(dirs["mods"].resolve())


def short(name):
    """A name to compare. The folder of a mod keeps it like this: not too long, without double spaces or a dot at the end."""
    return folder_name(name).lower()


def replaceable(dirs, state):
    """The mods that a new one may replace. Of two with the same name, the one that is on comes first."""
    mods = [m for m in installed(dirs, state) if owned(dirs, m.path)]
    for mod in mods:
        mod.name = short(title(mod))
    return sorted(mods, key=lambda m: not m.on)


def older(mods, pages, name, files, page=None, guess=False):
    """The mod whose place a new one takes, or None if it goes beside the others.

    The name decides, but not between two pages of GameBanana. A download that says nothing about itself is called after its page,
    which is only a guess: a page can offer a mod and an addition to it, and get a new title for a new version. There, the older
    version is the mod of this page that shares the most files with the new one, and at least half of its own.
    """
    def shared(mod):
        old = content(mod.romfs)
        both = len(old.keys() & files.keys())
        return both if 2 * both >= len(old) else -1

    found = [m for m in mods if m.name == short(name) and (not page or pages.get(m.id, page) == page)]
    if not guess:
        return next(iter(found), None)
    best = max([*found, *(m for m in mods if pages.get(m.id) == page)], key=shared, default=None)
    return best if best and shared(best) >= 0 else None


def call_after_page(mod, about, file, mods, pages, page):
    """Give a download that says nothing about itself a mod.json with what its page says."""
    old = older(mods, pages, about["name"], content(mod.romfs), page, True)
    if any(m.name == short(about["name"]) for m in mods if m is not old):
        # Another file of this page or another page has this title already. The name of the file tells them apart.
        about = {**about, "name": f"{about['name'][:45]} ({plain_name(file)[:30]})"}
    write_json(mod.path / "mod.json", about)


def inspect(dirs, source, romfs=None, page=None, about_page=None):
    """Unpack or copy the chosen file to a private place and say what is in it. Nothing is added yet.

    page is the number of a downloaded mod on GameBanana, about_page what its page says. Many archives say nothing themselves.
    """
    source = Path(source)
    tidy(dirs)
    is_folder = source.is_dir()
    if not is_folder and not source.is_file():
        raise ValueError(f"Could not open {source.name or source}.")
    if not is_folder and source.suffix.lower() not in (".zip", ".7z", ".rar"):
        raise ValueError("Choose a .zip, .7z or .rar file, or a folder.")
    if is_folder and source.resolve().is_relative_to(dirs["mods"].resolve()):
        raise ValueError("This folder is already in the mods folder. Choose Refresh to see it.")
    if is_folder and staging(dirs).resolve().is_relative_to(source.resolve()):
        raise ValueError("FagriShot keeps its own data in this folder. Choose the folder of a mod.")
    session = secrets.token_hex(8)
    area = long_form(staging(dirs) / session)
    unpacked = area / "content"
    unpacked.mkdir(parents=True)
    try:
        if is_folder:
            copy_folder(source, unpacked)
        else:
            unpack(source, staging(dirs) / session / "content")
        check_tree(unpacked)
        found = find(unpacked, depth=DEPTH + 2, include_top=True) or wrap_loose(unpacked, romfs)
        if not found:
            if any(other_game(p.name) for p in unpacked.rglob("*") if p.is_dir()):
                raise ValueError("This mod was made for another game. Nothing was added.")
            raise ValueError("No mod was found in it. A mod has a romfs folder with the files it changes.")
        label = source.name if is_folder else source.stem
        state = load_state(dirs["settings"])
        mods, pages = replaceable(dirs, state), state["pages"]
        guess = bool(about_page and about_page["name"]) and len(found) == 1 and not (found[0].path / "mod.json").exists()
        if guess:
            call_after_page(found[0], about_page, label, mods, pages, page)
        names = [details(m.path)["name"] or whole(display_name(m, label)) for m in found]
        often = Counter(map(short, names))
        offers = []
        for mod, name in zip(found, names):
            files = content(mod.romfs)
            old = older(mods, pages, name, files, page, guess)
            # Variants in a pack can have the same name. Their folders tell them apart.
            shown = f"{name} ({mod.id})" if often[short(name)] > 1 else name
            offers.append({"id": mod.id, **details(mod.path), "name": shown, "title": name, "files": len(files), "size": sum(files.values()),
                           "code": mod.exefs is not None, "in_game": belongs(files, romfs), "installed": old is not None,
                           "replaces": old.id if old else None})
        write_json(area / "session.json", {"offers": offers, "page": page})
        return {"session": session, "source": whole(source.name), "offers": offers}
    except (zipfile.BadZipFile, zlib.error, lzma.LZMAError, NotImplementedError, EOFError, CannotUnpack) as exc:
        delete(area)
        if page:
            # The player never sees a downloaded file, and it is deleted by now.
            raise ValueError(f"FagriShot cannot unpack {source.name}. Open the page of the mod on GameBanana, download the file there and "
                             "unpack it yourself. Then choose Add folder.") from exc
        if isinstance(exc, CannotUnpack):
            raise
        raise ValueError(f"{source.name} is damaged or uses an unsupported format. Download it again.") from exc
    except FileExistsError as exc:
        delete(area)
        raise ValueError("The archive has two files with the same name. Nothing was added.") from exc
    except BaseException:
        delete(area)
        raise


def free_name(folder, name, taken=()):
    """A new folder must not land on something else the player keeps there, or on another mod of the same pack."""
    taken = {t.lower() for t in taken}
    number, target = 2, folder / name
    while target.exists() or target.name.lower() in taken:
        number, target = number + 1, folder / f"{name} ({number})"
    return target


def discard(dirs, session):
    delete(session_folder(dirs, session))


def throw_away(old, name):
    """Recycle the old copy of a mod under a name that is in the list again after Restore. The _ keeps it off until the player wants it."""
    shown = free_name(old.parent, f"_{name} (old)")
    try:
        old.rename(shown)
    except OSError as exc:
        raise ValueError(f"Windows could not move {name} to the Recycle Bin. Close any program that uses its files.") from exc
    recycle(shown)


def mend(dirs):
    """After a stop in the middle of replacing a mod: bring its old copy back, or recycle it if the new one is in place."""
    def walk(path, depth):
        for child in folders(path):
            if re.fullmatch(re.escape(ADDING) + "[0-9a-f]{8}", child.name):
                delete(child)
            elif child.name.startswith(REPLACED):
                original = child.with_name(child.name[len(REPLACED) + 9:])
                with contextlib.suppress(OSError, ValueError):
                    if original.exists():
                        throw_away(child, original.name)
                    else:
                        child.rename(original)
            elif depth < DEPTH and not child.name.startswith(".") and not is_link(child) and not (child / "romfs").exists():
                walk(child, depth + 1)

    walk(dirs["mods"], 1)


def move_all(plan):
    """Put every new mod in its place, or leave everything as it was."""
    moved, name = [], ""

    def move(now, then):
        now.rename(then)
        moved.append((now, then))

    try:
        for name, source, target, old in plan:
            near = target.with_name(ADDING + secrets.token_hex(4))
            try:
                move(source, near)
            except OSError as exc:
                if exc.errno != errno.EXDEV:
                    raise
                # The mods folder is on another drive, and Windows renames only within one. The old copy stays until this one is complete.
                copy_tree(source, near)
                if content(long_form(near)) != content(source):
                    raise OSError("The copy is not complete.") from exc
            if target.exists() or is_link(target):
                move(target, old)
            move(near, target)
    except (OSError, ValueError) as exc:
        for before, now in reversed(moved):
            with contextlib.suppress(OSError):
                now.rename(before)
        if isinstance(exc, ValueError):
            raise
        raise ValueError(f"Windows could not move the files of {name}. Close any program that uses them and try again. Nothing was added.") from exc


def install(dirs, private, session, picks):
    """Add the chosen mods. One that is already there is replaced, keeps its place and its switch, and goes to the Recycle Bin."""
    area = session_folder(dirs, session)
    saved = json.loads((area / "session.json").read_bytes())
    offers = {o["id"]: o for o in saved["offers"]}
    if not isinstance(picks, list) or not picks or any(not isinstance(p, str) or p not in offers for p in picks):
        raise ValueError("Choose at least one mod to add.")
    plan, new = [], []
    with game_closed(private), build_lock(dirs["settings"] / "mods.lock"):
        dirs["mods"].mkdir(parents=True, exist_ok=True)
        mend(dirs)
        present = {m.id: m.path for m in find(dirs["mods"]) if owned(dirs, m.path)}
        # Look at every chosen mod before the first one is moved.
        for key in dict.fromkeys(picks):
            offer = offers[key]
            if not offer["files"]:
                raise ValueError(f"{offer['name']} contains only code, which FagriShot cannot use.")
            source = area / "content" if key == "." else (area / "content").joinpath(*key.split("/"))
            if not source.is_dir():
                raise ValueError("This selection has expired. Choose the mod again.")
            target = present.get(offer["replaces"])
            if target is None:
                target = free_name(dirs["mods"], folder_name(offer["title"]), new)
                new.append(target.name)
            elif target in (t for _, _, t, _ in plan):
                raise ValueError(f"Two of the chosen mods are called {offer['title']}. Choose one of them.")
            longest = max(len(p.relative_to(source).as_posix()) for p in source.rglob("*"))
            if len(str(target)) + 1 + longest > MAX_PATH:
                raise ValueError(f"The file paths in {offer['name']} are too long for Windows. Rename its folder to something shorter.")
            plan.append((offer["name"], source, target, target.with_name(f"{REPLACED}{secrets.token_hex(4)}-{target.name}")))
        try:
            move_all(plan)
            placed = [target.relative_to(dirs["mods"]).as_posix() for _, _, target, _ in plan]
            state = load_state(dirs["settings"])
            state["on"].update(dict.fromkeys(new, True))
            for key in placed:
                state["pages"].pop(key, None)
            if saved.get("page"):
                state["pages"].update(dict.fromkeys(placed, saved["page"]))
            mods = installed(dirs, state)
            save_state(dirs, state, [m for m in mods if m.id not in new] + [m for m in mods if m.id in new])
        finally:
            mend(dirs)
    delete(area)
    return [name for name, _, _, _ in plan]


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


def remove(dirs, private, key):
    with game_closed(private), build_lock(dirs["settings"] / "mods.lock"):
        state = load_state(dirs["settings"])
        mods = installed(dirs, state)
        mod = pick(mods, key)
        if not owned(dirs, mod.path):
            raise ValueError("This mod is outside the mods folder. Remove it in Explorer.")
        for old in folders(mod.path.parent):
            if old.name.startswith(REPLACED) and old.name[len(REPLACED) + 9:] == mod.path.name:
                throw_away(old, mod.path.name)          # mend would take it for the only copy and bring it back.
        recycle(mod.path)
        forget(state, key)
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
        tidy(dirs)
        with build_lock(dirs["settings"] / "mod-download.lock"):
            packed, about_page = browse.download(downloads(dirs), number, file, browse.report)
            try:
                answer["offer"] = inspect(dirs, packed, romfs, number, about_page)
            finally:
                delete(packed.parent)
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
    elif action == "list":
        tidy(dirs)
        with contextlib.suppress(OperationBusy), build_lock(dirs["settings"] / "mods.lock"):
            mend(dirs)
    else:
        raise ValueError("Unknown request for mods.")
    return {**overview(dirs, romfs, arabic), **answer}
