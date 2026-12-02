import importlib.util
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('patcher', ROOT / 'tools/patch_assembled_xnu.py')
patcher = importlib.util.module_from_spec(spec)
spec.loader.exec_module(patcher)


class PatchTests(unittest.TestCase):
    def setUp(self):
        patcher.failures.clear()
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.path = Path(self.tmp.name) / 'source.c'

    def test_rerun_does_not_duplicate_hook(self):
        self.path.write_text('before TARGET after')
        for _ in range(2):
            self.assertTrue(patcher.patch_file(self.path, 'TARGET', 'TARGET HOOK', 'hook'))
        self.assertEqual(self.path.read_text(), 'before TARGET HOOK after')

    def test_ambiguous_target_fails_without_modification(self):
        self.path.write_text('TARGET TARGET')
        self.assertFalse(patcher.patch_file(self.path, 'TARGET', 'HOOK', 'hook'))
        self.assertEqual(self.path.read_text(), 'TARGET TARGET')
        self.assertEqual(patcher.failures, ['hook'])


class PayloadTests(unittest.TestCase):
    def test_invalid_payload_length_is_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            image = bytearray(64)
            image[0x38:0x3c] = b'ARM\x64'
            (d / 'ub').write_bytes(image)
            (d / 'loader').write_bytes(b'MZ')
            (d / 'dtb').write_bytes(b'dtb')
            (d / 'payload').write_bytes(b'XNUP' + struct.pack('<I', 50) + b'x')
            result = subprocess.run([sys.executable, str(ROOT / 'tools/pack_sargo_boot.py'),
                '--u-boot', str(d / 'ub'), '--loader', str(d / 'loader'), '--dtb', str(d / 'dtb'),
                '--payload', str(d / 'payload'), '--no-lz4', '-o', str(d / 'boot.img')],
                capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('invalid XNUP length', result.stderr)
            self.assertFalse((d / 'boot.img').exists())

class BootImageTests(unittest.TestCase):
    def test_v2_header_offsets_hash_and_hkub_crc(self):
        import hashlib
        import zlib
        spec = importlib.util.spec_from_file_location('packer', ROOT / 'tools/pack_sargo_boot.py')
        packer = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(packer)
        entries = [('payload', b'XNUP\0\0\0\0'), ('loader', b'MZexample'), ('dtb', b'tree')]
        ramdisk = packer.hkub(entries)
        kernel, dtb = b'kernel-data', b'device-tree'
        image = packer.boot_image_v2(kernel, ramdisk, dtb)
        self.assertEqual(image[:8], b'ANDROID!')
        fields = struct.unpack_from('<10I', image, 8)
        self.assertEqual((fields[0], fields[2], fields[7], fields[8]), (len(kernel), len(ramdisk), 4096, 2))
        offset = 4096
        self.assertEqual(image[offset:offset + len(kernel)], kernel)
        offset += (len(kernel) + 4095) & ~4095
        self.assertEqual(image[offset:offset + len(ramdisk)], ramdisk)
        offset += (len(ramdisk) + 4095) & ~4095
        self.assertEqual(image[offset:offset + len(dtb)], dtb)
        digest = hashlib.sha1()
        for part in (kernel, ramdisk, b'', b'', dtb):
            digest.update(part)
            digest.update(struct.pack('<I', len(part)))
        self.assertEqual(image[576:596], digest.digest())
        self.assertEqual(struct.unpack_from('<4sIII', ramdisk), (b'HKUB', 1, 3, 112))
        for i, (name, data) in enumerate(entries):
            raw_name, start, length, crc, reserved = struct.unpack_from('<16sIIII', ramdisk, 16 + i * 32)
            self.assertEqual(raw_name.split(b'\0')[0].decode(), name)
            self.assertEqual(start % 4096, 0)
            self.assertEqual(ramdisk[start:start + length], data)
            self.assertEqual(crc, zlib.crc32(data))
            self.assertEqual(reserved, 0)


if __name__ == '__main__':
    unittest.main()
