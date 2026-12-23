"""Start Arabic paragraphs at the right edge of their field.

The game's layouts (Layout/*.arc.zst: SARC archives with BFLYT layouts) place a text at the left, centre or right of its
field. Dialogue, help boxes and other paragraphs start at the left. For Arabic they start at the right, in the same field.
Only that setting changes, in a copy of the player's own archive. Short labels beside icons stay where they are: at the
other end of a wide field they would stand apart from what they belong to.
"""
import struct
from pathlib import Path

from .localization import LocalizationError, _ordinary, _separate, unpack

# {archive: {layout: {text pane: how far the field itself moves sideways}}}
PARAGRAPHS = {
    "Layout/Common.arc.zst": {
        # The talk window, two and three lines. The arrow that asks for the next line stands right beside the field.
        "Common_Talk": {"T_Message": -36, "T_Message_3": -36},
        "Common_TalkLog_Item": {"T_Message": 0, "T_Message3": 0},   # the same lines in the log
        "Common_InfoTxt": {"T_Txt": 0},                             # help beside an item or a skill
        "Common_UnitInfoFull_InfoTxt": {"T_Txt": 0},                # help on the unit page
        "Common_QuestInfo": {"T_Help": 0},                          # what a quest is about
    },
    "Layout/Ending.arc.zst": {"Ending_AfterEpisode": {"T_Epilogue": 0}},
    "Layout/Hub.arc.zst": {"Hub_InfoDetail_Theater": {"T_Txt": 0}},
}
LEFT, RIGHT = 1, 2                  # the two low bits of a text pane's position; the next two are top, middle or bottom
LINE_LEFT, LINE_RIGHT = 1, 3        # the alignment of the lines among themselves; 0 follows the position
MAX_ARCHIVE = 256 << 20
_PANES = {b"pan1", b"txt1", b"pic1", b"wnd1", b"prt1", b"bnd1", b"scr1", b"ali1", b"cpt1"}


def layouts(raw):
    """{layout name: start in the archive} of the BFLYT files in a SARC archive."""
    if raw[:4] != b"SARC" or raw[6:8] != b"\xff\xfe":
        raise LocalizationError("Expected a little-endian layout archive.")
    table, data = struct.unpack_from("<H", raw, 4)[0], struct.unpack_from("<I", raw, 12)[0]
    if raw[table:table + 4] != b"SFAT":
        raise LocalizationError("Unexpected layout archive table.")
    count = struct.unpack_from("<H", raw, table + 6)[0]
    names, found = table + 12 + 16 * count + 8, {}
    for i in range(count):
        _, attribute, start, end = struct.unpack_from("<IIII", raw, table + 12 + 16 * i)
        place = names + (attribute & 0xFFFFFF) * 4
        name = bytes(raw[place:raw.index(b"\0", place, place + 512)]).decode("utf-8")
        if not start <= end <= len(raw) - data:
            raise LocalizationError("The layout archive is cut off.")
        if name.endswith(".bflyt") and end - start >= 20:
            found[name.rsplit("/", 1)[-1][:-6]] = data + start
    return found


def text_panes(raw, start):
    """{pane name: position of its section} of the text panes in one layout."""
    if raw[start:start + 4] != b"FLYT":
        raise LocalizationError("Unexpected layout header.")
    position, found = start + struct.unpack_from("<H", raw, start + 6)[0], {}
    for _ in range(struct.unpack_from("<H", raw, start + 16)[0]):
        kind, size = bytes(raw[position:position + 4]), struct.unpack_from("<I", raw, position + 4)[0]
        if size < 8 or position + size > len(raw):
            raise LocalizationError("Invalid layout section.")
        if kind == b"txt1" and size >= 96:
            found[bytes(raw[position + 12:position + 36]).split(b"\0")[0].decode("utf-8")] = position
        position += size
    return found


def align(raw, wanted):
    """The archive with the wanted paragraphs starting at the right, and how many were changed."""
    result, changed, present = bytearray(raw), 0, layouts(raw)
    for layout, names in wanted.items():
        panes = text_panes(raw, present[layout]) if layout in present else {}
        for name, shift in names.items():
            place = panes.get(name)
            if place is not None and result[place + 92] & 3 == LEFT:
                result[place + 92] = result[place + 92] & ~3 | RIGHT
                if result[place + 93] == LINE_LEFT:
                    result[place + 93] = LINE_RIGHT
                if shift:
                    struct.pack_into("<f", result, place + 44, struct.unpack_from("<f", result, place + 44)[0] + shift)
                changed += 1
    return bytes(result), changed


def align_archive(packed, path):
    """The same for a compressed archive, given its path in the RomFS."""
    import zstandard

    result, changed = align(unpack(packed, MAX_ARCHIVE), PARAGRAPHS[path])
    return zstandard.ZstdCompressor(level=3).compress(result), changed


def patch_layouts(romfs, destination):
    source, target = Path(romfs), Path(destination)
    _separate(source, target)
    for path, wanted in PARAGRAPHS.items():
        packed, changed = align_archive(_ordinary(source / path).read_bytes(), path)
        if changed != sum(map(len, wanted.values())):
            raise LocalizationError(f"Unexpected paragraphs in {path}.")
        (target / path).parent.mkdir(parents=True, exist_ok=True)
        with (target / path).open("xb") as stream:
            stream.write(packed)
