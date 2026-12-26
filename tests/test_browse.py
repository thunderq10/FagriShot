import contextlib
import hashlib
from http.client import BadStatusLine, IncompleteRead
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
import urllib.error
import zipfile

from fagrishot import browse, mod_files, mods
from fagrishot.storage import build_lock


def record(number, name="Mod", **more):
    return {"_idRow": number, "_sName": name, "_aSubmitter": {"_sName": "Someone"}, "_nLikeCount": 3, "_tsDateAdded": 100,
            "_aPreviewMedia": {"_aImages": [{"_sBaseUrl": "https://images.gamebanana.com/img/ss/mods", "_sFile": "a.jpg", "_sFile220": "220-90_a.jpg"}]}, **more}


class BrowseTests(unittest.TestCase):
    def setUp(self):
        area = tempfile.TemporaryDirectory()
        self.addCleanup(area.cleanup)
        self.root = Path(area.name).resolve()
        self.dirs = {k: self.root / k for k in ("settings", "mods", "caches", "build")}
        for path in self.dirs.values():
            path.mkdir()
        # No test may reach the Recycle Bin of the person who runs it.
        recycle = patch.object(mods, "recycle", side_effect=mod_files.delete)
        recycle.start()
        self.addCleanup(recycle.stop)
        packed = io.BytesIO()
        with zipfile.ZipFile(packed, "w") as out:
            out.writestr("Title/romfs/UI/title.bin", b"new")
        self.data = packed.getvalue()
        self.file = {"_idRow": 7, "_sFile": "../title mod.zip", "_nFilesize": len(self.data), "_sMd5Checksum": hashlib.md5(self.data).hexdigest(),
                     "_sAvResult": "clean", "_sAnalysisResult": "ok", "_tsDateAdded": 5}
        self.asked = []

    def site(self, answers):
        """The site's answers by the end of the address. Bytes are a file, everything else is JSON."""
        def connect(address):
            self.asked.append(address)
            for end, answer in answers.items():
                if end in address:
                    if isinstance(answer, Exception):
                        raise answer
                    return contextlib.closing(io.BytesIO(answer if isinstance(answer, bytes) else json.dumps(answer).encode()))
            raise AssertionError(f"Unexpected address {address}")
        return patch.object(browse, "connect", connect)

    def ask(self, **request):
        with contextlib.redirect_stderr(io.StringIO()) as told:
            answer = mods.request(self.dirs, self.dirs["build"], json.dumps(request))
        self.told = told.getvalue()
        return answer

    def test_lists_mods_and_leaves_out_replaced_and_flagged_ones(self):
        answer = {"_aMetadata": {"_bIsComplete": False}, "_aRecords": [record(1, " A\n mod \ud83c"), record(2, _bIsObsolete=True),
                  record(3, _bHasContentRatings=True), record(4, _aPreviewMedia={"_aImages": [{"_sBaseUrl": "https://elsewhere.example", "_sFile": "x.jpg"}]}),
                  {"_idRow": "5"}, None, record(6, _aSubmitter=["odd"]), record(7, _aPreviewMedia={"_aImages": "odd"})]}
        with self.site({"Mod/Index": answer, "Search/Results": {"_aRecords": []}}):
            found = self.ask(action="find", page=2, sort="updated")
            self.assertEqual([(m["id"], m["name"], m["picture"]) for m in found["mods"]],
                             [(1, "A mod ?", "https://images.gamebanana.com/img/ss/mods/220-90_a.jpg"), (4, "Mod", "")])
            self.assertEqual((found["page"], found["more"]), (2, True))
            self.assertEqual(self.ask(action="find", text="a&b=c #")["mods"], [])
        self.assertIn("_nPage=2", self.asked[0])
        self.assertIn("Generic_LatestModified", self.asked[0])
        self.assertIn("_sSearchString=a%26b%3Dc%20%23", self.asked[1])
        self.assertTrue(all(a.startswith("https://gamebanana.com/") for a in self.asked))

    def test_says_before_the_download_whether_a_file_can_be_used(self):
        cases = {"A/romfs/UI/a.bin\nreadme.txt": "files", "romfs/a\nexefs/main.ips": "mixed", "M/romfs/x/a.bin\nM/mod.dll": "mixed",
                 "exefs/subsdk9": "code", "patch.pchtxt": "code", "readme.txt": "unknown", "": "unknown", "My mod/UI/a.bin": "files",
                 "my romfs notes.txt": "unknown", "M/romfs/a\nM/exefs.nsp": "mixed",
                 "contents/0100000000010000/romfs/a": "unknown", "contents/04007EF01F8AE000/romfs/a": "files"}
        for listing, expected in cases.items():
            with self.subTest(listing):
                self.assertEqual(browse.kind(listing, "mod.7z", {"ui", "msg"}), expected)
        self.assertEqual(browse.kind("romfs/a", "mod.exe"), "unknown")

    def test_details_show_plain_words_and_survive_a_missing_file_list(self):
        profile = record(1, _sText="<h2>Hi</h2><p>One &amp; two<br>three</p><script>bad()</script><ul><li>a</li></ul>", _aFiles=[
            self.file, {**self.file, "_idRow": 8, "_sAvResult": "infected"}, {**self.file, "_idRow": 9, "_bIsArchived": True}, {"_sFile": "x"}])
        with self.site({"File/7/": b"romfs/a", "File/8/": urllib.error.URLError("gone"), "ProfilePage": profile}):
            shown = self.ask(action="about", id=1)
        self.assertEqual(shown["description"], "Hi\n\nOne & two\nthree\n\n• a")
        self.assertEqual([(f["id"], f["kind"], f["clean"]) for f in shown["files"]], [(7, "files", True), (8, "unknown", False)])
        for text in ("Made for fans of D&D", "Q&A", "A </script>stray end"):
            self.assertEqual(browse.plain(text, 600), text.replace("</script>", ""))

    def test_a_download_is_offered_like_a_file_of_the_player_and_remembers_its_page(self):
        page = record(1, "Better title", _sVersion="1.5", _sDescription="Short <b>words</b>", _aFiles=[self.file])
        with self.site({"ProfilePage": page, "/dl/7": self.data}):
            offer = self.ask(action="download", id=1, file=7)["offer"]
        # The archive says nothing about itself, so the list shows what the page says.
        self.assertEqual((offer["source"], [(o["name"], o["version"], o["author"], o["description"]) for o in offer["offers"]]),
                         ("title_mod.zip", [("Better title", "1.5", "Someone", "Short words")]))
        self.assertIn(f"[download] {len(self.data)} {len(self.data)}", self.told)
        self.assertEqual((list((self.dirs["caches"] / "mod-downloads").iterdir()), list(self.dirs["mods"].iterdir())), ([], []))
        self.assertEqual([(m["name"], m["page"]) for m in self.ask(action="install", session=offer["session"], picks=["Title"])["mods"]], [("Better title", 1)])
        # The same mod from a file of the player's no longer belongs to that page.
        with zipfile.ZipFile(self.root / "title.zip", "w") as out:
            out.writestr("Title/romfs/UI/title.bin", b"own")
            out.writestr("Title/mod.json", b'{"name": "Better title"}')
        offer = self.ask(action="inspect", source=str(self.root / "title.zip"))["offer"]
        self.assertEqual([(m["name"], m["page"]) for m in self.ask(action="install", session=offer["session"], picks=["Title"])["mods"]], [("Better title", None)])

    def add(self, name, files, title="Better Music", page=11):
        """Add a file from a page, and show the list: name, folder, page and what the first file holds."""
        packed = io.BytesIO()
        with zipfile.ZipFile(packed, "w") as out:
            for path, data in files.items():
                out.writestr(path, data)
        data = packed.getvalue()
        file = {**self.file, "_sFile": name, "_nFilesize": len(data), "_sMd5Checksum": hashlib.md5(data).hexdigest()}
        with self.site({"ProfilePage": record(page, title, _aFiles=[file]), "/dl/7": data}):
            offer = self.ask(action="download", id=page, file=7)["offer"]
        installed = self.ask(action="install", session=offer["session"], picks=[o["id"] for o in offer["offers"]])["mods"]
        self.assertEqual([o["installed"] for o in offer["offers"]], [len(installed) == len(getattr(self, "before", []))] * len(offer["offers"]))
        self.before = installed
        return [(m["name"], m["id"], m["page"]) for m in installed]

    def test_files_of_one_page_stay_beside_each_other_and_new_versions_replace_theirs(self):
        songs = {f"romfs/Sound/{n}": b"1" for n in range(4)}
        self.assertEqual(self.add("main.zip", songs), [("Better Music", "Better Music", 11)])
        both = self.add("title_song.zip", {"romfs/Sound/0": b"addition"})
        self.assertEqual(both, [("Better Music", "Better Music", 11), ("Better Music (title song)", "Better Music (title song)", 11)])
        # A new version often has a new title. It is told by its files.
        self.assertEqual(self.add("main2.zip", {**songs, "romfs/Sound/9": b"2"}, "Better Music 2.0"),
                         [("Better Music 2.0", "Better Music", 11), ("Better Music (title song)", "Better Music (title song)", 11)])
        self.assertEqual(self.add("title_song2.zip", {"romfs/Sound/0": b"addition 2"}, "Better Music 2.0"),
                         [("Better Music 2.0", "Better Music", 11), ("Better Music 2.0 (title song2)", "Better Music (title song)", 11)])
        self.assertEqual((self.dirs["mods"] / "Better Music (title song)/romfs/Sound/0").read_bytes(), b"addition 2")

    def test_the_closest_file_of_a_page_is_the_older_version(self):
        songs = {f"romfs/Sound/{n}": b"1" for n in range(4)}
        self.add("addition.zip", {"romfs/Sound/extra": b"1"})
        self.assertEqual([m[0] for m in self.add("main.zip", songs)], ["Better Music", "Better Music (main)"])
        # The next version brings the addition along. It is still a version of the larger mod.
        self.add("main2.zip", {**songs, "romfs/Sound/extra": b"2"})
        self.assertEqual({m["id"]: m["files"] for m in self.before}, {"Better Music": 1, "Better Music (main)": 5})

    def test_pages_with_the_same_title_are_different_mods(self):
        files = {"romfs/UI/title.bin": b"1"}
        self.add("ann.zip", files, "Title Screen", 11)
        self.assertEqual(self.add("bob.zip", files, "Title Screen", 22)[1:], [("Title Screen (bob)", "Title Screen (bob)", 22)])
        named = {**files, "mod.json": b'{"name": "Title Screen"}'}
        self.assertEqual(self.add("eve.zip", named, "Eve", 33)[2:], [("Title Screen", "Title Screen (2)", 33)])

    def test_a_download_that_cannot_be_unpacked_leads_to_its_page(self):
        for name, data in (("mod.rar", b"Rar!\x1a\x07\x01\x00broken"), ("mod.zip", b"not a zip")):
            file = {**self.file, "_sFile": name, "_nFilesize": len(data), "_sMd5Checksum": hashlib.md5(data).hexdigest()}
            with self.subTest(name), self.site({"ProfilePage": record(1, _aFiles=[file]), "/dl/7": data}):
                with self.assertRaisesRegex(ValueError, f"cannot unpack {name}. Open the page of the mod on GameBanana"):
                    self.ask(action="download", id=1, file=7)
            (self.root / name).write_bytes(data)
            with self.subTest(name), self.assertRaisesRegex(ValueError, "Unpack it yourself, then|is damaged"):
                self.ask(action="inspect", source=str(self.root / name))

    def test_a_downloaded_mod_keeps_what_it_says_about_itself(self):
        for files, names in (({"A/romfs/a": b"1", "A/mod.json": b'{"name": "Own name"}'}, ["Own name"]), ({"A/romfs/a": b"1", "B/romfs/a": b"2"}, ["A", "B"])):
            packed = io.BytesIO()
            with zipfile.ZipFile(packed, "w") as out:
                for name, data in files.items():
                    out.writestr(name, data)
            data = packed.getvalue()
            file = {**self.file, "_nFilesize": len(data), "_sMd5Checksum": hashlib.md5(data).hexdigest()}
            with self.subTest(names), self.site({"ProfilePage": record(1, "Page", _aFiles=[file]), "/dl/7": data}):
                self.assertEqual([o["name"] for o in self.ask(action="download", id=1, file=7)["offer"]["offers"]], names)

    def test_refuses_what_is_not_confirmed_or_does_not_match(self):
        cases = {"not confirmed": {"_sAvResult": "pending"}, "not confirmed ": {"_sAnalysisResult": "flagged"}, "no checksum": {"_sMd5Checksum": ""},
                 "damaged": {"_sMd5Checksum": "0" * 32}, "larger than GameBanana": {"_nFilesize": 5}, "no longer offered": {"_bIsArchived": True},
                 "larger than 4 GB": {"_nFilesize": 5 * 1024**3}}
        for message, change in cases.items():
            with self.subTest(message), self.site({"ProfilePage": record(1, _aFiles=[{**self.file, **change}]), "/dl/7": self.data}):
                with self.assertRaisesRegex(ValueError, message.strip()):
                    self.ask(action="download", id=1, file=7)
        for cut in (urllib.error.URLError("cut"), IncompleteRead(b"half")):
            with self.site({"ProfilePage": record(1, _aFiles=[self.file]), "/dl/7": cut}), self.assertRaisesRegex(ValueError, "download stopped"):
                self.ask(action="download", id=1, file=7)
        left = self.dirs["caches"] / "mod-downloads"
        self.assertEqual(list(left.iterdir()) if left.exists() else [], [])

    def test_a_stopped_download_is_cleared_away_when_none_runs(self):
        left = self.write_leftover()
        with build_lock(self.dirs["settings"] / "mod-download.lock"):
            self.ask()
            self.assertTrue(left.exists())
        self.ask()
        self.assertFalse(left.exists())

    def write_leftover(self):
        left = self.dirs["caches"] / "mod-downloads/0123456789abcdef"
        left.mkdir(parents=True)
        (left / "half.zip").write_bytes(b"half")
        (left / "half.zip").chmod(0o444)
        return left

    def test_problems_of_the_site_are_explained(self):
        for answer, message in ((urllib.error.URLError("offline"), "Could not reach GameBanana"), (IncompleteRead(b"{"), "Could not reach GameBanana"),
                                (BadStatusLine("?"), "Could not reach GameBanana"), (b"<html>", "cannot read"), ([], "cannot read"),
                                (b"[" * 200000, "cannot read"), (b"9" * 5000, "cannot read"),
                                (b"x" * (browse.MAX_ANSWER + 1), "too large")):
            with self.subTest(message), self.site({"Mod/Index": answer}), self.assertRaisesRegex(ValueError, message):
                self.ask(action="find")

    def test_a_download_never_leaves_https(self):
        handler, request = browse.SecureRedirects(), browse.urllib.request.Request("https://gamebanana.com/dl/7")
        self.assertEqual(handler.redirect_request(request, None, 302, "", {}, "https://files.gamebanana.com/a.zip").full_url, "https://files.gamebanana.com/a.zip")
        for target in ("http://files.gamebanana.com/a.zip", "ftp://x/a.zip", "file:///C:/a.zip"):
            with self.subTest(target), self.assertRaisesRegex(ValueError, "insecure"):
                handler.redirect_request(request, None, 302, "", {}, target)


if __name__ == "__main__":
    unittest.main()
