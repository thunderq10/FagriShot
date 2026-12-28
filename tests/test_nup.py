# SPDX-License-Identifier: GPL-3.0-or-later
"""The shader extraction reads the RomFS of a .nup package. What it finds has to be what the same files in a folder give."""
from pathlib import Path
import struct
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from tools.shaders.ampere import extract_corpus  # noqa: E402

NO_FOLDER = 0xFFFFFFFF


def package(trees):
    """A .nup of [(kind, version, {path: bytes})], laid out as its reference packer does: one record for every folder, with a range of the
    children array of its own, and every folder of a package below its root. A tree here is the RomFS of its package."""
    folders, files, children, pool, blob, roms = [], [], [], bytearray(), bytearray(), []

    def text(name):
        raw = name.encode("utf-8")
        pool.extend(raw)
        return len(pool) - len(raw), len(raw)

    def add(name, content):
        number = len(folders)
        folders.append(None)
        first = len(children)
        children.extend([None] * len(content))
        folders[number] = (*text(name), first, len(content))
        for slot, (child, value) in enumerate(sorted(content.items()), first):
            if isinstance(value, dict):
                children[slot] = add(child, value)
            else:
                children[slot] = ("file", len(files))
                files.append((*text(child), len(value), len(blob)))
                blob.extend(value)
        return number

    for _, _, tree in trees:
        nested = {}
        for path, data in tree.items():
            *above, name = path.split("/")
            folder = nested
            for part in above:
                folder = folder.setdefault(part, {})
            folder[name] = data
        roms.append(add("romfs", nested))
    children = [c if isinstance(c, int) else len(folders) + c[1] for c in children]
    size = 0x30 + 0x40 * len(trees) + 0x18 * len(folders) + 0x50 * len(files) + 4 * len(children)
    data_at = 0x80 + size + len(pool)
    toc = bytearray(struct.pack("<4sI4Q", b"TOC\1", len(trees), len(folders), len(files), size, len(pool)).ljust(0x30, b"\0"))
    for (kind, version, _), rom in zip(trees, roms):
        toc += struct.pack("<Q4IB", 1, rom, NO_FOLDER, rom, version, kind).ljust(0x40, b"\0")
    for folder in folders:
        toc += struct.pack("<4I", *folder).ljust(0x18, b"\0")
    for offset, length, count, at in files:
        toc += struct.pack("<2I3Q", offset, length, count, data_at + at, count).ljust(0x50, b"\0")
    toc += struct.pack(f"<{len(children)}I", *children) + pool
    head = bytearray(0x80)
    struct.pack_into("<4s", head, 0, b"NUP\1")
    struct.pack_into("<QQ", head, 0x08, 0x80, len(toc))
    struct.pack_into("<Q", head, 0x40, data_at + len(blob))
    return bytes(head + toc + blob)


class NupTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.path = Path(temp.name) / "game.nup"

    def found(self, trees):
        data = package(trees)
        self.path.write_bytes(data)
        return {name: data[offset:offset + size] for name, offset, size, _ in extract_corpus.nup_romfs_entries(str(self.path))}

    def test_every_shader_file_is_found_wherever_it_lies(self):
        tree = {"top.bfsha": b"1", "readme.txt": b"2", "layout/menu.arc.zst": b"3", "layout/menu/title.sarc": b"4", "layout/menu/font.bin": b"5",
                "effect/" + "/".join("abcdefgh") + "/fire.ptcl": b"6", "صور/x.bnsh": b"7", "n" * 255 + "/long.bfsha": b"8"}
        shaders = {name: data for name, data in tree.items() if name.removesuffix(".zst").endswith(extract_corpus.BNSH_FILES)}
        self.assertEqual(len(shaders), 6)
        # One package alone: its folders use every entry of the children array.
        self.assertEqual(self.found([(1, 131072, tree)]), shaders)

    def test_a_broad_and_a_deep_package(self):
        broad = {f"{a:02}/{b:02}/{c}.bfsha": f"{a} {b} {c}".encode() for a in range(20) for b in range(20) for c in range(5)}
        self.assertEqual(self.found([(1, 1, broad)]), broad)
        deep = {"/".join(["d"] * n + ["x.bfsha"]): str(n).encode() for n in (0, 1, 33, 64)}
        self.assertEqual(self.found([(1, 1, deep)]), deep)

    def test_the_newest_update_is_read_else_the_base_game(self):
        base, old, new = {"x.bfsha": b"base"}, {"x.bfsha": b"old"}, {"x.bfsha": b"new"}
        self.assertEqual(self.found([(0, 0, base), (1, 131072, new), (1, 65536, old)]), new)
        self.assertEqual(self.found([(2, 0, {"y.bfsha": b"add-on"}), (0, 0, base)]), base)
        self.assertEqual(self.found([(2, 0, {"y.bfsha": b"add-on"})]), {})


if __name__ == "__main__":
    unittest.main()
