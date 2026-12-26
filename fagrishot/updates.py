"""Look for a newer player on GitHub and install it in place of this one.

Nothing about the player is sent. A new version is first made ready in .update, beside the installed files: downloaded,
compared with the checksum that GitHub gives for it, unpacked, compared file by file with its own list, and started once
as a test. The installed version stays untouched until all of that has worked. The launcher then exchanges the files of the
package (player_update.rs) and undoes the exchange when anything fails. What does not belong to the package stays where it
is, such as game folders or upscaler files that the player put beside the launcher.
"""
from concurrent.futures import ThreadPoolExecutor
import errno
import hashlib
from http.client import HTTPException
from itertools import count
import json
import os
from pathlib import Path
import re
import shutil
import ssl
import subprocess
import sys
import threading
import time
from urllib.error import HTTPError
from urllib.parse import urlsplit
import urllib.request
import zipfile
import zlib

from .mod_files import delete, is_link, long_form, unsafe
from .storage import OperationBusy, build_lock, write_json

LATEST = "https://api.github.com/repos/thunderq10/FagriShot/releases/latest"
FILES = "https://github.com/thunderq10/FagriShot/releases/download/"
ARCHIVE, LAUNCHER, LIST = "FagriShot-Windows-x64.zip", "FagriShotLauncher.exe", "player-package.json"
AREA, HELPER = ".update", "FagriShotUpdate.exe"
WAY = 1                         # How this version installs the next one. A package that needs another way says so in its list.
MAX_ARCHIVE, MAX_UNPACKED, MAX_FILES = 2 * 1024**3, 8 * 1024**3, 100_000
SPARE = 100 * 1024**2           # what stays free on the drive
WORKERS = 4
# The compiler's own library: 19,000 small files that every build compares with the package's list anyway.
UNHURRIED = ("tools/build/zig/lib/", "licenses/")
OFFLINE = "Could not reach GitHub. Check your connection and try again."
UNVERIFIED = "The connection to GitHub could not be verified. Check the date and time in Windows, then try again, or open the download page."
STOPPED = "The download stopped. Check your connection and try again. FagriShot continues where it stopped."
DAMAGED = "The update is not a complete FagriShot package. Your version was not changed."
BUSY = "Close the game or wait until the build has finished, then update."


def number(text):
    found = re.search(r"v?(\d+)\.(\d+)\.(\d+)", str(text))
    return tuple(map(int, found.groups())) if found else None


# ---- GitHub ------------------------------------------------------------------------------------------------------------

def trusted(address):
    """GitHub itself or the servers it keeps release files on, and only with encryption."""
    part = urlsplit(address)
    host = part.hostname or ""
    return part.scheme == "https" and (host in ("github.com", "api.github.com") or host.endswith(".githubusercontent.com"))


class Redirects(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, request, answer, code, message, headers, target):
        if not trusted(target):
            raise ValueError("GitHub sent the download to an unknown address. Your version was not changed.")
        return super().redirect_request(request, answer, code, message, headers, target)


def connect(address, first=0):
    context = ssl.create_default_context()
    # Security software that inspects web traffic often signs with older certificates, which the strictest rules refuse.
    # The certificate chain and the host name are still checked.
    context.verify_flags &= ~ssl.VERIFY_X509_STRICT
    ask = urllib.request.Request(address, headers={"User-Agent": "FagriShot"})
    if first:
        ask.add_header("Range", f"bytes={first}-")
    return urllib.request.build_opener(urllib.request.HTTPSHandler(context=context), Redirects).open(ask, timeout=30)


def unverified(exc):
    """Windows does not know the certificate, or it is not valid at the time that the clock shows."""
    return isinstance(getattr(exc, "reason", exc), ssl.SSLCertVerificationError)


def newest():
    """The newest release: its version, its date and its file. The file is None if FagriShot could not verify it."""
    try:
        with connect(LATEST) as answer:
            release = json.loads(answer.read(4_000_000))
        version, published = number(release["tag_name"]), str(release.get("published_at") or "")[:10]
        file = next((f for f in map(release_file, release.get("assets") or ()) if f), None)
    except HTTPError as exc:
        if exc.code in (403, 429):
            raise ValueError("GitHub is not answering your network at the moment because of too many requests. Try again in an hour.") from exc
        raise ValueError(OFFLINE) from exc
    except (OSError, HTTPException, ValueError, KeyError, TypeError, AttributeError) as exc:
        raise ValueError(UNVERIFIED if unverified(exc) else OFFLINE) from exc
    if version is None:
        raise ValueError("The newest release on GitHub has no version number. Open the download page to see it.")
    return version, published, file


