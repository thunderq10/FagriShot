"""Handle the files of mods safely: unpack what strangers packed, and take folders away without losing anything.

Archives are unpacked into a private folder. Names, links, the number of files and their real size are checked there
before the player is asked anything. Windows treats some names in a special way, such as NUL or one that ends with a dot.
A 7z or rar archive can create them, and ordinary paths can then neither measure nor delete them. That is why this module
walks and deletes through the long form of a path.
"""
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import zipfile

MAX_FILES, MAX_BYTES = 100_000, 8 * 1024**3        # files and folders together; what comes out, not what is claimed
MAX_NAME = 80
JUNK = {"__macosx", ".ds_store", "thumbs.db", "desktop.ini"}
RESERVED = re.compile(r"(?i)(con|prn|aux|nul|com[0-9¹²³]|lpt[0-9¹²³]|conin\$|conout\$|clock\$) *(\..*)?")
SIGNATURES = {b"7z\xbc\xaf'\x1c": ".7z", b"Rar!\x1a\x07": ".rar"}
UNSAFE = re.compile(r'[<>:"|?*\x00-\x1f]')


def long_form(path):
    """The path in the form in which Windows takes any length and every name as it is."""
    text = str(Path(path).absolute())
    return Path("\\\\?\\" + text) if sys.platform == "win32" and not text.startswith("\\\\") else Path(text)


def is_link(path):
    return path.is_symlink() or path.is_junction()


def whole(text):
    """Text without halves of characters. JSON and NTFS can carry them, but no answer to the launcher can."""
    return text.encode("utf-8", "replace").decode("utf-8")


def folder_name(text):
    """A safe name for a new folder."""
    text = " ".join(UNSAFE.sub(" ", text.replace("/", " ").replace("\\", " ")).split()).strip(" .")
    text = re.sub(r"^[-_.]+", "", text)[:MAX_NAME].strip(" .")
    return "Mod" if not text else "Mod " + text if RESERVED.fullmatch(text) else text


# ---- what is refused ---------------------------------------------------------------------------------------------------

class CannotUnpack(ValueError):
    """Another program may still be able to open the archive."""


def unsafe(name):
    return name in ("", ".", "..") or bool(UNSAFE.search(name) or RESERVED.fullmatch(name)) or name[-1] in " ."


def unsafe_name(name):
    return ValueError(f"The archive has a file name that is not safe on Windows: {name[:120]!r}. Nothing was added.")


def too_large():
    return ValueError(f"The mod has more than {MAX_FILES:,} files or {MAX_BYTES // 1024**3} GB. Nothing was added.")


def linked():
    return ValueError("The mod contains a link to another place. Nothing was added.")


def usage(folder):
    """How many files and folders there are, and their size."""
    count = size = 0
    for base, inside, names in os.walk(long_form(folder)):
        count += len(inside) + len(names)
        for name in names:
            try:
                size += os.lstat(os.path.join(base, name)).st_size
            except OSError:
                continue
    return count, size


def refuse_links(folder):
    waiting = [long_form(folder)]
    while waiting:
        try:
            with os.scandir(waiting.pop()) as entries:
                for entry in entries:
                    # The listing says what is a link. Asking Windows about every file takes seconds for a large mod, at each Play.
                    if entry.is_symlink() or entry.is_junction():
                        raise linked()
                    if entry.is_dir(follow_symlinks=False):
                        waiting.append(entry.path)
        except OSError:
            continue


def check_tree(folder):
    """What was unpacked or copied: ordinary files and folders with safe names, within the limits."""
    refuse_links(folder)
    files = 0
    for _, inside, names in os.walk(long_form(folder)):
        files += len(names)
        for name in [*inside, *names]:
            if unsafe(name):
                raise unsafe_name(name)
    count, size = usage(folder)
    if count > MAX_FILES or size > MAX_BYTES:
        raise too_large()
    if not files:
        raise ValueError("There are no files in it. Nothing was added.")


# ---- unpacking ---------------------------------------------------------------------------------------------------------

def member_parts(name):
    """The path of an archive member as safe parts, or None for one to leave out."""
    parts = [p for p in name.replace("\\", "/").split("/") if p not in ("", ".")]
    if name.startswith(("/", "\\")) or not parts or any(map(unsafe, parts)):
        raise unsafe_name(name)
    return None if any(p.lower() in JUNK for p in parts) else parts


def unpack(source, folder):
    """Unpack by what the file is, not by its name. Windows' tar knows many more formats, and none of them is meant here."""
    with source.open("rb") as stream:
        start = stream.read(8)
    if any(start.startswith(signature) for signature in SIGNATURES):
        unpack_other(source, folder)
    else:
        unpack_zip(source, folder)


