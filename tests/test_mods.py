import contextlib
import errno
import io
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

from fagrishot import __main__ as cli, mod_files, mods
from fagrishot.storage import build_lock, write_json


class ModTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.dirs = {k: self.root / "player" / k for k in ("settings", "saves", "backups", "logs", "mods", "caches", "build")}
        for path in self.dirs.values():
            path.mkdir(parents=True)
        self.private = self.dirs["build"]
        # No test may reach the Recycle Bin of the person who runs it.
        self.bin = self.root / "bin"
        self.bin.mkdir()
        recycle = patch.object(mods, "recycle", side_effect=self.recycle)
        self.recycled = recycle.start()
        self.addCleanup(recycle.stop)
        self.romfs = self.write(self.root / "game/romfs", {"UI/title.bin": b"game", "Msg/USen/System.msbt.zst": b"text",
                                                          "Sound/theme.bin": b"music"})

    def write(self, folder, files):
        for name, data in files.items():
            path = folder / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        return folder

    def recycle(self, path):
        if mod_files.is_link(path):
            os.unlink(path)
        else:
            path.rename(mods.free_name(self.bin, path.name))

    def add(self, source, *picks):
        offer = self.ask(action="inspect", source=str(source))["offer"]
        return self.ask(action="install", session=offer["session"], picks=list(picks) or [offer["offers"][0]["id"]])

    def mod(self, name, files=("UI/title.bin",), /, **about):
        folder = self.write(self.dirs["mods"] / name, {"romfs/" + f: name.encode() for f in files})
        if about:
            write_json(folder / "mod.json", about)
        return folder

    def archive(self, name, files, folder="files"):
        path = self.root / folder / name
        path.parent.mkdir(exist_ok=True)
        with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as out:
            for member, data in files.items():
                out.writestr(member, data)
        return path

    def ask(self, **request):
        return mods.request(self.dirs, self.private, json.dumps(request), self.romfs)

    def ids(self, answer=None):
        return [m["id"] for m in (answer or self.ask())["mods"]]

    def layers(self, arabic=None):
        folder, names = mods.compose(self.dirs, self.private, arabic)
        return folder, names

    # ---- finding and listing

    def test_finds_mods_by_the_rules_of_the_runtime(self):
        self.mod("Plain")
        self.mod("contents/04007EF01F8AE000/Deep")
        self.mod("contents/0100000000010000/Other game")
        self.mod("one/two/three/four")
        self.mod("one/two/three/too/deep")
        self.mod(".hidden")
        self.write(self.dirs["mods"] / "Code only", {"exefs/main.ips": b"IPS32"})
        self.write(self.dirs["mods"] / "Notes", {"readme.txt": b"no mod"})
        self.assertEqual(self.ids(), ["Code only", "contents/04007EF01F8AE000/Deep", "one/two/three/four", "Plain"])

    def test_list_shows_details_and_what_a_mod_changes(self):
        self.mod("01-better_title", ("UI/title.bin", "UI/new.bin"), name=" Better\n title ", version="1.2", author="A" * 200,
                 description=["not text"])
        folder = self.mod("_night", ("Sound/none.bin",))
        self.write(folder, {"exefs/patch.ips": b"x", "thumb.png": b"\x89PNG"})
        first, second = self.ask()["mods"]
        self.assertEqual((first["name"], first["version"], len(first["author"]), first["description"]), ("Better title", "1.2", 60, ""))
        self.assertEqual((first["on"], first["files"], first["in_game"], first["code"]), (True, 2, 1, False))
        self.assertEqual((second["name"], second["on"], second["in_game"], second["code"]), ("night", False, 0, True))
        self.assertTrue(second["picture"].startswith("data:image/png;base64,"))

    def test_damaged_details_and_state_do_not_hide_mods(self):
        self.write(self.mod("Plain"), {"mod.json": b"{"})
        for damaged in (b"", b"{", b"[]", b'{"schema": 9, "enabled": false}', b'{"schema": 1, "order": 4, "on": [1]}'):
            (self.dirs["settings"] / "mods.json").write_bytes(damaged)
            answer = self.ask()
            self.assertEqual((self.ids(answer), answer["enabled"]), (["Plain"], True), damaged)

    def test_order_decides_which_file_is_used_and_the_arabic_text_comes_last(self):
        self.mod("A", ("UI/title.bin", "Msg/USen/System.msbt.zst"))
        self.mod("B", ("ui/TITLE.bin",))
        def shown(answer):
            return {m["id"]: (m["replaced"], m["arabic_files"]) for m in answer["mods"]}
        self.assertEqual(shown(self.ask()), {"A": ([{"name": "B", "files": 1}], 0), "B": ([], 0)})
        self.assertEqual(shown(self.ask(action="order", order=["B", "A"])), {"B": ([{"name": "A", "files": 1}], 0), "A": ([], 0)})
        # A picture or a font is replaced by the Arabic text. A message table is combined with it (test_arabic_mods.py).
        answer = mods.request(self.dirs, self.private, "{}", self.romfs, ["UI/title.bin", "Msg/USen/System.msbt.zst"])
        self.assertEqual(shown(answer), {"B": ([], 1), "A": ([], 1)})
        self.assertEqual([m["combined"] for m in answer["mods"]], [0, 1])
        self.assertEqual(shown(self.ask(action="switch", id="A", on=False)), {"B": ([], 0), "A": ([], 0)})

    def test_mods_that_are_away_for_a_moment_keep_their_place_and_switch(self):
        drive = self.write(self.root / "drive", {"Alpha/romfs/a": b"1", "Beta/romfs/a": b"2"})
        mods.link(drive, self.dirs["mods"] / "Drive")
        self.mod("Local")
        self.mod("Zed")
        self.ask(action="switch", id="Drive/Alpha", on=False)
        self.ask(action="order", order=["Zed", "Drive/Beta", "Local", "Drive/Alpha"])
        drive.rename(self.root / "unplugged")
        self.assertEqual(self.ids(self.ask(action="order", order=["Local", "Zed"])), ["Local", "Zed"])
        self.add(self.archive("New.zip", {"romfs/a": b"3"}))
        (self.root / "unplugged").rename(drive)
        self.assertEqual([(m["id"], m["on"]) for m in self.ask()["mods"]],
                         [("Local", True), ("Drive/Beta", True), ("Zed", True), ("Drive/Alpha", False), ("New", True)])

    def test_a_folder_that_cannot_be_read_does_not_hide_the_others(self):
        for name in ("A", "B", "Card"):
            self.mod(name)
        self.ask(action="switch", id="A", on=False)
        real = os.scandir

        class NotReady:
            def __init__(self, entry):
                self.path = entry.path

            def is_dir(self):
                raise PermissionError(errno.EACCES, "The device is not ready", self.path, 21)

        @contextlib.contextmanager
        def top(path):
            with real(path) as entries:
                yield [NotReady(e) if e.name == "Card" else e for e in entries]

        with patch.object(os, "scandir", lambda path: top(path) if Path(path) == self.dirs["mods"] else real(path)):
            self.assertEqual([(m["id"], m["on"]) for m in self.ask(action="use", on=True)["mods"]], [("A", False), ("B", True)])
        self.assertEqual([(m["id"], m["on"]) for m in self.ask()["mods"]], [("A", False), ("B", True), ("Card", True)])

    def test_choices_last_and_never_rename_a_folder(self):
        for name in ("A", "B", "_C"):
            self.mod(name)
        self.ask(action="switch", id="_C", on=True)
        self.ask(action="switch", id="A", on=False)
        self.ask(action="order", order=["_C", "B", "A"])
        self.mod("Added by hand")
        answer = self.ask()
        self.assertEqual([(m["id"], m["on"]) for m in answer["mods"]], [("_C", True), ("B", True), ("A", False), ("Added by hand", True)])
        self.assertEqual(sorted(p.name for p in self.dirs["mods"].iterdir()), ["A", "Added by hand", "B", "_C"])
        self.assertFalse(self.ask(action="use", on=False)["enabled"])
        with self.assertRaisesRegex(ValueError, "Refresh"):
            self.ask(action="order", order=["B", "A"])
        with self.assertRaisesRegex(ValueError, "no longer"):
            self.ask(action="switch", id="gone", on=True)

    # ---- Play

    def test_play_gets_links_in_load_order_with_the_arabic_text_last(self):
        self.mod("A", name="Title: first?")
        self.write(self.mod("B"), {"exefs/mod.dll": b"code"})
        self.mod("Off")
        self.write(self.dirs["mods"] / "Code only", {"exefs/main.ips": b"IPS32"})
        self.ask(action="switch", id="Off", on=False)
        self.ask(action="order", order=["B", "A", "Off", "Code only"])
        arabic = self.write(self.private / "arabic/overlay-x/mods", {"Arabic/romfs/UI/title.bin": b"Arabic"})
        for _ in range(2):          # the links of the last start are replaced
            folder, names = self.layers(arabic)
            self.assertEqual(names, ["B", "Title: first?"])
            self.assertEqual(sorted(p.name for p in folder.iterdir()), ["001-B", "002-Title first", "003-Arabic"])
            self.assertEqual([(p / "romfs/UI/title.bin").read_bytes() for p in sorted(folder.iterdir())], [b"B", b"A", b"Arabic"])
            self.assertFalse(any((p / "exefs").exists() for p in folder.iterdir()))
        found = [m.id for m in mods.find(folder)]
        self.assertEqual(found, ["001-B", "002-Title first", "003-Arabic"])

    def test_play_without_mods_is_as_before(self):
        arabic = self.root / "text"
        self.assertEqual(self.layers(), (None, []))
        self.assertEqual(self.layers(arabic), (arabic, []))
        self.mod("A")
        self.ask(action="use", on=False)
        self.assertEqual(self.layers(arabic), (arabic, []))

    def test_removing_links_never_touches_the_mod(self):
        folder = self.mod("A")
        target, _ = self.layers()
        mods.clear_links(target)
        self.assertEqual(list(target.iterdir()), [])
        self.assertEqual((folder / "romfs/UI/title.bin").read_bytes(), b"A")
        self.write(target, {"001-A/keep.txt": b"mine"})
        with self.assertRaisesRegex(ValueError, "Unexpected files"):
            self.layers()
        self.assertTrue((target / "001-A/keep.txt").is_file())

    def test_a_mod_that_the_game_would_leave_out_is_named(self):
        self.mod("A")
        mods.link(self.romfs / "Sound", self.mod("Dev", name="My work") / "romfs/Sound")
        with contextlib.redirect_stdout(io.StringIO()) as told:
            folder, names = self.layers()
        self.assertEqual((names, [p.name for p in folder.iterdir()]), (["A"], ["001-A"]))
        self.assertIn("My work is not used. Its romfs folder contains a link", told.getvalue())

    def test_launch_passes_mods_and_arabic_text_together(self):
        self.mod("A")
        text = self.write(self.private / "arabic/overlay-x/mods", {"Arabic/romfs/Font/a": b"font"})
        for arabic in (False, True):
            with (patch.object(cli, "PRIVATE", self.private), patch("fagrishot.arabic.enabled", return_value=arabic),
                  patch("fagrishot.arabic.prepare", return_value=text), patch.object(cli.subprocess, "run") as run,
                  contextlib.redirect_stdout(io.StringIO()) as shown):
                cli.launch({"exefs": self.root, "romfs": self.romfs}, self.dirs["caches"] / "key", self.dirs)
            layers = Path(run.call_args.kwargs["env"]["NXRT_FS_MODS"])
            self.assertEqual(sorted(p.name for p in layers.iterdir()), ["001-A", "002-Arabic"][:1 + arabic])
            self.assertIn("Mods in use: A.", shown.getvalue())
            self.assertIn("dll_mods = false", (self.dirs["settings"] / "fefw.ini").read_text(encoding="utf-8"))

    # ---- adding

    def test_adds_a_zip_and_puts_it_last(self):
        self.mod("A")
        source = self.archive("cool_mod.zip", {"Cool Mod/romfs/UI/title.bin": b"new", "Cool Mod/readme.txt": b"hello",
                                               "__MACOSX/Cool Mod/._x": b"junk"})
        offer = self.ask(action="inspect", source=str(source))["offer"]
        self.assertEqual([(o["name"], o["files"], o["in_game"], o["installed"]) for o in offer["offers"]], [("Cool Mod", 1, 1, False)])
        answer = self.ask(action="install", session=offer["session"], picks=[offer["offers"][0]["id"]])
        self.assertEqual((answer["added"], self.ids(answer), answer["mods"][1]["on"]), (["Cool Mod"], ["A", "Cool Mod"], True))
        self.assertEqual((self.dirs["mods"] / "Cool Mod/readme.txt").read_bytes(), b"hello")
        self.assertEqual(list(mods.staging(self.dirs).iterdir()), [])
        self.assertTrue(source.is_file())

    def test_adds_a_folder_without_moving_it_and_a_mod_packed_without_romfs(self):
        source = self.write(self.root / "Night theme", {"Sound/theme.bin": b"night"})
        self.write(source, {"mod.json": b'{"version": "3"}', "thumb.png": b"\x89PNG"})
        for _ in range(2):          # The second time it replaces the first copy.
            answer = self.add(source)
            self.assertEqual([(m["id"], m["version"], m["files"], bool(m["picture"])) for m in answer["mods"]], [("Night theme", "3", 1, True)])
        self.assertEqual((self.dirs["mods"] / "Night theme/romfs/Sound/theme.bin").read_bytes(), b"night")
        self.assertTrue((source / "Sound/theme.bin").is_file())
        with self.assertRaisesRegex(ValueError, "already in the mods folder"):
            self.ask(action="inspect", source=str(self.dirs["mods"] / "Night theme"))

    def test_a_mod_without_romfs_can_have_other_folders_and_variants(self):
        offer = self.ask(action="inspect", source=str(self.archive("loose.zip", {
            "Red/UI/title.bin": b"r", "Red/Screenshots/1.png": b"p", "Blue/UI/title.bin": b"b", "Notes/read.txt": b"n"})))["offer"]
        self.assertEqual([(o["id"], o["files"], o["in_game"]) for o in offer["offers"]], [("Blue", 1, 1), ("Red", 1, 1)])
        self.ask(action="install", session=offer["session"], picks=["Red"])
        found = self.dirs["mods"] / "Red"
        self.assertEqual({p.relative_to(found).as_posix() for p in found.rglob("*") if p.is_file()}, {"Screenshots/1.png", "romfs/UI/title.bin"})
        with self.assertRaisesRegex(ValueError, "No mod was found"):
            self.ask(action="inspect", source=str(self.archive("pictures.zip", {"UI/1.png": b"p", "Screenshots/2.png": b"p"})))

    def test_a_folder_that_cannot_be_copied_says_why_in_one_line(self):
        source = self.write(self.root / "Big", {"romfs/a": b"1"})
        failed = [(str(source / f"romfs/{n}.bin"), "x", "[WinError 112] There is not enough space on the disk") for n in range(3000)]
        for reason in (failed, [(str(source / "romfs/0.bin"), "x", "[Errno 28] There is not enough space on the disk: 'C:\\\\x'")]):
            with patch.object(shutil, "copytree", side_effect=shutil.Error(reason)), self.assertRaises(ValueError) as told:
                self.ask(action="inspect", source=str(source))
            self.assertEqual(str(told.exception), "Windows could not copy 0.bin: There is not enough space on the disk. Nothing was added.")
        self.assertEqual(list(mods.staging(self.dirs).iterdir()), [])

    def test_a_newer_copy_replaces_the_old_one_in_its_place(self):
        self.mod("01-title", name="Title")
        self.mod("Z")
        self.ask(action="switch", id="01-title", on=False)
        source = self.archive("title-v2.zip", {"mod.json": b'{"name": "title", "version": "2"}', "romfs/UI/title.bin": b"v2"})
        offer = self.ask(action="inspect", source=str(source))["offer"]
        self.assertTrue(offer["offers"][0]["installed"])
        answer = self.ask(action="install", session=offer["session"], picks=["."])
        self.assertEqual([(m["id"], m["on"], m["version"]) for m in answer["mods"]], [("01-title", False, "2"), ("Z", True, "")])
        self.assertEqual((self.dirs["mods"] / "01-title/romfs/UI/title.bin").read_bytes(), b"v2")
        # The old copy, with anything the player kept in it, can be brought back.
        self.assertEqual([(p / "romfs/UI/title.bin").read_bytes() for p in self.bin.iterdir()], [b"01-title"])

    def test_a_pack_offers_each_mod_and_does_not_overwrite_other_folders(self):
        self.write(self.dirs["mods"] / "Red", {"notes.txt": b"mine"})
        source = self.archive("pack.zip", {"Red/romfs/UI/title.bin": b"r", "Blue/RomFS/UI/title.bin": b"b", "Code/exefs/a.ips": b"c"})
        offer = self.ask(action="inspect", source=str(source))["offer"]
        self.assertEqual([(o["id"], o["files"], o["code"]) for o in offer["offers"]], [("Blue", 1, False), ("Code", 0, True), ("Red", 1, False)])
        with self.assertRaisesRegex(ValueError, "only code"):
            self.ask(action="install", session=offer["session"], picks=["Code"])
        answer = self.ask(action="install", session=offer["session"], picks=["Red"])
        self.assertEqual(self.ids(answer), ["Red (2)"])
        self.assertEqual((self.dirs["mods"] / "Red/notes.txt").read_bytes(), b"mine")
        with self.assertRaisesRegex(ValueError, "expired"):
            self.ask(action="install", session=offer["session"], picks=["Blue"])

    def test_variants_with_the_same_name_are_told_apart(self):
        source = self.archive("pack.zip", {"1080p/My Mod/romfs/a": b"1", "4K/My Mod/romfs/a": b"2", "Other/romfs/a": b"3"})
        for installed in (False, True):         # The second time, both would replace the one that is there.
            offer = self.ask(action="inspect", source=str(source))["offer"]
            self.assertEqual([(o["name"], o["installed"]) for o in offer["offers"]],
                             [("My Mod (1080p/My Mod)", installed), ("My Mod (4K/My Mod)", installed), ("Other", False)])
            answer = self.ask(action="install", session=offer["session"], picks=["4K/My Mod"])
            self.assertEqual((answer["added"], self.ids(answer)), (["My Mod (4K/My Mod)"], ["My Mod"]))

    def test_a_newer_copy_is_recognised_by_the_name_its_folder_could_keep(self):
        for name in ("A" * 90, "Cool  Mod", "Dots..", ".Hidden", "No\u00a0break"):
            files = {name + "/romfs/a": b"1"} if name.strip(".") == name else {"romfs/a": b"1"}
            for _ in range(2):
                self.add(self.archive((name if len(files) == 1 and "romfs/a" in files else "pack") + ".zip", files))
            with self.subTest(name):
                self.assertEqual(len(self.ids()), 1)
            self.ask(action="remove", id=self.ids()[0])

    def test_a_refused_mod_of_a_pack_leaves_everything_as_it_was(self):
        self.mod("One", name="One")
        source = self.archive("pack.zip", {"One/romfs/UI/title.bin": b"newer", "Two/romfs/UI/title.bin": b"2", "Two/mod.json": b'{"name": "One"}',
                                           "T/romfs/a": b"t", "T/mod.json": b'{"name": "Three"}', "U/romfs/a": b"u", "U/mod.json": b'{"name": "three"}'})
        offer = self.ask(action="inspect", source=str(source))["offer"]
        with self.assertRaisesRegex(ValueError, "Two of the chosen mods"):
            self.ask(action="install", session=offer["session"], picks=["One", "Two"])
        self.assertEqual((self.dirs["mods"] / "One/romfs/UI/title.bin").read_bytes(), b"One")
        self.assertEqual(self.ids(self.ask(action="install", session=offer["session"], picks=["One", "T", "U", "T"])), ["One", "Three", "three (2)"])
        self.assertEqual((self.dirs["mods"] / "One/romfs/UI/title.bin").read_bytes(), b"newer")

    def test_a_folder_with_a_link_is_not_followed(self):
        source = self.write(self.root / "Linked", {"romfs/UI/title.bin": b"x"})
        mods.link(self.romfs, source / "romfs/Everything")
        with patch.object(mod_files.shutil, "copytree") as copy, self.assertRaisesRegex(ValueError, "link to another place"):
            self.ask(action="inspect", source=str(source))
        copy.assert_not_called()

    def test_refuses_archives_that_are_unsafe_or_not_a_mod(self):
        link = zipfile.ZipInfo("romfs/link")
        link.external_attr = (stat.S_IFLNK | 0o777) << 16
        cases = {"escape": {"../../romfs/x": b"x"}, "drive": {"C:/romfs/x": b"x"}, "root": {"/romfs/x": b"x"},
                 "stream": {"romfs/x:y": b"x"}, "device": {"romfs/NUL.txt": b"x"}, "devices": {"romfs/COM¹ .txt": b"x"},
                 "console": {"romfs/conout$": b"x"}, "dots": {"romfs/x./y": b"x"},
                 "link": {link: b"../../x"}, "case": {"romfs/a": b"1", "romfs/A": b"2"}}
        for name, files in cases.items():
            with self.subTest(name), self.assertRaisesRegex(ValueError, "Nothing was added"):
                self.ask(action="inspect", source=str(self.archive(name + ".zip", files)))
        for name, files, message in (("other", {"0100000000010000/M/romfs/x": b"x"}, "another game"), ("text", {"a.txt": b"x"}, "No mod was found"),
                                     ("empty", {}, "no files")):
            with self.subTest(name), self.assertRaisesRegex(ValueError, message):
                self.ask(action="inspect", source=str(self.archive(name + ".zip", files)))
        (self.root / "bad.zip").write_bytes(b"not an archive")
        (self.root / "list.7z").write_bytes(b"#mtree\n./M/romfs/x type=file contents=C:/private.txt\n")
        (self.root / "mod.exe").write_bytes(b"MZ")
        for name, message in (("bad.zip", "damaged"), ("list.7z", "damaged"), ("mod.exe", "Choose a .zip"), ("missing.zip", "Could not open")):
            with self.subTest(name), self.assertRaisesRegex(ValueError, message):
                self.ask(action="inspect", source=str(self.root / name))
        self.assertEqual((list(mods.staging(self.dirs).iterdir()), list(self.dirs["mods"].iterdir())), ([], []))

    def test_limits_count_what_comes_out_of_the_archive(self):
        source = self.archive("large.zip", {f"romfs/{i}": b"x" * 100 for i in range(5)})
        for limit, value in (("MAX_BYTES", 300), ("MAX_FILES", 3)):
            with self.subTest(limit), patch.object(mod_files, limit, value), self.assertRaisesRegex(ValueError, "Nothing was added"):
                self.ask(action="inspect", source=str(source))
        with patch.object(mods, "MAX_PATH", len(str(self.dirs["mods"])) + 10):
            offer = self.ask(action="inspect", source=str(source))["offer"]
            with self.assertRaisesRegex(ValueError, "too long"):
                self.ask(action="install", session=offer["session"], picks=["."])
        self.assertEqual(list(self.dirs["mods"].iterdir()), [])

    @unittest.skipUnless(sys.platform == "win32", "Windows' own tar")
    def test_adds_a_7z_and_reports_one_that_windows_cannot_open(self):
        tar = Path(os.environ["SystemRoot"], "System32/tar.exe")
        self.write(self.root / "src", {"Music/romfs/Sound/theme.bin": b"7z"})
        source = self.root / "music.7z"
        if subprocess.run([tar, "-a", "-cf", source, "-C", self.root / "src", "Music"], capture_output=True).returncode:
            self.skipTest("This Windows cannot write .7z files")
        offer = self.ask(action="inspect", source=str(source))["offer"]
        self.assertEqual(self.ask(action="install", session=offer["session"], picks=["Music"])["added"], ["Music"])
        source.rename(self.root / "misnamed.zip")       # A file is opened as what it is.
        self.assertEqual(self.add(self.root / "misnamed.zip")["added"], ["Music"])
        (self.root / "bad.rar").write_bytes(b"Rar!\x1a\x07\x01\x00broken")
        with self.assertRaisesRegex(ValueError, "Unpack it yourself"):
            self.ask(action="inspect", source=str(self.root / "bad.rar"))

    @unittest.skipUnless(sys.platform == "win32", "Windows' own tar")
    def test_a_7z_opens_from_places_outside_the_code_page(self):
        # No code page of Windows has all of these letters, except the one that few players choose.
        name = "محمد 音楽 музыка"
        self.dirs["caches"] = self.root / name / "caches"
        self.write(self.root / "src", {"Music/romfs/Sound/theme.bin": b"7z"})
        tar = Path(os.environ["SystemRoot"], "System32/tar.exe")
        if subprocess.run([tar, "-a", "-cf", self.root / "music.7z", "-C", self.root / "src", "Music"], capture_output=True).returncode:
            self.skipTest("This Windows cannot write .7z files")
        source = (self.root / "music.7z").rename(self.root / f"{name}.7z")
        self.assertEqual(self.add(source)["added"], ["Music"])
        self.assertEqual((self.dirs["mods"] / "Music/romfs/Sound/theme.bin").read_bytes(), b"7z")

    @unittest.skipUnless(sys.platform == "win32", "Windows' own tar")
    def test_the_first_reason_of_tar_is_shown(self):
        class Tar:
            returncode = 1

            def __init__(self, command, stderr, **options):
                stderr.write(b"romfs/a: The file content is encrypted\r\nromfs/b: Again\r\ntar.exe: Error exit delayed from previous errors.\r\n")

            def poll(self):
                return self.returncode

        (self.root / "locked.7z").write_bytes(b"7z\xbc\xaf'\x1c")
        with patch.object(mod_files.subprocess, "Popen", Tar), self.assertRaisesRegex(ValueError, r"\. \(romfs/a: The file content is encrypted\)$"):
            self.ask(action="inspect", source=str(self.root / "locked.7z"))

    def test_a_number_in_a_name_is_kept_unless_it_only_sorts(self):
        for name in ("30 FPS UI", "60_FPS_UI", "120 FPS"):
            self.add(self.archive(name + ".zip", {"romfs/UI/title.bin": name.encode()}))
        self.assertEqual([m["name"] for m in self.ask()["mods"]], ["30 FPS UI", "60 FPS UI", "120 FPS"])
        self.assertEqual([mods.plain_name(n) for n in ("01-Title", "_007 Title", "10-Title", "-Title", "_", "01-")], ["Title", "Title", "10-Title", "Title", "_", "01-"])

    def test_a_folder_behind_a_link_is_never_replaced_or_removed(self):
        work = self.write(self.root / "work", {"MyMod/romfs/UI/title.bin": b"mine", "MyMod/notes.txt": b"mine"})
        mods.link(work, self.dirs["mods"] / "Dev")
        answer = self.add(self.archive("MyMod.zip", {"romfs/UI/title.bin": b"new"}))
        self.assertEqual(sorted(self.ids(answer)), ["Dev/MyMod", "MyMod"])
        with self.assertRaisesRegex(ValueError, "outside the mods folder"):
            self.ask(action="remove", id="Dev/MyMod")
        self.assertEqual(((work / "MyMod/romfs/UI/title.bin").read_bytes(), (work / "MyMod/notes.txt").read_bytes()), (b"mine", b"mine"))
        self.recycled.assert_not_called()

    @unittest.skipUnless(sys.platform == "win32", "Windows refuses to move files in use")
    def test_an_install_that_fails_halfway_changes_nothing(self):
        self.mod("Alpha", name="Alpha")
        self.ask(action="switch", id="Alpha", on=False)
        before = (self.dirs["settings"] / "mods.json").read_bytes()
        source = self.archive("pack.zip", {"Alpha/romfs/UI/title.bin": b"new", "Beta/romfs/UI/title.bin": b"beta"})
        offer = self.ask(action="inspect", source=str(source))["offer"]
        packed = mods.staging(self.dirs) / offer["session"] / "content/Beta/romfs/UI/title.bin"
        for _ in range(2):
            with packed.open("rb"), self.assertRaisesRegex(ValueError, "files of Beta.*Nothing was added"):
                self.ask(action="install", session=offer["session"], picks=["Alpha", "Beta"])
            self.assertEqual([p.name for p in self.dirs["mods"].iterdir()], ["Alpha"])
            self.assertEqual((self.dirs["mods"] / "Alpha/romfs/UI/title.bin").read_bytes(), b"Alpha")
            self.assertEqual((self.dirs["settings"] / "mods.json").read_bytes(), before)
        answer = self.ask(action="install", session=offer["session"], picks=["Alpha", "Beta"])
        self.assertEqual([(m["id"], m["on"]) for m in answer["mods"]], [("Alpha", False), ("Beta", True)])
        self.assertEqual((self.dirs["mods"] / "Beta/romfs/UI/title.bin").read_bytes(), b"beta")

    def far(self):
        """The mods folder on another drive: Windows refuses to rename a folder from one drive to the other."""
        real = os.rename

        def rename(now, then, **more):
            paths = [Path(str(p).removeprefix("\\\\?\\")) for p in (now, then)]
            if len({drive for drive in ("mods", "caches") for path in paths if self.dirs[drive] in path.parents}) > 1:
                raise OSError(errno.EXDEV, "The system cannot move the file to a different disk drive", str(now), 17, str(then))
            return real(now, then, **more)
        return patch.object(os, "rename", rename)

    def test_adds_and_replaces_when_the_mods_folder_is_on_another_drive(self):
        self.mod("One", name="One", version="1")
        self.ask(action="switch", id="One", on=False)
        source = self.archive("pack.zip", {"One/romfs/UI/title.bin": b"new", "One/mod.json": b'{"version": "2"}', "Two/romfs/Sound/a.bin": b"2"})
        with self.far():
            offer = self.ask(action="inspect", source=str(source))["offer"]
            full = shutil.Error([("a.bin", "x", "[WinError 112] There is not enough space on the disk")])
            real, before = shutil.copytree, sorted(p.name for p in self.dirs["mods"].iterdir())

            def cut(source, target, *more, **options):
                real(source, target, *more, **options)
                (Path(target) / "romfs/Sound/a.bin").write_bytes(b"")

            def stop(*_, **__):
                raise full

            def last(problem):
                return lambda source, *more, **options: (problem if source.name == "Two" else real)(source, *more, **options)
            for problem, message in ((stop, "not enough space on the disk"), (cut, "files of Two")):
                with patch.object(shutil, "copytree", last(problem)), self.assertRaisesRegex(ValueError, message + ".*Nothing was added"):
                    self.ask(action="install", session=offer["session"], picks=["One", "Two"])
                self.assertEqual(sorted(p.name for p in self.dirs["mods"].iterdir()), before)
                self.assertEqual((self.dirs["mods"] / "One/romfs/UI/title.bin").read_bytes(), b"One")
            answer = self.ask(action="install", session=offer["session"], picks=["One", "Two"])
        self.assertEqual([(m["id"], m["version"], m["on"]) for m in answer["mods"]], [("One", "2", False), ("Two", "", True)])
        self.assertEqual((self.dirs["mods"] / "Two/romfs/Sound/a.bin").read_bytes(), b"2")
        self.assertEqual(sorted(p.name for p in self.dirs["mods"].iterdir()), ["One", "Two"])
        self.assertEqual([p.name for p in self.bin.iterdir()], ["_One (old)"])

    def test_a_stop_in_the_middle_of_replacing_loses_nothing(self):
        for name in (".replaced-1a2b3c4d-Title", "nested/.replaced-1a2b3c4d-Deep", ".replaced-1a2b3c4d-Done", "Done"):
            self.mod(name)
        for name in (".adding-1a2b3c4d", ".adding-mine"):       # A copy that was not finished, and a folder of the player's.
            self.mod(name)
        self.assertEqual(self.ids(), ["Done", "nested/Deep", "Title"])
        self.assertEqual([p.name for p in self.bin.iterdir()], ["_Done (old)"])
        self.assertEqual((self.dirs["mods"] / "Title/romfs/UI/title.bin").read_bytes(), b".replaced-1a2b3c4d-Title")
        self.assertEqual({p.name for p in self.dirs["mods"].iterdir()}, {".adding-mine", "Done", "nested", "Title"})

    def test_an_old_copy_from_the_recycle_bin_is_in_the_list_again(self):
        self.mod("Title", name="Title", version="1")
        def update(version):
            about = json.dumps({"name": "Title", "version": version})
            return self.add(self.archive("new.zip", {"romfs/UI/title.bin": version.encode(), "mod.json": about}))
        update("2")
        (self.bin / "_Title (old)").rename(self.dirs["mods"] / "_Title (old)")
        def shown(answer):
            return [(m["id"], m["version"], m["on"]) for m in answer["mods"]]
        self.assertEqual(shown(self.ask()), [("Title", "2", True), ("_Title (old)", "1", False)])
        # The next version replaces the one in use, not the one that was brought back.
        self.assertEqual(shown(update("3")), [("Title", "3", True), ("_Title (old)", "1", False)])

    def test_a_removed_mod_does_not_come_back_from_its_old_copy(self):
        for name in ("Title", ".replaced-1a2b3c4d-Title"):
            self.mod(name)
        with patch.object(mods, "recycle", side_effect=ValueError("Windows could not move it")), self.assertRaisesRegex(ValueError, "could not move"):
            self.ask(action="remove", id="Title")
        self.assertEqual([m["on"] for m in self.ask()["mods"]], [False, True])      # What Windows does not take is shown, and off.
        self.ask(action="remove", id="_Title (old)")
        self.mod(".replaced-1a2b3c4d-Title")
        self.assertEqual((self.ids(self.ask(action="remove", id="Title")), self.ids()), ([], []))

    @unittest.skipUnless(sys.platform == "win32", "names Windows treats in a special way")
    def test_names_ordinary_paths_cannot_reach_are_counted_refused_and_deleted(self):
        for number, name in enumerate(("NUL", "big.", "aux.txt", "space ")):
            with self.subTest(name):
                folder = self.root / f"unpacked {number}"
                deep = mod_files.long_form(folder) / "M/romfs"
                deep.mkdir(parents=True)
                (deep / name).write_bytes(bytes(5000))
                self.assertEqual(mod_files.usage(folder), (3, 5000))
                with self.assertRaisesRegex(ValueError, "not safe on Windows"):
                    mod_files.check_tree(folder)
                mod_files.delete(folder)
                self.assertFalse(folder.exists())

    def test_folders_count_towards_the_limit(self):
        for number in range(30):
            (self.root / f"many/romfs/{number}").mkdir(parents=True)
        self.write(self.root / "many", {"romfs/UI/title.bin": b"x"})
        with patch.object(mod_files, "MAX_FILES", 20), self.assertRaisesRegex(ValueError, "more than"):
            self.ask(action="inspect", source=str(self.root / "many"))

    def test_odd_details_of_one_mod_do_not_stop_the_list_or_play(self):
        self.write(self.mod("A"), {"mod.json": b'{"name": "Half \\ud83c", "author": "\\udc00"}'})
        self.write(self.mod("B"), {"mod.json": b"[" * 60000})
        answer = json.dumps(self.ask(), ensure_ascii=False).encode("utf-8")
        self.assertEqual([m["name"] for m in json.loads(answer)["mods"]], ["Half ?", "B"])
        self.assertEqual(self.layers()[1], ["Half ?", "B"])

    def test_the_data_folder_of_the_player_cannot_be_added(self):
        for folder in (self.root / "player", self.root / "player/caches"):
            with self.subTest(folder.name), self.assertRaisesRegex(ValueError, "keeps its own data"):
                self.ask(action="inspect", source=str(folder))

    def test_old_leftovers_are_cleared_away_with_the_list(self):
        old, fresh = (mods.staging(self.dirs) / name for name in ("0" * 16, "1" * 16))
        for folder in (old, fresh):
            self.write(folder, {"content/read-only": b"x"})
            (folder / "content/read-only").chmod(0o444)
        os.utime(old, (1, 1))
        self.ask()
        self.assertEqual([p.name for p in mods.staging(self.dirs).iterdir()], [fresh.name])
        mod_files.delete(fresh)

    def test_a_large_mod_is_recognised_by_files_from_all_of_it(self):
        files = [f"new/{number}" for number in range(20000)] + ["ui/title.bin"] * 1 + [f"z/{number}" for number in range(20000)]
        with patch.object(mods, "SAMPLE", 40001):
            self.assertEqual(mods.belongs(files, self.romfs), 1)
        checked = []
        with patch.object(Path, "is_file", lambda path: bool(checked.append(path))):
            mods.belongs(files, self.romfs)
        self.assertLessEqual(len(checked), mods.SAMPLE)
        self.assertEqual(checked[-1].parts[-2], "z")

    # ---- changing while the game runs, removing

    def test_files_stay_as_they_are_while_the_game_runs(self):
        self.mod("A")
        offer = self.ask(action="inspect", source=str(self.archive("b.zip", {"romfs/UI/title.bin": b"b"})))["offer"]
        with build_lock(self.private / "build.lock"):
            for request in ({"action": "remove", "id": "A"}, {"action": "install", "session": offer["session"], "picks": ["."]}):
                with self.assertRaisesRegex(ValueError, "Close it first"):
                    self.ask(**request)
            self.assertFalse(self.ask(action="switch", id="A", on=False)["mods"][0]["on"])
        self.assertEqual(self.ask(action="install", session=offer["session"], picks=["."])["added"], ["b"])

    def test_remove_uses_the_recycle_bin_and_forgets_the_choice(self):
        folder = self.mod("A")
        self.ask(action="switch", id="A", on=False)
        self.assertEqual(self.ask(action="remove", id="A")["mods"], [])
        self.recycled.assert_called_once_with(folder)
        self.assertEqual(json.loads((self.dirs["settings"] / "mods.json").read_bytes())["on"], {})

    @unittest.skipUnless(sys.platform == "win32", "the Recycle Bin")
    def test_the_recycle_bin_gets_the_path_on_the_right_drive(self):
        import ctypes
        real = self.write(self.root / "drive", {"Mine/romfs/a": b"1"})
        mods.link(real, self.root / "link")
        asked = []

        def take(operation):                    # No test may reach the real one.
            asked.append(operation._obj.source)
            (real / "Mine").rename(self.bin / "Mine")
            return 0
        with patch.object(ctypes.windll.shell32, "SHFileOperationW", take):
            mod_files.recycle(self.root / "link/Mine")
        self.assertEqual(asked, [str(real / "Mine")])

    def test_removing_a_linked_folder_leaves_its_target(self):
        real = self.write(self.root / "elsewhere", {"romfs/UI/title.bin": b"kept"})
        mods.link(real, self.dirs["mods"] / "Linked")
        self.assertEqual(self.ids(), ["Linked"])
        self.assertEqual(self.ask(action="remove", id="Linked")["mods"], [])
        self.assertEqual((real / "romfs/UI/title.bin").read_bytes(), b"kept")

    def test_unknown_requests_are_refused(self):
        for text in ("", "[]", '{"action": "format"}'):
            with self.subTest(text), self.assertRaisesRegex(ValueError, "Unknown request"):
                mods.request(self.dirs, self.private, text)
        for session in (None, "../../x", "0" * 16):
            with self.subTest(session), self.assertRaisesRegex(ValueError, "expired"):
                self.ask(action="discard", session=session)


if __name__ == "__main__":
    unittest.main()