def release_file(asset):
    digest = re.fullmatch(r"sha256:([0-9a-f]{64})", str(asset.get("digest")))
    size, address = asset.get("size"), str(asset.get("browser_download_url"))
    if (asset.get("name") != ARCHIVE or asset.get("state") != "uploaded" or not digest or not address.startswith(FILES)
            or not isinstance(size, int) or not 0 < size <= MAX_ARCHIVE):
        return None
    return {"address": address, "size": size, "sha256": digest[1]}


def check(version, root):
    latest, published, file = newest()
    return {"current": version, "latest": ".".join(map(str, latest)), "newer": latest > number(version), "published": published,
            "size": file["size"] if file else 0, "installable": bool(file) and (root / LIST).is_file()}


# ---- make ready --------------------------------------------------------------------------------------------------------

def prepare(root, private, current, say=lambda *step: None):
    """Make the newest release ready in .update and return its version. The launcher then exchanges the files."""
    if not (root / LIST).is_file():
        raise ValueError("This copy of FagriShot was built from its source. Update it from there.")
    try:
        with build_lock(private / "build.lock"):
            pass
    except OperationBusy:
        raise ValueError(BUSY) from None
    while finish(root, private):
        pass                            # What is left of the update before this one.
    with build_lock(private / "update.lock"):
        latest, _, file = newest()
        if latest <= number(current):
            raise ValueError(f"You already have the newest version, {current}.")
        if file is None:
            raise ValueError("GitHub gives no checksum for the new version, so FagriShot does not install it. Open the download page instead.")
        version = ".".join(map(str, latest))
        area = own_area(root)
        new, part = area / "new", area / f"{file['sha256'][:16]}.part"
        files = made_ready(area, version, file)     # The exchange may have had to wait, for example for a game that was still open.
        if files is None:
            clear(area, keep=part.name)
            download(file, part, say)
            files = unpack(part, new, version, say)
            say("test")
            try_out(new, version)
            if any(not (long_form(new) / name).is_file() for name in files):
                raise ValueError("A file of the update disappeared after unpacking. A virus scanner may have removed it. Your version was not changed.")
        plan = exchange(root, files, current, version, file)
        helper = area / HELPER
        if not helper.is_file() or digest_of(helper) != files[LAUNCHER]:
            shutil.copyfile(new / LAUNCHER, helper)
        write_json(area / "plan.json", plan)
        part.unlink(missing_ok=True)
        return version


def own_area(root):
    area = root / AREA
    try:
        if is_link(area):
            raise ValueError("The .update folder of FagriShot is a link to another place. Remove it, then update.")
        area.mkdir(exist_ok=True)
        (area / "probe").write_bytes(b"")
        (area / "probe").unlink()
    except OSError as exc:
        raise ValueError("FagriShot cannot write to its own folder. Move the folder to a place of your own, such as Documents, "
                         "or open the download page.") from exc
    try:
        (area / "old").rmdir()          # Only if it is empty: an update was undone, and something still held the folder.
    except OSError:
        pass
    if (area / "old").exists():
        raise ValueError("An earlier update has not been finished. Close FagriShot, open it again, then update.")
    return area


def clear(area, keep=None):
    if not all([remove(item) for item in list(area.iterdir()) if item.name != keep]):
        raise ValueError("Another program is using files of an earlier update. Restart Windows, then update.")


def room(folder, needed):
    free = shutil.disk_usage(folder).free
    if free < needed + SPARE:
        drive = Path(folder).anchor.rstrip("\\") or str(folder)
        raise ValueError(f"The update needs about {(needed + SPARE) / 1e9:.1f} GB of free space on {drive}, and {free / 1e9:.1f} GB is left. "
                         "Your version was not changed.")


