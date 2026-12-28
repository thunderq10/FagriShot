"""Snapshots of the isolated FagriShot save tree; publication and restore use same-volume renames."""
import datetime
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import sys
import uuid
from contextlib import contextmanager, suppress

from .mod_files import long_form
from .storage import move, write_json

ID = re.compile(r"[0-9]{8}T[0-9]{12}Z-[0-9a-f]{8}")
KEEP = 10


def ordinary(path):
    s = path.lstat()
    if path.is_symlink() or getattr(s, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise ValueError("A save or backup contains a link. Use an ordinary local save directory.")
    if not (stat.S_ISREG(s.st_mode) or stat.S_ISDIR(s.st_mode)):
        raise ValueError("Unrecognized file type in the save tree.")


def _remove(folder):
    """Delete a tree of ours. Saves can be write-protected, and their copies then are as well."""
    def writable(function, path, error):
        os.chmod(path, stat.S_IWRITE)
        function(path)

    shutil.rmtree(long_form(folder), onexc=writable)


def _record(path):
    """What a JSON file of ours says. None for one that is all brackets: Python gives up on those in its own way."""
    try:
        return json.loads(path.read_text("utf-8"))
    except RecursionError:
        return None


def inventory(root):
    """The SHA-256 of every file and None for every folder, each folder before what it holds. Neither this nor the copy below calls
    itself for a folder inside a folder: how deep a save tree goes is up to the drive, not to Python."""
    root = long_form(root)
    ordinary(root)
    if not root.is_dir():
        raise ValueError("The selected save tree is not a directory.")
    files, waiting = {}, [("", root)]
    while waiting:
        inside, folder = waiting.pop()
        for item in sorted(folder.iterdir()):
            ordinary(item)
            name = inside + item.name
            if item.is_dir():
                files[name + "/"] = None
                waiting.append((name + "/", item))
            else:
                with item.open("rb") as src:
                    files[name] = hashlib.file_digest(src, "sha256").hexdigest()
    return files


def checked_copy(src, dest):
    expected = inventory(src)
    source, target = long_form(src), long_form(dest)
    target.mkdir()
    try:
        for name, digest in expected.items():
            if digest is None:
                (target / name).mkdir()
            else:
                shutil.copy2(source / name, target / name, follow_symlinks=False)
        for name in reversed(["", *(name for name, digest in expected.items() if digest is None)]):
            with suppress(OSError):     # Windows does not take the time of every folder. Nothing depends on it.
                shutil.copystat(source / name, target / name)
        same = inventory(dest) == expected == inventory(src)
    except FileNotFoundError:
        same = False                    # It was there a moment ago.
    if not same:
        raise ValueError("Save content changed during the copy. Close the game and retry.")
    return expected


def list_backups(dirs):
    folder = dirs["backups"]
    if not folder.exists():
        return []
    ordinary(folder)
    return sorted(p.name for p in folder.iterdir() if ID.fullmatch(p.name) and p.is_dir())


def _prune(dirs):
    keys = list_backups(dirs)
    if len(keys) <= KEEP:
        return
    completed = 0
    for key in reversed(keys):
        backup = dirs["backups"] / key
        try:
            verify(backup, key)
            completed += 1
            if completed > KEEP:
                if {item.name for item in backup.iterdir()} != {"data", "snapshot.json"}:
                    print(f"Preserved backup {key} because it contains additional files.", file=sys.stderr)
                    continue
                _remove(backup)
        except (ValueError, OSError):
            # A damaged, locked or foreign directory must not evict a recoverable snapshot.
            print(f"Could not verify or prune backup {key}. Inspect it before removing any files.", file=sys.stderr)


def _new_id(dirs):
    """The present time, but later than every backup there is. With a clock that once ran ahead, a new backup would count as the oldest."""
    now = datetime.datetime.now(datetime.timezone.utc)
    for key in reversed(list_backups(dirs)):
        try:
            latest = datetime.datetime.strptime(key[:21], "%Y%m%dT%H%M%S%f").replace(tzinfo=datetime.timezone.utc)
            now = max(now, latest + datetime.timedelta(microseconds=1))
            break
        except (ValueError, OverflowError):
            continue            # No date at all, such as a 13th month.
    return now.strftime("%Y%m%dT%H%M%S%fZ-") + uuid.uuid4().hex[:8]


def snapshot(dirs, *, apply_retention=True, reuse_latest=False):
    saves, backups = dirs["saves"], dirs["backups"]
    if not saves.exists():
        return None
    ordinary(saves)
    if not any(saves.iterdir()):
        return None
    backups.mkdir(parents=True, exist_ok=True)
    ordinary(backups)
    if reuse_latest:
        previous = list_backups(dirs)
        if previous:
            latest = previous[-1]
            try:
                if verify(backups / latest, latest) == inventory(saves):
                    return latest
            except (OSError, ValueError):
                # An unreadable or damaged backup cannot cover the current save.
                pass
    key = _new_id(dirs)
    temp = backups / ("pending-" + key)
    temp.mkdir()
    try:
        files = checked_copy(saves, temp / "data")
        write_json(temp / "snapshot.json", {"schema": 1, "product": "FagriShot", "id": key, "files": files})
        move(temp, backups / key)
    finally:
        if temp.exists():
            _remove(temp)
    if apply_retention:
        _prune(dirs)
    return key


def verify(backup, key):
    ordinary(backup)
    record = backup / "snapshot.json"
    ordinary(record)
    descriptor = _record(record)
    actual = inventory(backup / "data")
    if descriptor != {"schema": 1, "product": "FagriShot", "id": key, "files": actual}:
        raise ValueError("Backup integrity check failed. Existing saves are unchanged.")
    return actual


@contextmanager
def _staged_restore(backup, expected, saves):
    incoming = saves.with_name(".incoming-" + uuid.uuid4().hex)
    try:
        if checked_copy(backup / "data", incoming) != expected:
            raise ValueError("Backup changed during restoration.")
        yield incoming
    finally:
        if incoming.exists():
            _remove(incoming)


def _clear_empty(saves):
    """Every command creates an empty saves folder when there is none. That is not a restored tree: a backup is never empty."""
    if saves.exists():
        ordinary(saves)
        if saves.is_dir() and not any(saves.iterdir()):
            saves.rmdir()


def _publish(tree, saves):
    """Put a complete save tree in its place, even if another command creates the empty folder just then."""
    for attempt in range(100):
        _clear_empty(saves)
        try:
            return move(tree, saves)
        except FileExistsError:
            if attempt == 99:
                raise


def recover(dirs):
    saves = dirs["saves"]
    journal = saves.with_name(".fagrishot-restore.json")
    if not journal.exists():
        return
    ordinary(journal)
    record = _record(journal)
    key = record.get("previous") if isinstance(record, dict) else None
    if not isinstance(key, str) or not ID.fullmatch(key):
        raise ValueError("The restore journal is invalid. Existing save trees have been preserved.")
    old = saves.with_name(".saves-before-restore")
    _clear_empty(saves)
    had_old, had_saves = old.exists(), saves.exists()
    if had_old or not had_saves:
        ordinary(dirs["backups"])
        backup = dirs["backups"] / key
        expected = verify(backup, key)
    if had_old:
        ordinary(old)
        remaining = inventory(old)
        if not had_saves:
            if remaining != expected:
                raise ValueError("Previous saves differ from the verified snapshot. The recovery copies are retained.")
            _publish(old, saves)
        else:
            ordinary(saves)
            if not saves.is_dir() or not remaining.items() <= expected.items():
                raise ValueError("Previous saves changed during recovery. Both copies are retained.")
            # Cleanup can have stopped halfway. Every remaining entry still has a verified copy.
            _remove(old)
    elif not had_saves:
        with _staged_restore(backup, expected, saves) as incoming:
            _publish(incoming, saves)
    journal.unlink()


def restore(dirs, key):
    if not ID.fullmatch(key):
        raise ValueError("Select a backup ID from the backup list.")
    recover(dirs)
    ordinary(dirs["backups"])
    backup = dirs["backups"] / key
    expected = verify(backup, key)
    saves = dirs["saves"]
    saves.parent.mkdir(parents=True, exist_ok=True)
    old = saves.with_name(".saves-before-restore")
    with _staged_restore(backup, expected, saves) as temp:
        if old.exists():
            raise ValueError("The previous-save staging folder already exists. Its files have been preserved.")
        # Retain the selected backup through publication, including a failed or interrupted swap.
        previous = snapshot(dirs, apply_retention=False)
        if previous:
            write_json(saves.with_name(".fagrishot-restore.json"), {"previous": previous})
            move(saves, old)
        elif saves.exists():
            saves.rmdir()  # only an empty tree can be removed
        try:
            _publish(temp, saves)
        except OSError:
            recover(dirs)
            raise
        recover(dirs)
        _prune(dirs)
