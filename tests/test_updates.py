"""The player's own update, against a stand-in for GitHub on this PC."""
import _winapi
import contextlib
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import shutil
import ssl
import subprocess
import sys
import tempfile
import threading
import tomllib
import unittest
from unittest.mock import patch
from urllib.error import URLError
import zipfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from fagrishot import VERSION, updates
from fagrishot.storage import build_lock

FILES = {"FagriShotLauncher.exe": b"launcher ", "tools/python/python.exe": b"python ", "scripts/fagrishot.py": b"script ", "fagrishot/x.py": b"x ",
         "docs/a.md": b"a ", "tools/build/zig/lib/std.zig": b"zig " * 9000}


def package(version, change=lambda files, extra: None, **about):
    """A small player package. change can add, damage or remove files after its list was written."""
    files = {name: data + version.encode() for name, data in FILES.items()}
    if version == "2.0.0":
        files["added/b"] = b"new in 2"
    package = {"schema": 1, "product": "FagriShot", "version": version, "draft": False, "files": {n: hashlib.sha256(d).hexdigest() for n, d in files.items()}, **about}
    change(files, package)
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        for name, data in {**files, "player-package.json": json.dumps(package).encode()}.items():
            z.writestr(name, data)
    return out.getvalue()


class GitHub:
    def __init__(self, archive, tag="fagrishot-v2.0.0"):
        self.archive, self.tag, self.ranges, self.asset = archive, tag, [], {}
        self.cuts, self.ignore_ranges, self.status, self.forward = 0, False, 200, None
        outer = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *args): pass

            def do_GET(self):
                if self.path == "/latest":
                    asset = {"name": updates.ARCHIVE, "state": "uploaded", "size": len(outer.archive), "digest": "sha256:" + hashlib.sha256(outer.archive).hexdigest(),
                             "browser_download_url": f"{outer.address}/files/{outer.tag}/{updates.ARCHIVE}", **outer.asset}
                    body = json.dumps({"tag_name": outer.tag, "published_at": "2026-12-26T06:00:00Z", "assets": [{"name": "notes.txt"}, asset]}).encode()
                    self.send_response(outer.status)
                    self.end_headers()
                    self.wfile.write(body)
                    return
                if outer.forward:
                    self.send_response(302)
                    self.send_header("Location", outer.forward)
                    self.end_headers()
                    return
                asked = self.headers.get("Range")
                outer.ranges.append(asked)
                first = int(asked[6:-1]) if asked and not outer.ignore_ranges else 0
                body = outer.archive[first:]
                self.send_response(206 if first else 200)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                if outer.cuts:
                    outer.cuts -= 1
                    body = body[:max(1, len(body) // 3)]
                with contextlib.suppress(OSError):
                    self.wfile.write(body)

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.address = f"http://127.0.0.1:{self.server.server_port}"
        threading.Thread(target=self.server.serve_forever, args=(0.01,), daemon=True).start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()


class UpdateTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="FagriShot update Ü ")
        self.addCleanup(folder.cleanup)
        self.root, self.private = Path(folder.name) / "FagriShot", Path(folder.name) / "local/FagriShot/build"
        with zipfile.ZipFile(io.BytesIO(package("1.0.0"))) as z:
            z.extractall(self.root)
        self.write("exefs/main", b"game")
        self.write("upscalers/streamline/sl.dlss.dll", b"nvidia")
        self.before = self.files()
        self.steps = []

    def write(self, name, data):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    def files(self):
        return {p.relative_to(self.root).as_posix(): p.read_bytes() for p in self.root.rglob("*") if p.is_file() and ".update" not in p.relative_to(self.root).parts}

    @contextlib.contextmanager
    def github(self, archive=None, **settings):
        server = GitHub(package("2.0.0") if archive is None else archive, **settings)
        real = subprocess.run
        # The package's own Python is a stand-in here, so its test runs with the Python of the tests.
        def run(args, **options):
            self.tried = list(map(str, args))
            return real([sys.executable, "-c", f"print({self.answer!r})"], **options)
        self.answer = '{"version": "2.0.0"}'
        try:
            with (patch.object(updates, "LATEST", server.address + "/latest"), patch.object(updates, "FILES", server.address + "/files/"),
                  patch.object(updates, "trusted", lambda address: address.startswith(server.address)), patch.object(updates.subprocess, "run", run),
                  patch.object(updates.time, "sleep")):
                yield server
        finally:
            server.close()

    def prepare(self, current="1.0.0"):
        return updates.prepare(self.root, self.private, current, lambda *step: self.steps.append(step))

    def refused(self, reason, archive=None, **settings):
        with self.github(archive, **settings) as server:
            with self.assertRaisesRegex(ValueError, reason):
                self.prepare()
        self.assertEqual(self.files(), self.before)
        self.assertFalse((self.root / ".update/plan.json").exists())

    def exchange(self):
        """What the launcher does (player_update.rs has its own tests)."""
        area, plan = self.root / ".update", json.loads((self.root / ".update/plan.json").read_bytes())
        (area / "old").mkdir()
        for name in plan["old"]:
            (self.root / name).rename(area / "old" / name)
        for name in plan["new"]:
            (area / "new" / name).rename(self.root / name)
        (area / "new/FagriShotLauncher.exe").replace(self.root / "FagriShotLauncher.exe")

    # ---- looking for a version

    def test_compares_version_numbers(self):
        for tag, newer in (("fagrishot-v1.0.0", False), ("fagrishot-v1.0.1", True), ("fagrishot-v0.10.0", False), ("fagrishot-v1.10.0", True), ("fagrishot-v1.0.0-r5", False)):
            with self.subTest(tag), self.github(tag=tag) as server:
                self.assertEqual(updates.check("1.0.0", self.root), {"current": "1.0.0", "latest": tag[11:].split("-")[0], "newer": newer, "published": "2026-12-26",
                                                                    "size": len(server.archive), "installable": True})

    def test_a_file_that_cannot_be_verified_is_not_installable(self):
        for change in ({"digest": None}, {"digest": "md5:1"}, {"size": 0}, {"size": 3 * 1024**3}, {"state": "starter"}, {"name": "Other.zip"},
                       {"browser_download_url": "https://github.com/someone/else/releases/download/x/" + updates.ARCHIVE}):
            with self.subTest(change), self.github() as server:
                server.asset = change
                self.assertFalse(updates.check("1.0.0", self.root)["installable"])
                with self.assertRaisesRegex(ValueError, "no checksum"):
                    self.prepare()
        (self.root / "player-package.json").unlink()
        with self.github():
            self.assertFalse(updates.check("1.0.0", self.root)["installable"])
            with self.assertRaisesRegex(ValueError, "built from its source"):
                self.prepare()

    def test_failures_are_explained(self):
        for body in (b"", b"[]", b"<html>", b"{}", b'{"tag_name": "fagrishot-v2.0.0", "assets": [7]}'):
            with self.subTest(body), patch.object(updates, "connect", return_value=io.BytesIO(body)), self.assertRaisesRegex(ValueError, "Could not reach GitHub"):
                updates.check("1.0.0", self.root)
        with patch.object(updates, "connect", side_effect=OSError("offline")), self.assertRaisesRegex(ValueError, "Check your connection"):
            updates.check("1.0.0", self.root)
        wrong_clock = URLError(ssl.SSLCertVerificationError(1, "certificate is not yet valid"))
        with patch.object(updates, "connect", side_effect=wrong_clock), self.assertRaisesRegex(ValueError, "date and time in Windows"):
            updates.check("1.0.0", self.root)
        with patch.object(updates, "connect", side_effect=wrong_clock) as asked, self.assertRaisesRegex(ValueError, "date and time in Windows"):
            updates.download({"address": "x", "size": 9, "sha256": ""}, self.root / "x.part", lambda *step: None)
        self.assertEqual(asked.call_count, 1)           # It would not help to ask again.
        for status, reason in ((403, "too many requests"), (429, "too many requests"), (500, "Could not reach")):
            with self.subTest(status), self.github() as server, self.assertRaisesRegex(ValueError, reason):
                server.status = status
                updates.check("1.0.0", self.root)

    def test_only_github_is_asked(self):
        for address, good in (("https://github.com/a", True), ("https://api.github.com/a", True), ("https://release-assets.githubusercontent.com/a?b", True),
                              ("http://github.com/a", False), ("https://github.com.example.org/a", False), ("https://example.org/github.com", False),
                              ("https://githubusercontent.com.example.org/", False), ("https://evilgithubusercontent.com/", False), ("file:///C:/x", False), ("", False)):
            with self.subTest(address):
                self.assertEqual(updates.trusted(address), good)
        self.assertTrue(updates.trusted(updates.LATEST) and updates.trusted(updates.FILES))
        with self.github() as server:
            server.forward = "http://127.0.0.1:9/other"
            with self.assertRaisesRegex(ValueError, "unknown address"):
                self.prepare()

    # ---- making it ready

    def test_a_new_version_is_made_ready_beside_the_installed_one(self):
        with self.github() as server:
            self.assertEqual(self.prepare(), "2.0.0")
        self.assertEqual(self.files(), self.before)
        area = self.root / ".update"
        with zipfile.ZipFile(io.BytesIO(server.archive)) as z:
            self.assertEqual({p.relative_to(area / "new").as_posix(): p.read_bytes() for p in (area / "new").rglob("*") if p.is_file()}, {n: z.read(n) for n in z.namelist()})
        self.assertEqual(json.loads((area / "plan.json").read_bytes()), {"schema": 1, "from": "1.0.0", "to": "2.0.0", "archive": hashlib.sha256(server.archive).hexdigest(),
            "launcher": [f"14-{zlib.crc32(b'launcher 1.0.0'):08x}", f"14-{zlib.crc32(b'launcher 2.0.0'):08x}"],
            "old": ["docs", "fagrishot", "player-package.json", "scripts", "tools"], "new": ["added", "docs", "fagrishot", "player-package.json", "scripts", "tools"]})
        self.assertEqual((area / "FagriShotUpdate.exe").read_bytes(), b"launcher 2.0.0")
        self.assertEqual({p.name for p in area.iterdir()}, {"new", "plan.json", "FagriShotUpdate.exe"})
        self.assertEqual(self.tried[1:5] + self.tried[6:], ["-I", "-B", "-X", "utf8", "update-test"])
        self.assertEqual([s[0] for s in self.steps if s[0] in ("check", "test")], ["check", "test"])
        loaded = [s[1:] for s in self.steps if s[0] == "download"]
        self.assertEqual((loaded, loaded[-1]), (sorted(loaded), (len(server.archive),) * 2))

    def test_an_interrupted_download_continues(self):
        with self.github() as server:
            server.cuts = 4
            self.assertEqual(self.prepare(), "2.0.0")
        self.assertEqual((len(server.ranges), server.ranges[0]), (5, None))
        self.assertTrue(all(asked.startswith("bytes=") for asked in server.ranges[1:]))
        # Also after the program was closed in between.
        shutil.rmtree(self.root / ".update")
        with self.github() as server:
            part = self.root / f".update/{hashlib.sha256(server.archive).hexdigest()[:16]}.part"
            part.parent.mkdir()
            part.write_bytes(server.archive[:100])
            (part.parent / "0123456789abcdef.part").write_bytes(b"of another version")
            self.assertEqual(self.prepare(), "2.0.0")
            self.assertEqual(server.ranges, ["bytes=100-"])
        shutil.rmtree(self.root / ".update")
        with self.github() as server:
            server.cuts, server.ignore_ranges = 2, True
            self.assertEqual(self.prepare(), "2.0.0")

    def test_a_download_that_never_ends_well_stops(self):
        with self.github() as server:
            server.asset = {"size": len(server.archive) + 5}
            with self.assertRaisesRegex(ValueError, "stopped"):
                self.prepare()
            self.assertLess(len(server.ranges), 9)
        self.assertEqual(self.files(), self.before)

    def test_a_wrong_download_is_thrown_away(self):
        with self.github() as server:
            server.asset = {"digest": "sha256:" + "0" * 64}
            with self.assertRaisesRegex(ValueError, "damaged"):
                self.prepare()
            self.assertEqual(list((self.root / ".update").iterdir()), [])
            server.asset = {"size": len(server.archive) - 5}
            with self.assertRaisesRegex(ValueError, "not a complete"):
                self.prepare()
        self.assertEqual(self.files(), self.before)

    def test_a_package_has_to_be_exactly_what_its_list_says(self):
        def listed(name, data=b"x"):
            def change(files, package):
                files[name] = data
                package["files"][name] = hashlib.sha256(data).hexdigest()
            return change
        cases = {"changed file": lambda f, p: f.update({"docs/a.md": b"other"}), "missing file": lambda f, p: f.pop("docs/a.md"), "extra file": lambda f, p: f.update({"more.txt": b""}),
                 "outside": listed("../outside.txt"), "absolute": listed("/x.txt"), "drive": listed("C:/x.txt"), "backslash": listed("a\\b.txt"), "device": listed("docs/NUL"), "dot": listed("docs/a."),
                 "twice": listed("DOCS/A.MD"), "no launcher": lambda f, p: (f.pop("FagriShotLauncher.exe"), p["files"].pop("FagriShotLauncher.exe")),
                 "other product": lambda f, p: p.update(product="Other"), "draft": lambda f, p: p.update(draft=True), "other version": lambda f, p: p.update(version="3.0.0"), "no list": lambda f, p: p.update(files=[])}
        for name, change in cases.items():
            with self.subTest(name):
                self.refused("not a complete FagriShot package", package("2.0.0", change))
                self.assertFalse((self.root.parent / "outside.txt").exists())
        self.refused("not a complete", b"PK no archive at all")
        self.refused("installed by hand once", package("2.0.0", update=2))

    def test_a_version_that_does_not_start_is_not_installed(self):
        for answer in ("", '{"version": "1.0.0"}', "[]"):
            with self.subTest(answer), self.github():
                self.answer = answer
                with self.assertRaisesRegex(ValueError, "does not start on this PC"):
                    self.prepare()
        self.assertEqual(self.files(), self.before)
        with self.github(), patch.object(updates, "try_out", lambda new, version: (new / "docs/a.md").unlink()), self.assertRaisesRegex(ValueError, "virus scanner"):
            self.prepare()

    def test_reasons_not_to_start(self):
        with self.github() as server:
            with self.assertRaisesRegex(ValueError, "already have the newest version, 2.0.0"):
                self.prepare("2.0.0")
            with build_lock(self.private / "build.lock"), self.assertRaisesRegex(ValueError, "Close the game"):
                self.prepare()
            with patch.object(updates.shutil, "disk_usage", return_value=shutil._ntuple_diskusage(10**12, 10**12, 5 * 10**6)), self.assertRaisesRegex(ValueError, "free space on"):
                self.prepare()
            with patch.object(Path, "mkdir", side_effect=PermissionError(13, "denied")), self.assertRaisesRegex(ValueError, "cannot write to its own folder"):
                updates.own_area(self.root)
            self.write("added/mine.txt", b"player")
            with self.assertRaisesRegex(ValueError, "something of your own named added"):
                self.prepare()
            self.assertEqual((self.root / "added/mine.txt").read_bytes(), b"player")
            shutil.rmtree(self.root / "added")
            self.write("player-package.json", b"{}")
            with self.assertRaisesRegex(ValueError, "own files is damaged"):
                self.prepare()
            self.assertTrue(server.ranges)

    def test_what_is_ready_is_not_downloaded_again(self):
        with self.github() as server:
            self.prepare()
            self.assertEqual((self.prepare(), len(server.ranges)), ("2.0.0", 1))
            # Unless it has changed since.
            (self.root / ".update/new/docs/a.md").write_bytes(b"damaged")
            self.assertEqual((self.prepare(), len(server.ranges)), ("2.0.0", 2))
            self.assertEqual((self.root / ".update/new/docs/a.md").read_bytes(), b"a 2.0.0")
            (self.root / ".update/FagriShotUpdate.exe").write_bytes(b"damaged")
            self.assertEqual((self.prepare(), len(server.ranges)), ("2.0.0", 2))
            self.assertEqual((self.root / ".update/FagriShotUpdate.exe").read_bytes(), b"launcher 2.0.0")
            # What the launcher moves is worked out anew.
            self.write("FagriShotLauncher.exe", b"extracted once more")
            self.write("added/mine.txt", b"player")
            with self.assertRaisesRegex(ValueError, "something of your own named added"):
                self.prepare()
            shutil.rmtree(self.root / "added")
            self.assertEqual((self.prepare(), len(server.ranges)), ("2.0.0", 2))
            self.assertEqual(json.loads((self.root / ".update/plan.json").read_bytes())["launcher"][0], updates.mark(self.root / "FagriShotLauncher.exe"))
            self.write("FagriShotLauncher.exe", b"launcher 1.0.0")
        # The file of the release was exchanged for another one with the same number.
        with self.github(package("2.0.0", lambda files, extra: extra.update(note="second try"))) as server:
            self.assertEqual((self.prepare(), len(server.ranges)), ("2.0.0", 1))
            self.assertIn(b"second try", (self.root / ".update/new/player-package.json").read_bytes())
        # The next version right after this one, before the window has tidied up.
        self.exchange()
        with self.github(package("2.1.0"), tag="fagrishot-v2.1.0"):
            self.answer = '{"version": "2.1.0"}'
            self.assertEqual(self.prepare("2.0.0"), "2.1.0")
        self.assertFalse((self.root / ".update/old").exists())

    # ---- afterwards

    def test_the_players_files_come_back_and_nothing_else_stays(self):
        self.write("docs/mine.txt", b"mine")
        self.write("docs/sub/notes.txt", b"notes")
        self.write("added2.txt", b"beside")
        self.write("tools/python/__pycache__/x.pyc", b"made by Python")
        self.write("fagrishot/__pycache__/x.pyc", b"made by Python")
        self.write("docs/b.md", b"my own b")
        elsewhere = self.root.parent / "elsewhere"
        elsewhere.mkdir()
        (elsewhere / "far.txt").write_bytes(b"far")
        _winapi.CreateJunction(str(elsewhere), str(self.root / "tools/linked"))
        def brings_b(files, package):
            files["docs/b.md"] = b"b of the package"
            package["files"]["docs/b.md"] = hashlib.sha256(b"b of the package").hexdigest()
        with self.github(package("2.0.0", brings_b)):
            self.prepare()
        self.exchange()
        self.assertEqual(updates.finish(self.root, self.private), {"updated": "2.0.0", "previous": "1.0.0", "kept": "kept-from-1.0.0"})
        after = self.files()
        self.assertTrue((self.root / ".update/old/docs/a.md").exists())
        self.assertEqual(updates.finish(self.root, self.private), {})
        self.assertEqual(self.files(), after)
        for name, data in {"docs/mine.txt": b"mine", "docs/sub/notes.txt": b"notes", "added2.txt": b"beside", "docs/b.md": b"b of the package", "kept-from-1.0.0/docs/b.md": b"my own b",
                           "docs/a.md": b"a 2.0.0", "exefs/main": b"game", "upscalers/streamline/sl.dlss.dll": b"nvidia", "FagriShotLauncher.exe": b"launcher 2.0.0"}.items():
            self.assertEqual(after.get(name), data, name)
        self.assertFalse(any("__pycache__" in name for name in after))
        self.assertTrue((self.root / "tools/linked").is_junction())
        self.assertEqual((elsewhere / "far.txt").read_bytes(), b"far")
        self.assertFalse((self.root / ".update").exists())
        self.assertEqual(updates.finish(self.root, self.private), {})

    def test_files_of_the_package_that_the_player_changed_are_kept(self):
        self.write("docs/a.md", b"my notes in it")
        self.write("tools/python/python.exe", b"nobody edits this")
        self.write("kept-from-1.0.0/docs/a.md", b"from the last time")
        with self.github():
            self.prepare()
        self.exchange()
        self.assertEqual(updates.finish(self.root, self.private)["kept"], "kept-from-1.0.0-2")
        self.assertEqual(updates.finish(self.root, self.private), {})
        after = self.files()
        self.assertEqual({name: data for name, data in after.items() if "kept" in name}, {"kept-from-1.0.0/docs/a.md": b"from the last time", "kept-from-1.0.0-2/docs/a.md": b"my notes in it"})
        self.assertEqual(after["docs/a.md"], b"a 2.0.0")
        self.assertFalse((self.root / ".update").exists())

    def test_a_ready_update_that_lost_a_part_does_not_block_the_next_one(self):
        for lost in ("new/FagriShotLauncher.exe", "FagriShotUpdate.exe"):       # A virus scanner may remove the launcher before anything is exchanged.
            with self.subTest(lost), self.github() as server:
                self.prepare()
                (self.root / ".update" / lost).unlink()
                (self.root / ".update/failed.txt").write_text("The update was interrupted.", "utf-8")
                self.assertEqual(updates.finish(self.root, self.private), {"failed": "The update was interrupted."})
                self.assertFalse((self.root / ".update").exists())
                self.assertEqual(self.files(), self.before)
                self.assertEqual((self.prepare(), len(server.ranges)), ("2.0.0", 2))
                shutil.rmtree(self.root / ".update")

    def test_half_an_exchange_never_counts_as_an_update(self):
        with self.github():
            self.prepare()
        area = self.root / ".update"
        (area / "old").mkdir()
        (self.root / "docs").rename(area / "old/docs")
        (area / "new/docs").rename(self.root / "docs")
        (area / "new/FagriShotLauncher.exe").unlink()
        before = sorted(p.relative_to(self.root).as_posix() for p in self.root.rglob("*"))
        self.assertEqual(updates.finish(self.root, self.private), {})
        self.assertEqual(sorted(p.relative_to(self.root).as_posix() for p in self.root.rglob("*")), before)
        # Also not if the launcher in the player's folder has gone.
        (self.root / "FagriShotLauncher.exe").unlink()
        self.assertEqual(updates.finish(self.root, self.private), {})
        self.assertTrue((area / "old/docs/a.md").exists())
        # The player has extracted another version over it. It is complete, and nothing of the old one goes back.
        self.write("FagriShotLauncher.exe", b"launcher 3.0.0")
        self.write("docs/a.md", b"a 3.0.0")
        (area / "old/docs/mine.txt").write_bytes(b"mine")
        (self.root / "player-package.json").rename(area / "old/player-package.json")
        self.assertEqual(updates.finish(self.root, self.private), {})
        self.assertFalse(area.exists())
        self.assertEqual((self.files()["docs/a.md"], self.files()["docs/mine.txt"]), (b"a 3.0.0", b"mine"))

    def test_an_empty_folder_of_an_undone_update_is_no_obstacle(self):
        with self.github() as server:
            self.prepare()
            (self.root / ".update/old").mkdir()
            self.assertEqual((self.prepare(), len(server.ranges)), ("2.0.0", 1))
        self.assertFalse((self.root / ".update/old").exists())

    def test_two_versions_with_the_same_launcher(self):
        same = lambda files, extra: (files.update({"FagriShotLauncher.exe": b"launcher 1.0.0"}), extra["files"].update({"FagriShotLauncher.exe": hashlib.sha256(b"launcher 1.0.0").hexdigest()}))
        with self.github(package("2.0.0", same)):
            self.prepare()
        (self.root / ".update/old").mkdir()
        self.assertEqual(updates.finish(self.root, self.private), {})
        self.assertTrue((self.root / ".update/new/docs").exists())
        (self.root / ".update/old").rmdir()
        self.exchange()
        self.assertEqual(updates.finish(self.root, self.private)["updated"], "2.0.0")

    def test_a_file_in_use_is_removed_at_a_later_start(self):
        self.write("docs/mine.txt", b"mine")
        with self.github():
            self.prepare()
        self.exchange()
        self.assertEqual(updates.finish(self.root, self.private)["updated"], "2.0.0")
        with patch.object(updates.time, "sleep"), (self.root / ".update/old/docs/a.md").open("rb"):
            self.assertEqual(updates.finish(self.root, self.private), {})
            self.assertTrue((self.root / ".update/plan.json").exists())
            self.assertEqual(updates.finish(self.root, self.private), {})          # Told once.
        self.assertEqual(updates.finish(self.root, self.private), {})
        self.assertFalse((self.root / ".update").exists())
        self.assertEqual((self.root / "docs/mine.txt").read_bytes(), b"mine")

    def test_a_file_that_cannot_be_moved_is_never_deleted(self):
        self.write("docs/mine.txt", b"mine")
        with self.github():
            self.prepare()
        self.exchange()
        with patch.object(updates.os, "rename", side_effect=PermissionError(13, "in use")):
            self.assertEqual(updates.finish(self.root, self.private)["updated"], "2.0.0")
            self.assertEqual(updates.finish(self.root, self.private), {})
        self.assertEqual((self.root / ".update/old/docs/mine.txt").read_bytes(), b"mine")
        self.assertEqual(updates.finish(self.root, self.private), {})
        self.assertEqual((self.root / "docs/mine.txt").read_bytes(), b"mine")
        self.assertFalse((self.root / ".update").exists())

    def test_what_is_ready_or_interrupted_is_left_alone(self):
        self.assertEqual(updates.finish(self.root, self.private), {})
        with self.github():
            self.prepare()
        (self.root / ".update/failed.txt").write_text("Close the game.", "utf-8")
        self.assertEqual(updates.finish(self.root, self.private), {"failed": "Close the game."})
        self.assertEqual(updates.finish(self.root, self.private), {})
        self.assertTrue((self.root / ".update/new/FagriShotLauncher.exe").exists())
        self.write(".update/old/docs/a.md", b"a 1.0.0")
        self.assertEqual(updates.finish(self.root, self.private), {})
        with self.github(), self.assertRaisesRegex(ValueError, "has not been finished"):
            self.prepare()
        shutil.rmtree(self.root / ".update")
        self.write(".update/0123456789abcdef.part", b"half")
        self.write(".update/new/x", b"left over")
        self.assertEqual(updates.finish(self.root, self.private), {})
        self.assertEqual([p.name for p in (self.root / ".update").iterdir()], ["0123456789abcdef.part"])

    # ---- between versions

    def test_the_next_version_can_be_asked_whether_it_works(self):
        with tempfile.TemporaryDirectory() as local:
            run = subprocess.run([sys.executable, "-B", "-X", "utf8", ROOT / "scripts/fagrishot.py", "update-test"], capture_output=True, text=True, env={**os.environ, "LOCALAPPDATA": local})
            self.assertEqual((run.returncode, json.loads(run.stdout or "null")), (0, {"version": VERSION}), run.stderr)
            self.assertEqual(os.listdir(local), [])

    def test_every_part_has_the_same_version(self):
        launcher, versions = ROOT / "launcher", {}
        for name in ("package.json", "package-lock.json", "src-tauri/tauri.conf.json"):
            versions[name] = json.loads((launcher / name).read_text("utf-8"))["version"]
        versions["package-lock.json, packages"] = json.loads((launcher / "package-lock.json").read_text("utf-8"))["packages"][""]["version"]
        versions["Cargo.toml"] = tomllib.loads((launcher / "src-tauri/Cargo.toml").read_text("utf-8"))["package"]["version"]
        versions["Cargo.lock"] = next(p["version"] for p in tomllib.loads((launcher / "src-tauri/Cargo.lock").read_text("utf-8"))["package"] if p["name"] == "fagrishot")
        self.assertEqual(versions, dict.fromkeys(versions, VERSION))

    def test_progress_is_told_line_by_line(self):
        out = io.StringIO()
        with contextlib.redirect_stderr(out):
            updates.report("download", 0, 900)
            for done in range(1, 900):
                updates.report("download", done, 900)
            updates.report("download", 900, 900)
        lines = out.getvalue().splitlines()
        self.assertEqual((lines[0], lines[-1]), ("[update] download 0 900", "[update] download 900 900"))
        self.assertLess(len(lines), 10)


if __name__ == "__main__":
    unittest.main()
