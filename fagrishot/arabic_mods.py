"""The Arabic text together with mods that change the same files.

The Arabic text is laid over every mod. For a message table or a layout that a mod also changes, that alone would throw
away what the mod brings: the name of a new class, a longer menu. Those files are combined at Play:

* In a message table, a message that the mod added or changed keeps the mod's words. All others are Arabic.
* A layout of the mod gets the alignment of Arabic paragraphs.

Pictures and fonts of the Arabic text replace those of a mod.
"""
from pathlib import Path
import re
import shutil
import struct

from .localization import MAX_RESOURCE, MessageTable, unpack
from .localization_layout import PARAGRAPHS, align_archive

_MESSAGES = re.compile(r"msg/usen/[a-z0-9_-]+\.msbt\.zst")
_LAYOUTS = {path.lower(): path for path in PARAGRAPHS}


def combinable(path):
    return bool(_MESSAGES.fullmatch(path.lower())) or path.lower() in _LAYOUTS


def merge_messages(game, arabic, modded):
    """Three versions of one table in, the combined one out. An entry is compared and taken as a whole."""
    original, translated, changed = MessageTable(game), MessageTable(arabic), MessageTable(modded)
    entries = {}
    for label, index in changed.labels.items():
        if label in original.labels and label in translated.labels and changed.raw_entry(index) == original.raw_entry(original.labels[label]):
            entries[index] = translated.raw_entry(translated.labels[label])
    return changed.rebuilt(entries)


def combine(romfs, arabic, files, target):
    """Write the combined files below target. files: {path as the game compares it: file of the mod that is used}.

    Returns the paths that could not be combined. For them the Arabic file is used, as without this step.
    """
    import zstandard

    if target.exists():
        shutil.rmtree(target)
    def table(folder, name):
        return unpack((Path(folder) / name).read_bytes(), MAX_RESOURCE)

    failed = []
    for path, source in sorted(files.items()):
        try:
            if path in _LAYOUTS:
                packed, _ = align_archive(source.read_bytes(), _LAYOUTS[path])
            else:
                name = Path("Msg/USen") / source.name
                packed = zstandard.ZstdCompressor(level=3).compress(
                    merge_messages(table(romfs, name), table(arabic, name), table(source.parent, source.name)))
        except (OSError, ValueError, IndexError, MemoryError, struct.error, zstandard.ZstdError):
            # A damaged file of a mod must not stop Play.
            failed.append(path)
            continue
        out = target / (_LAYOUTS.get(path) or Path("Msg/USen") / source.name)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(packed)
    return failed
