from contextlib import contextmanager
import errno
import json
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading
import unicodedata
import unittest
from unittest.mock import patch

from fagrishot import arabic
from fagrishot import __main__ as cli
from fagrishot.localization_layout import PARAGRAPHS
from fagrishot.arabic_font import FONT_NAMES


class OpeningCoverageTests(unittest.TestCase):
    def test_first_dialogue_is_covered_in_each_presentation(self):
        root = Path(__file__).resolve().parents[1]
        catalogs, _ = arabic.assets(root)
        data = arabic.catalog_data(catalogs)
        # The same opening moves between a dialogue box, a world map and a movie.
        expected = {
            "0_ISM_c01.msbt.zst": ["MID_EV00_000_m01_001", "MID_EV00_001_m01_026"],
            "LG_0_XXX_cAssist.msbt.zst": ["MID_LGV_0XXX_c01_GM00_003_m01_001",
                                          "MID_LGV_0XXX_c01_GM00_003_m01_002"],
            "MV00_05.msbt.zst": ["MID_MV00_05_m001", "MID_MV00_05_m002", "MID_MV00_05_m003"],
        }
        for filename, labels in expected.items():
            for label in labels:
                with self.subTest(file=filename, label=label):
                    entry = data[filename][label]
                    self.assertRegex("".join(entry["parts"]), r"[\u0621-\u064a]")
                    self.assertRegex(entry["source_sha256"], r"^[0-9a-f]{64}$")


class PhotographedScreenTests(unittest.TestCase):
    """The title footer and the Threat Range tutorial, as stored in the reviewed catalog."""

    @classmethod
    def setUpClass(cls):
        root = Path(__file__).resolve().parents[1]
        cls.data = arabic.catalog_data(arabic.assets(root)[0])

    def test_no_reviewed_entry_has_a_doubled_ta_marbuta(self):
        # A repeated mechanical edit once turned «جندية» into «جنديةة». No Arabic word doubles this letter.
        for table, entries in self.data.items():
            for label, record in entries.items():
                written = record["parts"] + [s for pair in record.get("choices", {}).values() for s in pair]
                self.assertFalse(any("ةة" in text for text in written), (table, label))

    def test_title_footer_keeps_the_notice_and_translates_the_version_label(self):
        system = self.data["System.msbt.zst"]
        notice = system["MID_Title_Previlefe"]
        self.assertEqual(notice["parts"][0][0], "©")
        self.assertNotIn("flow", notice)
        self.assertIsNone(arabic.ARABIC_SCRIPT.search(notice["parts"][0]))
        changes, _, _ = arabic.translate({"System.msbt.zst": {"MID_Title_Previlefe": notice}}, lambda text: text[::-1])
        self.assertEqual(changes["System.msbt.zst"]["MID_Title_Previlefe"]["parts"], notice["parts"])
        version = system["MID_Title_Version"]
        self.assertEqual(version.get("flow"), "auto")
        self.assertRegex(version["parts"][0], r"^[ء-ي]+ $")
        self.assertIn("__Number.bffnt.zst", FONT_NAMES)

    def test_every_battle_title_fits_the_title_font(self):
        # The large font of the title has these signs, and the Arabic ones from us. For any other it draws a block.
        signs = set(" !'(),-./0123456789:?ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz")
        titles = self.data["BattleTitle.msbt.zst"]
        self.assertGreaterEqual(len(titles), 100)
        for label, record in titles.items():
            missing = {c for c in "".join(record["parts"]) if c not in signs and not arabic.ARABIC_SCRIPT.match(c)}
            self.assertEqual(missing, set(), label)

    def test_threat_range_pages_keep_both_highlights_and_one_enemy_apart_from_all(self):
        tutorial = self.data["Tutorial.msbt.zst"]
        one = tutorial["MID_TUT_Bmap_HazardRange_m01_002"]
        every = tutorial["MID_TUT_Bmap_HazardRange_m01_003"]
        self.assertEqual((len(one["parts"]), one.get("flow")), (5, "auto"))
        always, press = one["parts"][1], one["parts"][3]
        self.assertTrue(always.strip() and press.strip())
        self.assertTrue(press.startswith("اضغط") and press.endswith(" "), "The icon follows its verb.")
        self.assertEqual("".join(one["parts"]).count("\n"), 1)
        self.assertIn("\n(", one["parts"][4], "The second press is a sentence of its own.")
        self.assertIn("هذا العدو", one["parts"][0])
        self.assertIn("قوات العدو", every["parts"][3])
        for label in ("MID_TUT_Bmap_HazardRange_t", "MID_TUT_Bmap_HazardRange_m01_001",
                      "MID_TUT_Bmap_HazardRange_m01_002", "MID_TUT_Bmap_HazardRange_m01_003"):
            text = "".join(tutorial[label]["parts"])
            self.assertIn("نطاق", text)
            self.assertFalse(any(unicodedata.category(c) == "Mn" for c in text), "The bitmap font has no marks.")
            self.assertLessEqual(max(map(len, text.split("\n"))), 56)


