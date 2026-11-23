import contextlib
import hashlib
import io
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from tools import ota


class OtaTest(unittest.TestCase):
    def test_verified_upload_and_slot_switch(self):
        family = ota.FAMILY
        with tempfile.TemporaryDirectory() as folder:
            key = Path(folder) / "ota.pem"
            subprocess.run(["openssl", "genpkey", "-algorithm", "EC", "-pkeyopt",
                            "ec_paramgen_curve:P-256", "-out", str(key)], check=True)
            public = ota.public_key(key)
            verifier = Path(folder) / "public.pem"
            verifier.write_bytes(public)
            image = bytearray(288)
            image[0] = 0xe9
            image[12] = 13
            image[32:36] = bytes.fromhex("3254cdab")
            image[176:208] = bytes(range(32))
            image.extend(family.encode() + public)
            binary = Path(folder) / "build/firmware-matter/ergomotion_matter.ino.bin"
            binary.parent.mkdir(parents=True)
            binary.write_bytes(image)
            before = dict(nonce="ab" * 16, capacity=1310720, slot="app0")
            after = dict(slot="app1", elf=bytes(range(32)).hex())

            def install(host, method, body, headers, timeout):
                self.assertEqual(method, "POST")
                digest = hashlib.sha256(body).hexdigest()
                self.assertEqual(headers["X-OTA-SHA256"], digest)
                signature = Path(folder) / "sig.der"
                signature.write_bytes(bytes.fromhex(headers["X-OTA-Signature"]))
                manifest = f"{family}\n{before['nonce']}\n{len(body)}\n{digest}\n".encode()
                for data, valid in [(manifest, True), (manifest + b"x", False)]:
                    result = subprocess.run(["openssl", "dgst", "-sha256", "-verify", str(verifier),
                                             "-signature", str(signature)], input=data, capture_output=True)
                    self.assertEqual(result.returncode == 0, valid)
                # Reboot before the final response must still be verifiable.
                raise ConnectionResetError("restart")

            with patch.object(ota, "KEY", key), patch.object(ota, "IMAGE", binary), \
                    patch.object(ota, "status", side_effect=[before, after]), \
                    patch.object(ota, "request", side_effect=install), patch.object(ota.time, "sleep"), \
                    contextlib.redirect_stdout(io.StringIO()):
                ota.upload("example.local")

            # A successful POST alone does not prove the new Matter image booted.
            with patch.object(ota, "KEY", key), patch.object(ota, "IMAGE", binary), \
                    patch.object(ota, "status", side_effect=[before, OSError("offline")]), \
                    patch.object(ota, "request", return_value={"restarting": True}), \
                    patch.object(ota.time, "monotonic", side_effect=[0, 1, 61]), \
                    patch.object(ota.time, "sleep"), contextlib.redirect_stdout(io.StringIO()), \
                    self.assertRaisesRegex(ValueError, "не подтверждён"):
                ota.upload("example.local")

            binary.write_bytes(b"wrong")
            with patch.object(ota, "IMAGE", binary), patch.object(ota, "status", return_value=before), \
                    patch.object(ota, "request") as send, self.assertRaises(ValueError):
                ota.upload("example.local")
            send.assert_not_called()


if __name__ == "__main__":
    unittest.main()
