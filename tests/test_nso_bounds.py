# SPDX-License-Identifier: GPL-3.0-or-later
"""Static fixtures for the shared Python NSO resource boundary."""
import hashlib
import importlib.util
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / 'recomp'))

from nxrecomp import nso  # noqa: E402
from nxrecomp.image import Image  # noqa: E402
from tools.nso import nso_unpack  # noqa: E402
from tools.shaders.ampere import extract_corpus  # noqa: E402


def plain_nso():
    payloads = (b'text', b'read-only', b'data')
    header = bytearray(nso.NSO_HEADER_SIZE)
    header[:4] = b'NSO0'
    body = bytearray()
    for i, payload in enumerate(payloads):
        file_offset = len(header) + len(body)
        memory_offset = i * 0x1000
        struct.pack_into('<III', header, 0x10 + i * 0x10, file_offset, memory_offset, len(payload))
        struct.pack_into('<I', header, 0x60 + i * 4, len(payload))
        header[0xA0 + i * 0x20:0xC0 + i * 0x20] = hashlib.sha256(payload).digest()
        body += payload
    return bytes(header + body), payloads


def module():
    """A small module with every table the recompiler reads. The dynamic section is the last thing in the image."""
    text = struct.pack('<II4s4i', 0, 8, b'MOD0', 0x2010 - 8, 0x2100, 0x2140, 0x1100 - 8) + bytes(0x40 - 28) + struct.pack('<I', 0xd65f03c0) * 4
    names = b'\0start\0'
    symbols = bytes(24) + struct.pack('<IBBHQQ', 1, 0x12, 0, 1, 0x40, 16)
    ro = bytearray(0x120)
    struct.pack_into('<5I', ro, 0, 1, 2, 1, 0, 0)                                   # symbol hash table: two symbols
    ro[0x40:0x40 + len(symbols)] = symbols
    ro[0x80:0x80 + len(names)] = names
    struct.pack_into('<QQq', ro, 0xc0, 0x2000, 0x403, 0x40)                         # a pointer to the function
    struct.pack_into('<4BiIii', ro, 0x100, 1, 0x1b, 3, 0x3b, 0x10, 1, 0x40 - 0x1100, 0x10)
    tags = ((4, 0x1000), (5, 0x1080), (6, 0x1040), (7, 0x10c0), (8, 24), (10, len(names)), (0, 0))
    data = bytes(16) + b''.join(struct.pack('<qQ', *tag) for tag in tags)
    header = bytearray(nso.NSO_HEADER_SIZE)
    header[:4] = b'NSO0'
    struct.pack_into('<I', header, 0x3c, 0x100)
    body = b''
    for i, (at, part) in enumerate(((0, text), (0x1000, bytes(ro)), (0x2000, data))):
        struct.pack_into('<III', header, 0x10 + i * 0x10, len(header) + len(body), at, len(part))
        header[0xA0 + i * 0x20:0xC0 + i * 0x20] = hashlib.sha256(part).digest()
        body += part
    return bytes(header) + body


