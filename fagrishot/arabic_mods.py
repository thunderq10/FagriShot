"""The Arabic text together with mods that change the same files.

The Arabic text is laid over every mod. For a message table or a layout that a mod also changes, that alone would throw
away what the mod brings: the name of a new class, a longer menu. Those files are combined at Play:

* In a message table, a message that the mod added or changed keeps the mod's words. All others are Arabic.
* A layout of the mod gets the alignment of Arabic paragraphs.
* The archive of menu pictures holds 285 of them, and only the title is Arabic. The mod's archive gets that one picture.

Other pictures and the fonts of the Arabic text replace those of a mod.
"""
from pathlib import Path
import re
import shutil
import struct

from .localization import MAX_RESOURCE, LocalizationError, MessageTable, unpack
from .localization_layout import MAX_ARCHIVE, PARAGRAPHS, align_archive
from .localization_logo import _ARCHIVE

_MESSAGES = re.compile(r"msg/usen/[a-z0-9_-]+\.msbt\.zst")
_LAYOUTS = {path.lower(): path for path in PARAGRAPHS}
MENU_PICTURES = _ARCHIVE.as_posix().lower()
_TITLE = b"Title_TitleLogo_USen^q"


def combinable(path):
    return bool(_MESSAGES.fullmatch(path.lower())) or path.lower() in _LAYOUTS or path.lower() == MENU_PICTURES


def merge_messages(game, arabic, modded):
    """Three versions of one table in, the combined one out. An entry is compared and taken as a whole."""
    original, translated, changed = MessageTable(game), MessageTable(arabic), MessageTable(modded)
    entries = {}
    for label, index in changed.labels.items():
        if label in original.labels and label in translated.labels and changed.raw_entry(index) == original.raw_entry(original.labels[label]):
            entries[index] = translated.raw_entry(translated.labels[label])
    return changed.rebuilt(entries)


def pictures(raw):
    """{name: (its description, where its pixels start and end)} in an archive of menu pictures. Everything has to lie inside."""
    whole, bntx = struct.unpack_from("<II", raw, 8)
    packed, = struct.unpack_from("<I", raw, 44)
    size, count, table = struct.unpack_from("<I4xIQ", raw, bntx + 28)
    if raw[:4] != b"SARC" or raw[bntx:bntx + 4] != b"BNTX" or whole != len(raw) or not size <= packed <= whole - bntx:
        raise LocalizationError("Expected an archive of menu pictures.")
    found = {}
    for i in range(count):
        header = bntx + struct.unpack_from("<Q", raw, bntx + table + 8 * i)[0]
        name, _, places = struct.unpack_from("<QQQ", raw, header + 96)
        length, = struct.unpack_from("<H", raw, bntx + name)
        name = raw[bntx + name + 2:bntx + name + 2 + length]
        start = bntx + struct.unpack_from("<Q", raw, bntx + places)[0]
        end = start + struct.unpack_from("<I", raw, header + 80)[0]
        if raw[header:header + 4] != b"BRTI" or name in found or end > len(raw):
            raise LocalizationError("Invalid menu picture.")
        found[name] = raw[header + 16:header + 96], start, end
    return found


def add_title(modded, arabic):
    """The mod's archive of menu pictures with the Arabic title. The title has to have the same size and format in both."""
    theirs, ours = pictures(modded), pictures(arabic)
    # The game looks for one file, which the first bytes name, and in it for every picture by its name.
    if modded[16:44] != arabic[16:44] or not ours.keys() <= theirs.keys() or theirs[_TITLE][0] != ours[_TITLE][0]:
        raise LocalizationError("The mod's menu pictures are arranged in another way.")
    (_, start, end), (_, first, last) = theirs[_TITLE], ours[_TITLE]
    return modded[:start] + arabic[first:last] + modded[end:]


def combine(romfs, arabic, files, target):
    """Write the combined files below target. files: {path as the game compares it: file of the mod that is used}.

    Returns the paths that could not be combined. For them the Arabic file is used, as without this step.
    """
    import zstandard

    if target.exists():
        shutil.rmtree(target)
    def table(folder, name, limit=MAX_RESOURCE):
        return unpack((Path(folder) / name).read_bytes(), limit)

    failed = []
    for path, source in sorted(files.items()):
        try:
            if path in _LAYOUTS:
                packed, _ = align_archive(source.read_bytes(), _LAYOUTS[path])
            elif path == MENU_PICTURES:
                packed = zstandard.ZstdCompressor(level=3).compress(
                    add_title(table(source.parent, source.name, MAX_ARCHIVE), table(arabic, _ARCHIVE, MAX_ARCHIVE)))
            else:
                name = Path("Msg/USen") / source.name
                packed = zstandard.ZstdCompressor(level=3).compress(
                    merge_messages(table(romfs, name), table(arabic, name), table(source.parent, source.name)))
        except (OSError, ValueError, KeyError, IndexError, OverflowError, MemoryError, struct.error, zstandard.ZstdError):
            # A damaged file of a mod must not stop Play.
            failed.append(path)
            continue
        out = target / (_LAYOUTS.get(path) or (_ARCHIVE if path == MENU_PICTURES else Path("Msg/USen") / source.name))
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(packed)
    return failed