class ArabicPreviewTests(unittest.TestCase):
    def setUp(self):
        self.area = tempfile.TemporaryDirectory()
        self.addCleanup(self.area.cleanup)
        self.root = Path(self.area.name)
        self.settings = self.root / "profile"
        self.catalogs = self.root / "fagrishot/arabic_data"
        self.catalogs.mkdir(parents=True)
        (self.root / "fonts").mkdir()
        (self.root / "fonts/DejaVuSans.ttf").write_bytes(b"font fixture")
        for name in ("arabic.py", "arabic_campaign.py", "arabic_font.py", "localization.py", "localization_flow.py",
                     "localization_art.py", "localization_layout.py", "localization_logo.py"):
            (self.root / "fagrishot" / name).touch()
        self.entry = {"source_sha256": "1"*64, "parts": ["اختبار"]}
        (self.catalogs / "first.json").write_text(json.dumps({"System.msbt.zst": {"one": self.entry}}))
        (self.catalogs / "second.json").write_text(json.dumps({"System.msbt.zst": {"two": self.entry}}))

    def add_campaign(self):
        import zstandard
        from fagrishot.arabic_campaign import ELIGIBLE_LABELS, SOURCE_LABELS

        folder, name = self.catalogs / "campaign", "System.msbt.zst"
        folder.mkdir()
        older = {**self.entry, "parts": ["نص آلي"]}
        compressed = zstandard.ZstdCompressor().compress(json.dumps({"one": older, "three": older}).encode())
        (folder / (name + ".json.zst")).write_bytes(compressed)
        (folder / "manifest.json").write_text(json.dumps({
            "schema": 1, "source_update": 131072, "source_labels": SOURCE_LABELS, "eligible_labels": ELIGIBLE_LABELS,
            "files": {name: {"entries": 2, "sha256": hashlib.sha256(compressed).hexdigest()}}}))
        return folder

    def list_files(self):
        """Turn the installation into a player package, which has a list of its files."""
        files = {p.relative_to(self.root).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
                 for folder in ("fagrishot", "fonts") for p in (self.root / folder).rglob("*") if p.is_file()}
        (self.root / "player-package.json").write_text(json.dumps({"files": files}))

    @contextmanager
    def small_files(self, **replaced):
        """Every step of a generation writes small files instead of the game's. replaced: other steps for a test."""
        def messages(source, output, tables, *, prepare_entries, include_unchanged):
            [(name, rows, hashes)] = list(tables)
            self.assertEqual(set(prepare_entries(name, None, rows)), {"one", "two"})
            self.assertEqual(hashes["one"], "1"*64)
            folder = output / "Msg/USen"
            folder.mkdir(parents=True)
            (folder / "System.msbt.zst").write_bytes(b"synthetic message")
            return 1
        def fonts(source, output, characters, face):
            self.assertEqual(characters, set("اختبار"))
            folder = output / "Font"
            folder.mkdir()
            for name in FONT_NAMES:
                (folder / name).write_bytes(b"synthetic font")
        def artwork(source, output, face):
            target = output / "Layout/Textures/Tutorial/USen/TUT_Hub_AutoSave_001.bntx.zst"
            target.parent.mkdir(parents=True)
            target.write_bytes(b"synthetic autosave graphic")
        def layouts(source, output):
            for path in PARAGRAPHS:
                (output / path).parent.mkdir(parents=True, exist_ok=True)
                (output / path).write_bytes(b"synthetic layout")
        steps = {"messages": messages, "fonts": fonts, "layouts": layouts, **replaced}
        with (patch.object(arabic, "write_override_tables", side_effect=steps["messages"]) as generate,
              patch("fagrishot.localization_layout.patch_layouts", side_effect=steps["layouts"]),
              patch("fagrishot.arabic_font.visual_text", side_effect=lambda s: s),
              patch("fagrishot.arabic_font.patch_fonts", side_effect=steps["fonts"]),
              patch("fagrishot.localization_art.patch_tutorials", side_effect=artwork)):
            yield generate

    def test_shared_catalog_and_corrupt_preference_recovery(self):
        self.settings.mkdir()
        (self.settings / "arabic.json").write_text("{")
        state = arabic.status(self.settings, self.root)
        self.assertTrue(state["available"])
        self.assertFalse(state["enabled"])
        self.assertEqual((state["covered"], state["reviewed"], state["machine_draft"]), (2, 2, 0))
        self.assertTrue(arabic.set_enabled(self.settings, self.root, True)["enabled"])
        self.assertFalse(arabic.set_enabled(self.settings, self.root, False)["enabled"])
        (self.catalogs / "duplicate.json").write_text(json.dumps({"System.msbt.zst": {"one": self.entry}}))
        with self.assertRaisesRegex(ValueError, "duplicate"):
            arabic.status(self.settings, self.root)

    def test_immutable_overlay_reuse_and_recovery_when_file_changes(self):
        romfs, private = self.root / "input", self.root / "private"
        with self.small_files() as generate:
            first = arabic.prepare(romfs, private, "verified", self.root)
            self.assertEqual(first, arabic.prepare(romfs, private, "verified", self.root))
            self.assertEqual(generate.call_count, 1)
            (first / "Arabic/romfs/Font" / FONT_NAMES[0]).write_bytes(b"damaged")
            second = arabic.prepare(romfs, private, "verified", self.root)
            self.assertNotEqual(first, second)
            self.assertEqual(generate.call_count, 2)
            self.assertFalse(first.exists())

    def test_what_is_of_no_use_makes_room_before_a_new_text_is_prepared(self):
        cache = self.root / "private/arabic"
        for name in ("overlay-older", ".building-interrupted"):
            (cache / name / "mods").mkdir(parents=True)
        (cache / "older.json").write_text("{}")
        def full(source, output, characters, face):
            self.assertEqual([p.name[:10] for p in cache.iterdir()], [".building-"], "Only the new folder is there.")
            raise OSError(errno.ENOSPC, "No space left on device")
        with self.small_files(fonts=full), self.assertRaisesRegex(OSError, "No space left"):
            arabic.prepare(self.root / "input", self.root / "private", "verified", self.root)
        self.assertEqual(list(cache.iterdir()), [])

    @unittest.skipUnless(os.name == "nt", "Only Windows refuses to rename a folder with an open file.")
    def test_a_virus_scanner_only_delays_a_new_text(self):
        def layouts(source, output):
            for path in PARAGRAPHS:
                (output / path).parent.mkdir(parents=True, exist_ok=True)
                (output / path).write_bytes(b"synthetic layout")
            scanned = (output / path).open("rb")
            threading.Timer(0.3, scanned.close).start()
        with self.small_files(layouts=layouts):
            text = arabic.prepare(self.root / "input", self.root / "private", "verified", self.root)
        self.assertTrue((text / "Arabic/romfs/Msg/USen/System.msbt.zst").is_file())

    @unittest.skipUnless(os.name == "nt", "Windows rights")
    def test_a_new_text_has_the_rights_of_its_place(self):
        # Everyone (S-1-1-0, WD in the saved list) may read this place. A folder of tempfile would not inherit that.
        private, saved = self.root / "private", self.root / "rights.txt"
        private.mkdir()
        subprocess.run(["icacls", private, "/grant", "*S-1-1-0:(OI)(CI)(RX)"], check=True, capture_output=True)
        with self.small_files():
            text = arabic.prepare(self.root / "input", private, "verified", self.root)
        subprocess.run(["icacls", text, "/save", saved], check=True, capture_output=True)
        self.assertIn(";;;WD)", saved.read_text("utf-16-le"))

    def test_a_damaged_package_gives_one_message_and_leaves_the_switch_free(self):
        import zstandard

        recipe = self.root / "fagrishot/arabic_art/tutorials.json.zst"
        recipe.parent.mkdir()
        recipe.write_bytes(zstandard.ZstdCompressor().compress(b"{}"))
        self.add_campaign()
        self.list_files()
        self.assertTrue(arabic.status(self.settings, self.root)["available"])
        table = "fagrishot/arabic_data/campaign/System.msbt.zst.json.zst"
        cut = lambda path: path.write_bytes(path.read_bytes()[:6])
        damage = {"a catalog is gone": lambda root: (root / "fagrishot/arabic_data/second.json").unlink(),
                  "a catalog is cut off": lambda root: cut(root / "fagrishot/arabic_data/second.json"),
                  "the campaign is gone": lambda root: shutil.rmtree(root / "fagrishot/arabic_data/campaign"),
                  "a table is gone": lambda root: (root / table).unlink(),
                  "a table is cut off": lambda root: cut(root / table),
                  "the pictures are cut off": lambda root: cut(root / "fagrishot/arabic_art/tutorials.json.zst"),
                  "the font is gone": lambda root: (root / "fonts/DejaVuSans.ttf").unlink(),
                  "the list is cut off": lambda root: cut(root / "player-package.json")}
        for number, (what, spoil) in enumerate(damage.items()):
            with self.subTest(what):
                root, settings = self.root / f"player{number}", self.root / f"profile{number}"
                for name in ("fagrishot", "fonts"):
                    shutil.copytree(self.root / name, root / name)
                shutil.copy(self.root / "player-package.json", root)
                arabic.set_enabled(settings, root, True)
                spoil(root)
                state = arabic.status(settings, root)
                self.assertEqual((state["enabled"], state["available"]), (True, False))
                message = r"^The file [\w.-]+ is missing or damaged\. Extract the complete FagriShot ZIP again\.$"
                self.assertRegex(state["message"], message)
                with self.assertRaisesRegex(ValueError, message):
                    arabic.prepare(self.root / "input", self.root / "private", "verified", root)
                with self.assertRaisesRegex(ValueError, message):
                    arabic.set_enabled(settings, root, True)
                self.assertIsInstance(arabic.overlay_files(root), set, "The Mods page opens.")
                self.assertFalse(arabic.set_enabled(settings, root, False)["enabled"])
                self.assertFalse(arabic.enabled(settings))

    def test_a_package_ignores_what_an_older_version_left(self):
        campaign = self.add_campaign()
        self.list_files()
        state, files = arabic.status(self.settings, self.root), arabic.overlay_files(self.root)
        self.assertEqual((state["available"], state["covered"]), (True, 3))
        shutil.copy(self.catalogs / "first.json", self.catalogs / "earlier-name.json")
        (campaign / "Older.msbt.zst.json.zst").write_bytes(b"a table of an older version")
        self.assertEqual((arabic.status(self.settings, self.root), arabic.overlay_files(self.root)), (state, files))
        # In a source checkout nothing says which of them belongs there.
        (self.root / "player-package.json").unlink()
        with self.assertRaisesRegex(ValueError, "duplicate"):
            arabic.status(self.settings, self.root)
        (self.catalogs / "earlier-name.json").unlink()
        with self.assertRaisesRegex(ValueError, "differ from the manifest"):
            arabic.status(self.settings, self.root)

    def test_a_package_without_a_campaign_ignores_an_older_one(self):
        self.list_files()
        self.add_campaign()
        self.assertEqual(arabic.status(self.settings, self.root)["covered"], 2)

    def test_offline_draft_integrity_and_reviewed_precedence(self):
        from fagrishot.arabic_campaign import Campaign

        pkg, name = self.add_campaign(), "System.msbt.zst"
        file = pkg / (name + ".json.zst")
        compressed = file.read_bytes()
        state = arabic.status(self.settings, self.root)
        self.assertEqual((state["covered"], state["reviewed"], state["machine_draft"]), (3, 2, 1))
        campaign = Campaign(pkg)
        self.assertEqual(campaign.merged(name, {"one": self.entry})["one"], self.entry)
        with self.assertRaisesRegex(ValueError, "sources disagree"):
            campaign.merged(name, {"one": {**self.entry, "source_sha256": "2"*64}})
        file.write_bytes(compressed + b"damaged")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            campaign.entries(name)

    def test_source_widths_precede_shaping_and_preserve_paragraphs(self):
        def wrap(text, original):
            return arabic.wrap_draft(text, original, {"?": 1, "و": 2}, lambda value: value)
        self.assertEqual(wrap("  اا وو اا\n\nج د  ", "aaaaa\nbbb\n\nx y"), "  اا\nوو\nاا\n\nج د  ")
        self.assertEqual(wrap("اسم اللاعب", "Name"), "اسم اللاعب")
        self.assertEqual(wrap("كلمةطويلةجدا", "aa\nbbb"), "كلمةطويلةجدا")
        with self.assertRaisesRegex(ValueError, "paragraph breaks"):
            wrap("الجملة الأولى ثم الثانية", "One\n\nTwo")

    def test_whole_line_budget_spans_emphasis_icon_and_closing_remark(self):
        # Same shape as a tutorial page: two highlighted spans, a button icon and a remark in brackets.
        color, reset = bytes.fromhex("0e0000030002000400"), bytes.fromhex("0e000003000200ff00")
        icon = "".encode()
        source = ("aaaa bbbb cccc\ndddd ", color, "eeee ffff", reset, " gg ", color, "hhhh ", icon, reset,
                  ".\n(iiii jjjj kkkk llll)")
        draft = ["اااا بببب جججج دددد ", "هههه وووو", " زز ", "حححح ", "(طططط يييي كككك لللل مممم)"]
        advances = {"?": 1, "0": 1, "": 3}
        same = lambda value: value
        original = [p for p in source if isinstance(p, str)]
        budget = max(arabic.line_widths(source, original, advances, same))
        self.assertEqual(budget, 27)
        # Each part fits the lines of its own source part. Side by side they leave the panel.
        apart = [arabic.wrap_draft(t, s, advances, same) for t, s in zip(draft, original)]
        self.assertGreater(max(arabic.line_widths(source, apart, advances, same)), budget * 3 // 2)
        wrapped = arabic.wrap_message(source, draft, advances, same)
        widths = arabic.line_widths(source, wrapped, advances, same)
        self.assertLessEqual(max(widths), budget)
        self.assertEqual(len(widths), 3)
        self.assertEqual("".join(wrapped).split(), "".join(draft).split())
        # A wider line that the same window is known to show removes a needless third line.
        roomy = arabic.wrap_message(source, draft, advances, same, floor=40)
        self.assertEqual(len(arabic.line_widths(source, roomy, advances, same)), 2)
        # The verb and its button icon stay on one line at every width that can hold them.
        for limit in range(8, 60):
            placed = arabic.wrap_message(source, draft, advances, same, floor=limit)
            self.assertEqual(placed[3], "حححح ", limit)

    def test_whole_line_wrap_keeps_structure(self):
        advances = {"?": 1, "0": 1}
        same = lambda value: value
        arg = bytes.fromhex("0e010000000000")
        self.assertEqual(arabic.wrap_message(("Name ", arg), ["اسم طويل جدا "], advances, same), ["اسم طويل جدا "])
        # An English line break has no say. A blank line is kept, and so is a row the translation starts itself.
        self.assertEqual(arabic.wrap_message(("aaaa bbbb\ncc\n\nddddd\nee",), ["اا بب جج\n\nدد هه وو"], advances, same),
                         ["اا بب جج\n\nدد هه\nوو"])
        self.assertEqual(arabic.wrap_message(("aaaa bbbb\ncc\n\nddddd\nee",), ["اا\nبب جج دد هه\n\nدد"], advances, same),
                         ["اا\nبب جج\nدد هه\n\nدد"])
        with self.assertRaisesRegex(ValueError, "paragraph breaks"):
            arabic.wrap_message(("One\n\nTwo",), ["واحد اثنان"], advances, same)
        with self.assertRaisesRegex(ValueError, "text parts"):
            arabic.wrap_message(("One\nTwo",), ["واحد", "اثنان"], advances, same)
        # A substituted value takes room beside the word it follows. A particle is not left at a line end.
        self.assertEqual(arabic.wrap_message(("aaaaaaaa\nbb ", arg), ["اااا بب جج "], advances, same), ["اااا بب\nجج "])
        self.assertEqual(arabic.wrap_message(("aaaaaaaaaa\nbbbbbbbbbb",), ["اااا ببب في جججج"], advances, same),
                         ["اااا ببب\nفي جججج"])
        self.assertEqual(arabic.wrap_message(("aaaaaaaaaa\nbbbbbbbbbb",), ["اااا ما من جججج"], advances, same),
                         ["اااا\nما من جججج"])
        # Nor is «ولا», nor the first word of a sentence or clause. It stays when nothing of that sentence or clause
        # follows it, or when the next line has no room for it.
        for limit, text, placed in ((10, "ااا ولا ججججج", "ااا\nولا ججججج"), (10, "ااا. بب ججججج", "ااا.\nبب ججججج"),
                                    (10, "ااا، بب ججججج", "ااا،\nبب ججججج"), (10, "ااا. بب، ججججج", "ااا.\nبب، ججججج"),
                                    (10, "ااا. بب. ججججج", "ااا. بب.\nججججج"), (10, "ااا، بب، ججججج", "ااا، بب،\nججججج"),
                                    (7, "ااا. بب ججججج", "ااا. بب\nججججج")):
            self.assertEqual(arabic.wrap_message(("a" * limit + "\nb",), [text], advances, same), [placed])

    def test_stutter_stays_with_its_word(self):
        advances = {"?": 1}
        same = lambda value: value
        text = "اااا بببب ح... حسنا جدا"
        for limit in range(9, 30):
            placed = arabic.wrap_message(("aaaa\nbbbb",), [text], advances, same, floor=limit)[0]
            self.assertNotIn("ح...\n", placed, limit)
            self.assertEqual(placed.split(), text.split())

    def test_short_highlighted_term_is_not_split_across_lines(self):
        color, reset = bytes.fromhex("0e0000030002000400"), bytes.fromhex("0e000003000200ff00")
        advances = {"?": 1, "0": 1}
        same = lambda value: value
        # Even lines would break between the two highlighted words. The name stays whole instead.
        source = ("aaaaaaaaaaaa ", color, "bbbb cccc", reset, "\ndddddddddddd.")
        wrapped = arabic.wrap_message(source, ["اااا بببب جججج ", "دددد هههه", " وووو زززز."], advances, same)
        self.assertEqual(wrapped[1], "دددد هههه")
        self.assertLessEqual(max(arabic.line_widths(source, wrapped, advances, same)), 21)
        # The comma after a name belongs to its last word and does not hide the name from this rule.
        comma = ("aaaaaaaaaaaa ", color, "bbbb cccc", reset, ",\ndddddddddddd.")
        with_comma = arabic.wrap_message(comma, ["اااا بببب جججج ", "دددد هههه", "، وووو زززز."], advances, same)
        self.assertEqual(with_comma[1], "دددد هههه")
        # A highlighted clause is ordinary text and wraps. So does a term wider than the line.
        long_span = ("aaaa bbbb\ncc ", color, "dd ee", reset, ".")
        clause = arabic.wrap_message(long_span, ["اا ", "بب جج دد هه وو زز", "."], advances, same)
        self.assertIn("\n", clause[1])
        self.assertLessEqual(max(arabic.line_widths(long_span, clause, advances, same)), 9)
        narrow = ("aaa\nbb ", color, "cc dd", reset, ".")
        self.assertIn("\n", "".join(arabic.wrap_message(narrow, ["اا ", "بببب جججج", "."], advances, same)))

    def test_latin_notice_signs_and_numbers_are_not_mirrored(self):
        marked = lambda text: "<" + text + ">"
        entry = lambda parts, **more: {"source_sha256": "1" * 64, "parts": parts, **more}
        changes, _, glyphs = arabic.translate({"System.msbt.zst": {
            "notice": entry(["©Maker / STUDIO NAME"]), "level": entry(["+1"]), "year": entry(["14--"]),
            "label": entry(["الإصدار "]), "heading": entry([": "], argument_order=[1, 0]),
            "pause": entry(["، "])}}, marked)
        rows = {label: row["parts"] for label, row in changes["System.msbt.zst"].items()}
        self.assertEqual(rows["notice"], ["©Maker / STUDIO NAME"])
        self.assertEqual((rows["level"], rows["year"]), (["+1"], ["14--"]))
        self.assertEqual((rows["label"], rows["heading"], rows["pause"]), (["<الإصدار >"], ["<: >"], ["<، >"]))
        self.assertIn("ص", glyphs)

    def test_only_the_text_in_use_is_kept(self):
        cache = self.root / "cache"
        for name in ("overlay-old", "overlay-new", ".building-stopped", "other"):
            (cache / name / "mods").mkdir(parents=True)
        for name in ("old", "new"):
            (cache / (name + ".json")).write_text("{}")
        arabic.remove_older(cache, "new", "overlay-new")
        self.assertEqual(sorted(p.name for p in cache.iterdir()), ["new.json", "other", "overlay-new"])

    def test_player_switch_changes_only_the_runtime_environment(self):
        dirs = {key: self.root / key for key in ("settings", "saves", "logs", "mods")}
        dirs["settings"].mkdir()
        ini = dirs["settings"] / "fefw.ini"
        ini.write_text("[system]\nlanguage = French\n")
        mods = self.root / "private/overlay"
        with (patch.object(cli, "ROOT", self.root), patch.object(cli, "PRIVATE", self.root / "private"),
              patch.object(arabic, "prepare", return_value=mods) as build,
              patch("fagrishot.saves.snapshot"), patch.object(cli.subprocess, "run") as game):
            for active in (True, False):
                arabic.set_enabled(dirs["settings"], self.root, active)
                cli.launch({"romfs": self.root / "input"}, self.root / "cache", dirs)
                env = game.call_args.kwargs["env"]
                self.assertEqual(env.get("NXRT_SYSTEM_LANGUAGE"), "AmericanEnglish" if active else None)
                self.assertEqual(env.get("NXRT_GFX_UI_LANGUAGE"), "ar" if active else None)
                self.assertEqual(env.get("NXRT_FS_MODS"), str(mods) if active else None)
                self.assertIn("language = French", ini.read_text())
            build.assert_called_once()