class NsoBoundsTests(unittest.TestCase):
    def test_every_table_of_a_module_is_read(self):
        blob, base = module(), 0x7100000000
        direct = Image.from_nso(blob, base)
        self.assertEqual((direct.mod0, direct.nsym, direct.bss, direct.meta['dynamic']), (8, 2, (0x2100, 0x40), 0x2010))
        self.assertEqual(len(direct.mem), 0x2010 + 7 * 16)                           # nothing follows the end of the dynamic section
        self.assertEqual(direct.symbols()[1], ('start', 2, 1, 1, 0x40, 16))
        self.assertEqual(direct.relocs(), [(0x2000, 0x403, 0x40)])
        self.assertEqual(direct.ptr_at(0x2000), base + 0x40)
        self.assertEqual(direct.eh_frame_hdr(), (0x1114, [(0x40, 0x1110)]))
        with tempfile.TemporaryDirectory() as folder:
            elf = Path(folder) / 'module.elf'
            data, meta = nso.nso_to_elf(blob)
            elf.write_bytes(data)
            converted = Image.from_nx_elf(elf, base)
        self.assertEqual((meta['mod0'], meta['nsym'], meta['dynamic']), (8, 2, 0x2010))
        for field in ('mem', 'dt', 'nsym', 'mod0', 'eh_hdr', 'bss', 'text'):
            self.assertEqual(getattr(converted, field), getattr(direct, field), field)
        self.assertEqual(converted.symbols(), direct.symbols())

    def test_a_read_ends_with_the_image(self):
        self.assertEqual(nso.read_at('<I', b'\1\0\0\0\2\0\0\0', 4, 'table'), (2,))
        for offset in (5, 8, -1):
            with self.subTest(offset=offset), self.assertRaisesRegex(ValueError, 'NSO table is outside the image'):
                nso.read_at('<I', bytes(8), offset, 'table')

    def test_valid_plain_segments_are_preserved(self):
        blob, payloads = plain_nso()
        info = nso.nso_info(blob)
        self.assertEqual([segment['data'] for segment in info['segments']], list(payloads))
        self.assertEqual(nso_unpack.unpack(blob)[0], blob)
        image = extract_corpus.nso_image(blob)
        self.assertEqual([image[i * 0x1000:i * 0x1000 + len(p)] for i, p in enumerate(payloads)], list(payloads))

    def test_oversize_segment_is_rejected_everywhere(self):
        blob, _ = plain_nso()
        hostile = bytearray(blob)
        struct.pack_into('<I', hostile, 0x18, nso.MAX_NSO_SEGMENT_SIZE + 1)
        for consume in (nso.nso_info, lambda data: nso_unpack.unpack(data)[0], extract_corpus.nso_image):
            with self.subTest(consumer=consume):
                with self.assertRaisesRegex(ValueError, 'segment 0 size .* exceeds the limit'):
                    consume(hostile)

    def test_sparse_and_overlapping_layouts_are_rejected(self):
        blob, _ = plain_nso()
        sparse = bytearray(blob)
        struct.pack_into('<I', sparse, 0x34, 0x1000 + len(b'read-only') + nso.MAX_NSO_SEGMENT_GAP + 1)
        with self.assertRaisesRegex(ValueError, 'segment 2 gap .* exceeds the limit'):
            nso.nso_layout(sparse)
        overlap = bytearray(blob)
        struct.pack_into('<I', overlap, 0x24, 2)
        with self.assertRaisesRegex(ValueError, 'overlap or are out of order'):
            nso.nso_layout(overlap)

    def test_file_extents_and_bss_are_bounded(self):
        blob, _ = plain_nso()
        outside = bytearray(blob)
        struct.pack_into('<I', outside, 0x10, len(blob))
        with self.assertRaisesRegex(ValueError, 'segment 0 is outside the file'):
            nso.nso_layout(outside)
        overlap = bytearray(blob)
        struct.pack_into('<I', overlap, 0x20, nso.NSO_HEADER_SIZE)
        with self.assertRaisesRegex(ValueError, 'segments overlap in the file'):
            nso.nso_layout(overlap)
        excessive_bss = bytearray(blob)
        struct.pack_into('<I', excessive_bss, 0x3C, nso.MAX_NSO_IMAGE_SIZE)
        with self.assertRaisesRegex(ValueError, 'image and BSS span .* exceeds the limit'):
            nso.nso_layout(excessive_bss)

    @unittest.skipUnless(importlib.util.find_spec('zbic') and importlib.util.find_spec('zstandard'),
                         'requires the ZBIC and Zstandard packages')
    def test_zbic_frames_round_trip_and_check_size_before_decoding(self):
        import zbic

        for size in (15, 300, 70000):
            with self.subTest(size=size):
                payload = b'x' * size
                frame = zbic.compress(payload)
                self.assertEqual(nso_unpack._decompress(frame, size, True), payload)
                with mock.patch.object(zbic, 'decompress') as decoder:
                    with self.assertRaisesRegex(ValueError, f'frame declares {size} bytes'):
                        nso_unpack._decompress(frame, size - 1, True)
                    decoder.assert_not_called()


if __name__ == '__main__':
    unittest.main()