def unpack_zip(source, folder):
    written, folder = 0, long_form(folder)
    with zipfile.ZipFile(source) as archive:
        members = archive.infolist()
        if len(members) > MAX_FILES or sum(m.file_size for m in members) > MAX_BYTES:
            raise too_large()
        for member in members:
            if member.flag_bits & 1:
                raise CannotUnpack("The archive is protected with a password. Unpack it yourself, then choose Add folder.")
            if stat.S_ISLNK(member.external_attr >> 16):
                raise linked()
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


def unpack_other(source, folder):
    """.7z and .rar through Windows' own tar, which keeps every file below the folder it unpacks into.

    tar cannot open a path with characters outside the code page of this Windows, such as an Arabic user name on an English
    one. That is why it reads the archive as its input and starts in the folder.
    """
    tool = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "tar.exe"
    advice = "Unpack it yourself, then choose Add folder."
    if not tool.is_file():
        raise CannotUnpack(f"This version of Windows cannot unpack {source.suffix} files. {advice}")
    with source.open("rb") as packed, tempfile.TemporaryFile() as errors:
        process = subprocess.Popen([tool, "-xf", "-"], cwd=folder, stdin=packed, stdout=subprocess.DEVNULL, stderr=errors,
                                   creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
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
            # The last line only says that there were errors.
            reason = [line for line in errors.read(2000).decode("utf-8", "replace").strip().splitlines() if "Error exit delayed" not in line]
            raise CannotUnpack(f"Windows could not unpack {source.name}. {advice}" + (f" ({reason[0]})" if reason else ""))
    if not usage(folder)[0]:
        # tar also ends without an error on some damaged archives.
        raise CannotUnpack(f"Windows found no files in {source.name}. {advice}")


def copy_folder(source, folder):
    """Links are refused before anything is copied: one could lead to a whole drive."""
    refuse_links(source)
    count, size = usage(source)
    if count > MAX_FILES or size > MAX_BYTES:
        raise too_large()
    copy_tree(source, folder)


def copy_tree(source, folder):
    try:
        shutil.copytree(long_form(source), long_form(folder), dirs_exist_ok=True)
    except shutil.Error as exc:
        # It lists every file that failed, thousands on a full drive. The first one says why.
        name, _, reason = exc.args[0][0]
        reason = re.sub(r"^\[\w+ \d+\] |: '.*$", "", str(reason))
        raise ValueError(f"Windows could not copy {Path(name).name}: {reason}. Nothing was added.") from exc


# ---- taking away -------------------------------------------------------------------------------------------------------

def delete(folder):
    """Delete a folder of our own cache for good, with read-only files and names that Windows treats in a special way."""
    def writable(function, path, error):
        try:
            os.chmod(path, stat.S_IWRITE)
            function(path)
        except OSError:
            pass                # What another program still holds is left for the next time.

    shutil.rmtree(long_form(folder), onexc=writable)


def recycle(path):
    """Move a folder to the Windows Recycle Bin. A link is only removed itself; its target stays."""
    if is_link(path):
        os.unlink(path)
        return
    if sys.platform != "win32":
        shutil.rmtree(path)
        return
    import ctypes
    from ctypes import wintypes

    class Operation(ctypes.Structure):
        _fields_ = [("window", wintypes.HWND), ("function", wintypes.UINT), ("source", wintypes.LPCWSTR),
                    ("target", wintypes.LPCWSTR), ("flags", ctypes.c_ushort), ("aborted", wintypes.BOOL),
                    ("names", ctypes.c_void_p), ("title", wintypes.LPCWSTR)]

    # FO_DELETE with FOF_ALLOWUNDO, NOCONFIRMATION, SILENT, NOERRORUI. WANTNUKEWARNING: when the Recycle Bin is off or too
    # small, Windows asks the player before it deletes for good. The list of paths ends with an empty one. Every drive has its
    # own bin, so the path must not lead there through a link.
    names = ctypes.create_unicode_buffer(str(path.parent.resolve() / path.name) + "\0")
    operation = Operation(None, 3, ctypes.cast(names, wintypes.LPCWSTR), None, 0x40 | 0x10 | 0x4 | 0x400 | 0x4000, False, None, None)
    if ctypes.windll.shell32.SHFileOperationW(ctypes.byref(operation)) or operation.aborted or path.exists():
        raise ValueError(f"Windows could not move {path.name} to the Recycle Bin. Close any program that uses its files.")