def download(file, part, say):
    """Fetch the file, and after an interruption only the rest of it. It counts when its checksum is right."""
    size, failures = file["size"], 0
    # A package unpacks to a little more than three times its size.
    room(part.parent, 4 * size + size // 2 - (part.stat().st_size if part.exists() else 0))
    while True:
        have = part.stat().st_size if part.exists() else 0
        if have > size:
            part.unlink()
            have = 0
        if have == size:
            break
        before = have
        try:
            with connect(file["address"], have) as answer, part.open("ab") as out:
                if have and answer.status != 206:       # The server starts again from the front.
                    out.truncate(0)
                    have = 0
                while block := answer.read(256 * 1024):
                    have += len(block)
                    if have > size:
                        raise ValueError(DAMAGED)
                    out.write(block)
                    say("download", have, size)
            if have < size:
                raise OSError("The connection ended early.")
        except (OSError, HTTPException) as exc:
            if getattr(exc, "errno", None) == errno.ENOSPC:
                room(part.parent, 4 * size)
            if unverified(exc):
                raise ValueError(UNVERIFIED) from exc
            if isinstance(exc, HTTPError) and exc.code == 416:
                part.unlink(missing_ok=True)            # What is here does not fit the file. Start from the front.
            elif isinstance(exc, HTTPError) and exc.code in (401, 403, 404, 410):
                raise ValueError(STOPPED) from exc
            failures = 1 if have > before else failures + 1
            if failures > 5:
                raise ValueError(STOPPED) from exc
            time.sleep(min(2 ** failures, 15))
    say("check")
    if digest_of(part) != file["sha256"]:
        part.unlink()
        raise ValueError("The download is damaged. Try again.")


def package_files(data, version=None):
    """The files of a package and their checksums, from its own list."""
    try:
        package = json.loads(data)
        files = package["files"]
        if package["product"] != "FagriShot" or not files or not isinstance(files, dict):
            raise ValueError
        if version is not None:
            if package.get("update", WAY) != WAY:
                raise ByHand
            if package["version"] != version or package.get("draft"):
                raise ValueError
        for name, digest in files.items():
            if any(map(unsafe, name.split("/"))) or not re.fullmatch(r"[0-9a-f]{64}", digest):
                raise ValueError
        if len({name.casefold() for name in files}) != len(files):
            raise ValueError
        return files
    except ByHand:
        raise ValueError("This version has to be installed by hand once. Open the download page, extract the ZIP and start the launcher in it.") from None
    except (ValueError, KeyError, TypeError, AttributeError) as exc:
        raise ValueError(DAMAGED if version else "The list of FagriShot's own files is damaged. Open the download page and extract the ZIP into a new folder.") from exc


class ByHand(Exception):
    pass


def unpack(part, new, version, say):
    """Write every file of the package and compare it with the package's list."""
    try:
        with zipfile.ZipFile(part) as packed:
            members = packed.infolist()
            if packed.getinfo(LIST).file_size > 64 * 1024**2:
                raise ValueError(DAMAGED)
            files = package_files(packed.read(LIST), version)
    except (zipfile.BadZipFile, KeyError, NotImplementedError, RuntimeError) as exc:
        raise ValueError(DAMAGED) from exc
    total = sum(m.file_size for m in members)
    if (sorted(m.filename for m in members) != sorted([*files, LIST]) or len(members) > MAX_FILES or total > MAX_UNPACKED
            or not {LAUNCHER, "tools/python/python.exe", "scripts/fagrishot.py"} <= files.keys()):
        raise ValueError(DAMAGED)
    room(new.parent, total)
    base, done, turn, stop = long_form(new), 0, threading.Lock(), threading.Event()
    for folder in sorted({m.filename.rpartition("/")[0] for m in members}):
        (base / folder).mkdir(parents=True, exist_ok=True)
    members.sort(key=lambda m: m.file_size, reverse=True)

    def write(share):
        nonlocal done
        with zipfile.ZipFile(part) as packed:
            for member in members[share::WORKERS]:
                if stop.is_set():
                    return
                digest = hashlib.sha256()
                with packed.open(member) as source, (base / member.filename).open("xb") as out:
                    while block := source.read(1024 * 1024):
                        digest.update(block)
                        out.write(block)
                    if not member.filename.startswith(UNHURRIED):
                        out.flush()
                        os.fsync(out.fileno())          # The new version must still start if the power fails right after the exchange.
                if member.filename != LIST and digest.hexdigest() != files[member.filename]:
                    raise ValueError(DAMAGED)
                with turn:
                    done += member.file_size
                    say("unpack", done, total)

    def worker(share):
        try:
            write(share)
        except BaseException:
            stop.set()
            raise

    try:
        with ThreadPoolExecutor(WORKERS) as pool:
            list(pool.map(worker, range(WORKERS)))
    except (OSError, zipfile.BadZipFile) as exc:
        if getattr(exc, "errno", None) == errno.ENOSPC:
            room(new.parent, total)
        raise ValueError("The update could not be unpacked. Check the free space on your drive and your virus scanner, then try again. "
                         "Your version was not changed.") from exc
    return files


def try_out(new, version):
    """Start the new version once. What does not run on this PC is noticed before anything is exchanged."""
    try:
        run = subprocess.run([new / "tools/python/python.exe", "-I", "-B", "-X", "utf8", new / "scripts/fagrishot.py", "update-test"],
                             cwd=new.parent, stdin=subprocess.DEVNULL, capture_output=True, timeout=180,
                             creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        works = run.returncode == 0 and json.loads(run.stdout)["version"] == version
    except (OSError, ValueError, KeyError, TypeError, subprocess.TimeoutExpired):
        works = False
    if not works:
        raise ValueError("The new version does not start on this PC, perhaps because of a virus scanner. Your version was not changed.")


def names_at_the_top(files):
    return sorted({name.split("/")[0] for name in files} - {LAUNCHER} | {LIST})


def mark(launcher):
    """Size and CRC-32 of a launcher, to tell the old one from the new one. player_update.rs makes the same."""
    try:
        data = launcher.read_bytes()
    except FileNotFoundError:
        return ""
    return f"{len(data)}-{zlib.crc32(data):08x}"


def exchange(root, files, current, version, file):
    """What the launcher moves: the entries of both packages in the player's folder. Everything else there is the player's.

    The launcher of the installed version carries it out or undoes it, so the plan has to stay as it is in later versions.
    """
    old, new = names_at_the_top(package_files((root / LIST).read_bytes())), names_at_the_top(files)
    known = {name.casefold() for name in old}
    for name in new:
        if name.casefold() not in known and os.path.lexists(root / name):
            raise ValueError(f"Your FagriShot folder has something of your own named {name}, and the new version brings its own. "
                             "Rename yours, then update.")
    return {"schema": 1, "from": current, "to": version, "archive": file["sha256"], "old": old, "new": new,
            "launcher": [mark(root / LAUNCHER), mark(root / AREA / "new" / LAUNCHER)]}


def read_plan(area):
    try:
        plan = json.loads((area / "plan.json").read_bytes())
        if not (number(plan["from"]) and number(plan["to"]) and isinstance(plan["new"], list)):
            return None
        before, after = plan["launcher"]
        return plan if after else None
    except (OSError, ValueError, KeyError, TypeError):
        return None


def made_ready(area, version, file):
    """The files of the version that an earlier try has made ready, if it is still complete."""
    plan = read_plan(area)
    if not plan or (plan["to"], plan.get("archive")) != (version, file["sha256"]):
        return None
    new = long_form(area / "new")
    try:
        files = package_files((new / LIST).read_bytes(), version)
        return files if all(digest_of(new / name) == digest for name, digest in files.items()) else None
    except (OSError, ValueError):
        return None


def digest_of(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


# ---- afterwards --------------------------------------------------------------------------------------------------------

def unfinished(root, plan):
    """The exchange has begun, and the launcher is still the old one. A third one means that the player extracted another version."""
    before, after = plan["launcher"]
    if before == after:                 # Two versions with the same launcher. Then the other entries have to tell.
        return any(os.path.lexists(root / AREA / "new" / name) for name in plan["new"])
    return mark(root / LAUNCHER) in (before, "")


def finish(root, private):
    """What became of an update, if there was one. The first call after it gives the player's own files back their place, and the
    next one removes the replaced version, which takes a while."""
    area, result = root / AREA, {}
    if not area.is_dir() or is_link(area):
        return result
    with build_lock(private / "update.lock"):
        failed = area / "failed.txt"
        if failed.is_file():
            result["failed"] = failed.read_text("utf-8", "replace").strip()
            failed.unlink()
        plan, old = read_plan(area), area / "old"
        if plan is None and old.exists():
            return result
        if plan and not plan.get("told"):
            if old.exists():
                if unfinished(root, plan):
                    return result       # The launcher undoes that when it starts.
            elif (area / "new" / LAUNCHER).exists() and (area / HELPER).exists():
                return result           # Ready.
            else:
                plan = None             # Something has removed a part of it, so the rest is of no use any more.
        if plan and not plan.get("carried"):
            previous, version = (".".join(map(str, number(plan[key]))) for key in ("from", "to"))
            kept, complete = carry_over(root, old, previous)
            if not plan.get("told"):
                installed = mark(root / LAUNCHER) == plan["launcher"][1]
                result = {"updated": version, "previous": previous, "kept": kept} if installed else {}
            plan.update(told=True, carried=complete)
            write_json(area / "plan.json", plan)
            if result or not complete:
                return result   # The window says so at once and asks again. If a file could not go back yet, the next start tries it.
        # Another program may still hold something. Then the plan stays as well, and the next start tries again.
        # Without a plan there is at most an interrupted download, which the next one continues.
        if all([remove(item) for item in area.iterdir() if item.name != "plan.json" and (plan or item.suffix != ".part")]):
            remove(area / "plan.json")
        try:
            area.rmdir()
        except OSError:
            pass
    return result


def remove(item):
    for pause in (0.2, 0.5, 1, 2, None):
        try:
            if is_link(item) or item.is_file():
                item.unlink()
            elif item.exists():
                delete(item)
        except OSError:
            pass
        if not os.path.lexists(item):
            return True
        if pause:
            time.sleep(pause)
    return False


def carry_over(root, old, previous):
    """Files the player put into folders of the package go back to their place, or into a folder of their own if it is taken.
    A file of the package that the player has changed goes there as well.

    Returns the name of that folder if it was needed, and whether every file could be moved.
    """
    ours = {name.casefold(): digest for name, digest in package_files((old / LIST).read_bytes()).items()} | {LIST: "", LAUNCHER.casefold(): ""}
    folders = {"/".join(parts[:n]) for parts in (name.split("/") for name in ours) for n in range(1, len(parts))}
    base, kept, complete = long_form(root), "", True

    def beside(name):
        nonlocal kept
        for n in count(1):
            folder = f"kept-from-{previous}" + (f"-{n}" if n > 1 else "")
            if not os.path.lexists(base / folder / name):       # It is there if the player went back to that version once.
                (base / folder / name).parent.mkdir(parents=True, exist_ok=True)
                kept = kept or folder
                return base / folder / name

    def changed(path, known):
        # The build tools are thousands of files that nobody edits.
        return ours[known] and not known.startswith(("tools/", "licenses/")) and digest_of(path) != ours[known]

    def visit(folder, above):
        nonlocal complete
        for entry in sorted(os.scandir(folder), key=lambda e: e.name):
            name, path = f"{above}{entry.name}", folder / entry.name
            known = name.casefold()
            if entry.name == "__pycache__" or known.endswith(".pyc"):
                continue
            if known in folders and entry.is_dir() and not is_link(path):
                visit(path, name + "/")
                continue
            target = base / name
            try:
                if known in ours:
                    if changed(path, known):
                        os.rename(path, beside(name))
                    continue
                os.rename(path, beside(name) if os.path.lexists(target) or not target.parent.is_dir() else target)
            except OSError:
                complete = False

    visit(long_form(old), "")
    return kept, complete


def self_test(version):
    """Load everything the player needs. The version before this one asks for it, so this command and its answer have to stay."""
    from . import (arabic, arabic_campaign, arabic_font, arabic_mods, browse, build, graphics, inputs, localization,  # noqa: F401
                   mods, player_build, requirements, saves, shaders)
    if build.PLAYER_PACKAGE.is_file():
        import capstone, elftools, lz4.block, unicorn, zbic, zstandard  # noqa: E401, F401
    return {"version": version}


def report(step, done=0, whole=0, shown=[0.0]):
    """The launcher reads these lines while an update is made ready."""
    now = time.monotonic()
    if done in (0, whole) or now - shown[0] > 0.2:
        shown[0] = now
        print(f"[update] {step} {done} {whole}", file=sys.stderr, flush=True)
