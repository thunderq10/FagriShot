import contextlib
import io
import json
from pathlib import Path
import struct
import tempfile
import unittest

import test_localization as fixtures
from fagrishot import localization_layout as layout, mods
from fagrishot.arabic_mods import add_title, combinable, merge_messages, pictures
from fagrishot.localization import LocalizationError, MessageTable, unpack


def table(**messages):
    return fixtures.resource([(label, text.encode() + b"\0") for label, text in messages.items()])


def texts(raw):
    found = MessageTable(raw)
    return {label: found.entry(label).parts[0] for label in found.labels}


def pane(name, position, line=0, kind=b"txt1"):
    body = bytearray(108)
    body[4:4 + len(name)] = name.encode()
    body[84], body[85] = position, line
    return kind + struct.pack("<I", len(body) + 8) + bytes(body)


def archive(layouts):
    """A SARC archive with one BFLYT file per layout, each a list of panes."""
    files = []
    for name, panes in layouts.items():
        body = b"".join(panes)
        files.append((f"blyt/{name}.bflyt".encode(), b"FLYT\xff\xfe" + struct.pack("<HIIHH", 20, 0, 20 + len(body), len(panes), 0) + body))
    names, nodes, data = b"", b"", b""
    for name, raw in files:
        nodes += struct.pack("<IIII", 0, 0x01000000 | len(names) // 4, len(data), len(data) + len(raw))
        names += name + bytes(4 - len(name) % 4)
        data += raw
    head = b"SFAT" + struct.pack("<HHI", 12, len(files), 0x65) + nodes + b"SFNT" + struct.pack("<HH", 8, 0) + names
    return b"SARC" + struct.pack("<HHIII", 20, 0xFEFF, 20 + len(head) + len(data), 20 + len(head), 0) + head + data


TITLE = "Title_TitleLogo_USen^q"


def menu(images, kind=1):
    """An archive of menu pictures, {name: pixels}. kind stands for their size and format."""
    heads = 48 + 8 * len(images)
    places = heads + 128 * len(images)
    names = places + 8 * len(images)
    words = [struct.pack("<H", len(name)) + name.encode() + b"\0" for name in images]
    pixels = names + sum(map(len, words))
    table, headers, starts, data = b"", b"", b"", b""
    for i, image in enumerate(images.values()):
        table += struct.pack("<Q", heads + 128 * i)
        headers += b"BRTI" + bytes(12) + struct.pack("<I60xI12x", kind, len(image))
        headers += struct.pack("<QQQ8x", names + sum(map(len, words[:i])), 0, places + 8 * i)
        starts += struct.pack("<Q", pixels + len(data))
        data += image
    size = pixels + len(data)
    bntx = b"BNTX" + bytes(24) + struct.pack("<I4sIQ", size, b"Ounc", len(images), 48) + table + headers + starts + b"".join(words) + data
    head = b"SFAT" + struct.pack("<HHIIIII", 12, 1, 0x65, 0xC3525D09, 1 << 24, 0, size) + b"SFNT\x08\0\0\0timg/__Combined.bntx\0\0\0\0"
    return b"SARC" + struct.pack("<HHIII", 20, 0xFEFF, 20 + len(head) + size, 20 + len(head), 0) + head + bntx


class PictureTests(unittest.TestCase):
    arabic = menu({"Icon^q": b"icon", TITLE: b"ARABIC", "Frame^q": b"frame"})

    def test_a_mod_keeps_its_pictures_and_gets_the_arabic_title(self):
        # The mod changes an icon and the title, brings a larger frame and a new picture, and has them in another order.
        modded = {"New^q": b"new", TITLE: b"OF MOD", "Frame^q": b"larger frame", "Icon^q": b"ICON"}
        self.assertEqual(add_title(menu(modded), self.arabic), menu({**modded, TITLE: b"ARABIC"}))
        self.assertEqual(add_title(menu({"Icon^q": b"icon", TITLE: b"TITLE.", "Frame^q": b"frame"}), self.arabic), self.arabic)
        self.assertEqual([name.decode() for name in pictures(menu(modded))], list(modded))

    def broken(self):
        good = {"Icon^q": b"icon", TITLE: b"TITLE.", "Frame^q": b"frame"}
        raw = menu(good)
        at = raw.index(b"BRTI")
        def with_value(place, form, value):
            changed = bytearray(raw)
            struct.pack_into(form, changed, place, value)
            return bytes(changed)
        return {"another size": menu({**good, TITLE: b"LONG TITLE"}), "another format": menu(good, 2), "a picture less": menu({TITLE: b"TITLE."}),
                "no title": menu({"Icon^q": b"icon", "Frame^q": b"frame"}), "cut off": raw[:-3], "nothing": b"", "something else": bytes(500),
                "another file": raw.replace(struct.pack("<I", 0xC3525D09), b"else"), "no picture": raw.replace(b"BRTI", b"else", 1),
                "too many": with_value(raw.index(b"Ounc") + 4, "<I", 1 << 31), "the same twice": with_value(raw.index(b"Ounc") + 24, "<Q", 72),
                "pixels outside": with_value(at + 80, "<I", 1 << 30), "a place far away": with_value(at + 112, "<Q", (1 << 64) - 1)}

    def test_archives_that_do_not_fit_are_refused(self):
        for what, raw in self.broken().items():
            with self.subTest(what), self.assertRaises((LocalizationError, struct.error, OverflowError, KeyError)):
                add_title(raw, self.arabic)


class LayoutTests(unittest.TestCase):
    raw = archive({"Common_Talk": [pane("RootPane", 5, kind=b"pan1"), pane("T_Message", 5), pane("T_Message_3", 9, 1), pane("T_Name", 5)],
                   "Common_InfoTxt": [pane("T_Txt", 4)], "Other": [pane("T_Message", 5)]})

    def test_only_the_wanted_paragraphs_move_to_the_right(self):
        result, changed = layout.align(self.raw, {"Common_Talk": {"T_Message": 0, "T_Message_3": -36}, "Common_InfoTxt": {"T_Txt": 5}, "Missing": {"T_Txt": 0}})
        self.assertEqual((changed, len(result)), (2, len(self.raw)))
        places = layout.layouts(result)
        found = {(name, p): (result[at + 92], result[at + 93]) for name, start in places.items() for p, at in layout.text_panes(result, start).items()}
        # Left becomes right, top or bottom stays. A centred field is not touched.
        self.assertEqual(found, {("Common_Talk", "T_Message"): (6, 0), ("Common_Talk", "T_Message_3"): (10, 3), ("Common_Talk", "T_Name"): (5, 0),
                                 ("Common_InfoTxt", "T_Txt"): (4, 0), ("Other", "T_Message"): (5, 0)})
        moved = {name: struct.unpack_from("<f", result, at + 44)[0] for name, at in layout.text_panes(result, places["Common_Talk"]).items()}
        self.assertEqual(moved, {"T_Message": 0, "T_Message_3": -36, "T_Name": 0})
        self.assertEqual(sum(a != b for a, b in zip(result, self.raw)), 3 + 2)
        self.assertEqual(layout.align(result, {"Common_Talk": {"T_Message": -36}}), (result, 0))

    def test_damaged_archives_are_refused(self):
        broken = bytearray(self.raw)
        struct.pack_into("<I", broken, layout.layouts(self.raw)["Common_Talk"] + 24, 1 << 30)
        for raw in (b"SARC", b"PK\3\4" + bytes(40), bytes(broken)):
            with self.subTest(raw[:4]), self.assertRaises((LocalizationError, struct.error, IndexError)):
                layout.align(raw, {"Common_Talk": {"T_Message": 0}})


class MergeTests(unittest.TestCase):
    game = table(sword="Sword", bow="Bow", old="Gone")
    arabic = table(sword="سيف", bow="قوس", old="قديم")

    def test_the_mod_keeps_what_it_changes_and_everything_else_is_arabic(self):
        modded = table(witch="Witch", sword="Sword", bow="Longbow")
        self.assertEqual(texts(merge_messages(self.game, self.arabic, modded)), {"witch": "Witch", "sword": "سيف", "bow": "Longbow"})
        self.assertEqual(merge_messages(self.game, self.arabic, table(new="New")), table(new="New"))

    def test_which_files_can_be_combined(self):
        for path, expected in (("Msg/USen/Job.msbt.zst", True), ("msg/usen/job.msbt.zst", True), ("Layout/Common.arc.zst", True), ("Font/a.bffnt.zst", False),
                               ("Layout/Textures/Common.arc.zst", True), ("Layout/Textures/Title.arc.zst", False),
                               ("Layout/Title.arc.zst", False), ("Msg/EUen/Job.msbt.zst", False), ("Msg/USen/../x.msbt.zst", False)):
            with self.subTest(path):
                self.assertEqual(combinable(path), expected)


class PlayTests(unittest.TestCase):
    def setUp(self):
        try:
            import zstandard
        except ImportError:
            self.skipTest("Private resource I/O requires the player's zstandard wheel.")
        self.pack = zstandard.ZstdCompressor().compress
        self.unpack = lambda path: zstandard.ZstdDecompressor().decompress(path.read_bytes(), max_output_size=1 << 20)
        area = tempfile.TemporaryDirectory()
        self.addCleanup(area.cleanup)
        self.root = Path(area.name).resolve()
        self.dirs = {k: self.root / k for k in ("settings", "mods", "caches", "build")}
        for path in self.dirs.values():
            path.mkdir()
        self.romfs, self.text = self.root / "game", self.root / "text"
        self.put(self.romfs, "Msg/USen/Job.msbt.zst", MergeTests.game)
        self.put(self.text / "Arabic/romfs", "Msg/USen/Job.msbt.zst", MergeTests.arabic)
        self.put(self.text / "Arabic/romfs", "Layout/Common.arc.zst", LayoutTests.raw)
        self.put(self.text / "Arabic/romfs", "Font/a.bffnt.zst", b"Arabic font")

    def put(self, folder, name, raw):
        (folder / name).parent.mkdir(parents=True, exist_ok=True)
        (folder / name).write_bytes(self.pack(raw))

    def play(self):
        with contextlib.redirect_stdout(io.StringIO()) as told:
            layers, _ = mods.compose(self.dirs, self.dirs["build"], self.text, self.romfs)
        used = {}
        for folder in sorted(layers.iterdir()):
            for path in sorted((folder / "romfs").rglob("*.zst")) if "Arabic" in folder.name else ():
                used[path.relative_to(folder / "romfs").as_posix().lower()] = self.unpack(path)
        return [p.name for p in sorted(layers.iterdir())], used, told.getvalue()

    def test_play_combines_the_last_mod_with_the_arabic_text(self):
        self.put(self.dirs["mods"] / "A/romfs", "Msg/USen/Job.msbt.zst", table(sword="Blade"))
        self.put(self.dirs["mods"] / "B/romfs", "msg/usen/job.msbt.zst", table(witch="Witch", sword="Sword"))
        self.put(self.dirs["mods"] / "B/romfs", "Layout/Common.arc.zst", archive({"Common_Talk": [pane("T_Message", 5)], "New": [pane("T_Txt", 5)]}))
        self.put(self.dirs["mods"] / "B/romfs", "Font/a.bffnt.zst", b"font of the mod")
        for _ in range(2):
            names, used, told = self.play()
            self.assertEqual(names, ["001-A", "002-B", "003-Arabic", "004-Arabic with mods"])
            self.assertEqual(texts(used["msg/usen/job.msbt.zst"]), {"witch": "Witch", "sword": "سيف"})
            self.assertEqual(used["font/a.bffnt.zst"], b"Arabic font")
            places = layout.layouts(used["layout/common.arc.zst"])
            self.assertEqual(sorted(places), ["Common_Talk", "New"])
            self.assertEqual(used["layout/common.arc.zst"][layout.text_panes(used["layout/common.arc.zst"], places["Common_Talk"])["T_Message"] + 92], 6)
            self.assertEqual(told, "")
        shown = mods.overview(self.dirs, self.romfs, ["Msg/USen/Job.msbt.zst", "Layout/Common.arc.zst", "Font/a.bffnt.zst"])["mods"]
        self.assertEqual([(m["id"], m["combined"], m["arabic_files"], m["replaced"]) for m in shown],
                         [("A", 0, 0, [{"name": "B", "files": 1}]), ("B", 2, 1, [])])

    def test_a_file_that_cannot_be_combined_leaves_the_arabic_one(self):
        (self.dirs["mods"] / "A/romfs/Msg/USen").mkdir(parents=True)
        # The last one says that it holds 2 ** 60 bytes.
        for damaged in (b"not packed", self.pack(b"not a table"), self.pack(MergeTests.game[:-40]), b"\x28\xb5\x2f\xfd\xe0" + struct.pack("<Q", 1 << 60) + bytes(9)):
            (self.dirs["mods"] / "A/romfs/Msg/USen/Job.msbt.zst").write_bytes(damaged)
            names, used, told = self.play()
            self.assertEqual(names, ["001-A", "002-Arabic"])
            self.assertEqual(texts(MergeTests.arabic), texts(self.unpack(self.text / "Arabic/romfs/Msg/USen/Job.msbt.zst")))
            self.assertIn("Could not combine msg/usen/job.msbt.zst", told)

    def test_menu_pictures_of_a_mod_stay_when_the_title_is_arabic(self):
        path = "Layout/Textures/Common.arc.zst"
        self.put(self.text / "Arabic/romfs", path, PictureTests.arabic)
        modded = {"Icon^q": b"ICON", TITLE: b"OF MOD", "Frame^q": b"frame"}
        self.put(self.dirs["mods"] / "A/romfs", path.lower(), menu(modded))
        names, used, told = self.play()
        self.assertEqual((names, told), (["001-A", "002-Arabic", "003-Arabic with mods"], ""))
        self.assertEqual(used[path.lower()], menu({**modded, TITLE: b"ARABIC"}))
        shown = mods.overview(self.dirs, self.romfs, [path])["mods"][0]
        self.assertEqual((shown["combined"], shown["arabic_title"], shown["arabic_files"]), (0, True, 0))
        for what, raw in PictureTests().broken().items():
            self.put(self.dirs["mods"] / "A/romfs", path.lower(), raw)
            names, used, told = self.play()
            with self.subTest(what):
                self.assertEqual((names, used[path.lower()]), (["001-A", "002-Arabic"], PictureTests.arabic))
                self.assertIn("Could not combine layout/textures/common.arc.zst", told)

    def test_a_damaged_layout_does_not_stop_play(self):
        for damaged in (LayoutTests.raw[:-60], LayoutTests.raw[:60], b"SARC"):
            self.put(self.dirs["mods"] / "A/romfs", "Layout/Common.arc.zst", damaged)
            names, _, told = self.play()
            self.assertEqual(names, ["001-A", "002-Arabic"])
            self.assertIn("Could not combine layout/common.arc.zst", told)

    def test_the_size_limit_counts_what_a_frame_says_about_itself(self):
        packed = self.pack(bytes(5000))
        self.assertEqual(unpack(packed, 5000), bytes(5000))
        with self.assertRaisesRegex(LocalizationError, "size limit"):
            unpack(packed, 4999)

    def test_nothing_is_left_from_the_last_start(self):
        self.put(self.dirs["mods"] / "A/romfs", "Msg/USen/Job.msbt.zst", table(sword="Blade"))
        self.assertEqual(self.play()[0], ["001-A", "002-Arabic", "003-Arabic with mods"])
        mods.request(self.dirs, self.dirs["build"], json.dumps({"action": "switch", "id": "A", "on": False}))
        self.put(self.dirs["mods"] / "B/romfs", "UI/x.bin.zst", b"x")
        self.assertEqual(self.play()[0], ["001-B", "002-Arabic"])


if __name__ == "__main__":
    unittest.main()
