import hashlib
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch
import zlib

from tools import coredump


def sample(prefix):
    version = 0x000D0102
    name = b"ESP_CORE_DUMP_INFO\0"
    ident = struct.pack("<I64s", version, prefix.encode())
    note = struct.pack("<III", len(name), len(ident), 8266) + name.ljust(20, b"\0") + ident
    elf = bytearray(84)
    elf[:6] = b"\x7fELF\x01\x01"
    struct.pack_into("<I", elf, 28, 52)
    struct.pack_into("<HH", elf, 42, 32, 1)
    struct.pack_into("<5I", elf, 52, 4, 84, 0, 0, len(note))
    raw = struct.pack("<6I", 28 + len(elf) + len(note), version, 0, 0, 0, 0) + elf + note
    return raw + struct.pack("<I", zlib.crc32(raw))


class CoredumpTest(unittest.TestCase):
    def test_dump_validation_and_symbol_selection(self):
        symbols = b"fixture ELF"
        sha = hashlib.sha256(symbols).hexdigest()
        raw = sample(sha[:9])
        coredump.validate(raw)
        self.assertEqual(coredump.elf_prefix(raw), sha[:9])
        for damaged in [raw[:-1], raw + b"\0", raw[:-1] + bytes([raw[-1] ^ 1])]:
            with self.assertRaises(ValueError):
                coredump.validate(damaged)
        with tempfile.TemporaryDirectory() as folder:
            archive = Path(folder)
            original = archive / (sha + ".elf")
            original.write_bytes(symbols)
            self.assertEqual(coredump.matching_elf(sha[:9], archive), original)
            original.write_bytes(b"wrong contents")
            self.assertIsNone(coredump.matching_elf(sha[:9], archive))
            original.write_bytes(symbols)
            (archive / (sha[:9] + "0" * 55 + ".elf")).touch()
            self.assertIsNone(coredump.matching_elf(sha[:9], archive))

    def test_sign_only_the_dump_challenge(self):
        nonce = "ab" * 16
        with patch.object(coredump.ota, "request", return_value={"family": coredump.ota.FAMILY, "nonce": nonce}), \
                patch.object(coredump.ota, "signature_hex", return_value="signature") as sign:
            self.assertEqual(coredump.read_headers("example.local"), {"X-Coredump-Signature": "signature"})
            sign.assert_called_once_with(coredump.ota.KEY, f"{coredump.ota.FAMILY}\nread-coredump-v1\n{nonce}\n".encode())
        with patch.object(coredump.ota, "request", return_value={"family": "other", "nonce": nonce}), \
                patch.object(coredump.ota, "signature_hex") as sign, self.assertRaises(ValueError):
            coredump.read_headers("example.local")
        sign.assert_not_called()
