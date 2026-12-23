import contextlib
import io
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

from fagrishot import __main__ as cli, mods, updates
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
        self.romfs = self.write(self.root / "game/romfs", {"UI/title.bin": b"game", "Msg/USen/System.msbt.zst": b"text",
                                                          "Sound/theme.bin": b"music"})

    def write(self, folder, files):
        for name, data in files.items():
            path = folder / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        return folder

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
        offer = self.ask(action="inspect", source=str(source))["offer"]
        self.assertTrue(offer["offers"][0]["loose"])
        self.ask(action="install", session=offer["session"], picks=[offer["offers"][0]["id"]])
        self.assertEqual((self.dirs["mods"] / "Night theme/romfs/Sound/theme.bin").read_bytes(), b"night")
        self.assertTrue((source / "Sound/theme.bin").is_file())
        with self.assertRaisesRegex(ValueError, "already in the mods folder"):
            self.ask(action="inspect", source=str(self.dirs["mods"] / "Night theme"))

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
        with patch.object(mods.shutil, "copytree") as copy, self.assertRaisesRegex(ValueError, "link to another place"):
            self.ask(action="inspect", source=str(source))
        copy.assert_not_called()

    def test_refuses_archives_that_are_unsafe_or_not_a_mod(self):
        link = zipfile.ZipInfo("romfs/link")
        link.external_attr = (stat.S_IFLNK | 0o777) << 16
        cases = {"escape": {"../../romfs/x": b"x"}, "drive": {"C:/romfs/x": b"x"}, "root": {"/romfs/x": b"x"},
                 "stream": {"romfs/x:y": b"x"}, "device": {"romfs/NUL.txt": b"x"}, "dots": {"romfs/x./y": b"x"},
                 "link": {link: b"../../x"}, "case": {"romfs/a": b"1", "romfs/A": b"2"}}
        for name, files in cases.items():
            with self.subTest(name), self.assertRaisesRegex(ValueError, "Nothing was added"):
                self.ask(action="inspect", source=str(self.archive(name + ".zip", files)))
        for name, files, message in (("other", {"0100000000010000/M/romfs/x": b"x"}, "another game"), ("text", {"a.txt": b"x"}, "No mod was found"),
                                     ("empty", {}, "no files")):
            with self.subTest(name), self.assertRaisesRegex(ValueError, message):
                self.ask(action="inspect", source=str(self.archive(name + ".zip", files)))
        (self.root / "bad.zip").write_bytes(b"not an archive")
        (self.root / "mod.exe").write_bytes(b"MZ")
        for name, message in (("bad.zip", "damaged"), ("mod.exe", "Choose a .zip"), ("missing.zip", "Could not open")):
            with self.subTest(name), self.assertRaisesRegex(ValueError, message):
                self.ask(action="inspect", source=str(self.root / name))
        self.assertEqual((list(mods.staging(self.dirs).iterdir()), list(self.dirs["mods"].iterdir())), ([], []))

    def test_limits_count_what_comes_out_of_the_archive(self):
        source = self.archive("large.zip", {f"romfs/{i}": b"x" * 100 for i in range(5)})
        for limit, value in (("MAX_BYTES", 300), ("MAX_FILES", 3)):
            with self.subTest(limit), patch.object(mods, limit, value), self.assertRaisesRegex(ValueError, "Nothing was added"):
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
        (self.root / "bad.rar").write_bytes(b"Rar!\x1a\x07\x01\x00broken")
        with self.assertRaisesRegex(ValueError, "Unpack it yourself"):
            self.ask(action="inspect", source=str(self.root / "bad.rar"))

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
        with patch.object(mods, "recycle", side_effect=lambda path: path.rename(self.root / "bin")) as recycle:
            self.assertEqual(self.ask(action="remove", id="A")["mods"], [])
        recycle.assert_called_once_with(folder)
        self.assertEqual(json.loads((self.dirs["settings"] / "mods.json").read_bytes())["on"], {})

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


class UpdateTests(unittest.TestCase):
    def answer(self, body, version="0.3.1"):
        with patch.object(updates.urllib.request, "urlopen", return_value=io.BytesIO(body)) as ask:
            result = updates.check(version)
        self.assertEqual(ask.call_args.args[0].full_url, updates.LATEST)
        self.assertEqual(ask.call_args.args[0].headers, {"Accept": "application/vnd.github+json", "User-agent": "FagriShot"})
        return result

    def test_compares_version_numbers(self):
        for tag, newer in (("fagrishot-v0.3.1", False), ("fagrishot-v0.4.0", True), ("fagrishot-v0.10.0", True), ("fagrishot-v0.3.0-r5", False)):
            with self.subTest(tag):
                result = self.answer(json.dumps({"tag_name": tag, "published_at": "2026-12-23T06:43:20Z"}).encode())
                self.assertEqual((result["newer"], result["published"]), (newer, "2026-12-23"))

    def test_failures_are_explained(self):
        for body in (b"", b"[]", b"<html>", b"{}"):
            with self.subTest(body), self.assertRaisesRegex(ValueError, "Could not reach GitHub"):
                self.answer(body)
        with patch.object(updates.urllib.request, "urlopen", side_effect=OSError("offline")), self.assertRaisesRegex(ValueError, "connection"):
            updates.check("0.3.1")


if __name__ == "__main__":
    unittest.main()
