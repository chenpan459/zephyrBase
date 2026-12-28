#!/usr/bin/env python3
"""真实 imgtool 签名与 C 验证器互操作，不使用生产私钥。"""
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec

APP = Path(__file__).resolve().parents[1]
TOOL = APP / "tools/ota_package.py"
VALIDATOR = Path(sys.argv.pop(1)) if len(sys.argv) > 1 else None
PERSISTENCE = Path(sys.argv.pop(1)) if len(sys.argv) > 1 else None


class PackageTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix="ecat-ota-test-")
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        key = ec.generate_private_key(ec.SECP256R1())
        self.key = self.root / "test-only.pem"
        self.key.write_bytes(key.private_bytes(serialization.Encoding.PEM,
                            serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
        self.raw = self.root / "zephyr.bin"
        self.raw.write_bytes(bytes(512) + bytes(range(256)) * 3)
        self.image = self.root / "app.signed.bin"
        self.header = self.root / "ota_trust.h"
        self.der = self.root / "public.der"

    def signing_command(self):
        return [sys.executable, str(TOOL), "sign", "--input", str(self.raw),
                "--key", str(self.key), "--output", str(self.image),
                "--trust-header", str(self.header), "--public-der", str(self.der),
                "--version", "1.2.3+4", "--vendor", "0x1234", "--product", "0x5678",
                "--hardware", "1", "--min-boot", "1", "--counter", "1", "--parameter-abi", "1"]

    def run_ok(self, command):
        result = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result

    def test_imgtool_and_c_interoperability(self):
        self.run_ok(self.signing_command())
        self.assertIsNotNone(VALIDATOR)
        self.run_ok([str(VALIDATOR), str(self.image), str(self.der)])
        self.run_ok([sys.executable, str(APP.parent / "bootloader/mcuboot/scripts/imgtool.py"),
                     "verify", "-k", str(self.key), str(self.image)])
        header = self.header.read_text()
        self.assertIn(".vendor = 4660U", header)
        self.assertNotIn("BEGIN PRIVATE KEY", header)
        self.assertEqual(len(serialization.load_der_public_key(self.der.read_bytes()).public_bytes(
                         serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)), 65)

    def test_no_overwrite(self):
        self.run_ok(self.signing_command())
        before = self.image.read_bytes()
        result = subprocess.run(self.signing_command(), capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.image.read_bytes(), before)

    def test_bootloader_key_match(self):
        self.run_ok(self.signing_command())
        command = [sys.executable, str(TOOL), "check-trust", "--key", str(self.key),
                   "--trust-header", str(self.header)]
        self.run_ok(command)
        self.header.write_text(self.header.read_text().replace(".public_key = {0x04", ".public_key = {0x05"))
        self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)

    def test_header_requirement(self):
        self.raw.write_bytes(b"unreserved raw application")
        result = subprocess.run(self.signing_command(), capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.run_ok(self.signing_command() + ["--pad-header"])
        self.run_ok([str(VALIDATOR), str(self.image), str(self.der)])

    def test_initial_trust_without_firmware(self):
        key = serialization.load_pem_private_key(self.key.read_bytes(), password=None)
        public = self.root / "public.pem"
        public.write_bytes(key.public_key().public_bytes(serialization.Encoding.PEM,
                           serialization.PublicFormat.SubjectPublicKeyInfo))
        command = [sys.executable, str(TOOL), "trust", "--public-key", str(public),
                   "--trust-header", str(self.header), "--public-der", str(self.der),
                   "--vendor", "0x1234", "--product", "0x5678", "--hardware", "1",
                   "--boot-version", "3", "--parameter-abi", "1"]
        self.run_ok(command)
        self.assertIn(".boot_version = 3U", self.header.read_text())
        self.run_ok([sys.executable, str(TOOL), "check-trust", "--key", str(self.key),
                     "--trust-header", str(self.header)])
        self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)

    def test_control_binding(self):
        status = {"state": "VALIDATED", "locked": True, "session": 7,
                  "vendor": 0x1234, "product": 0x5678, "serial": 99,
                  "digest": hashlib.sha256(b"test image").hexdigest()}
        query = self.root / "status.json"
        query.write_text(json.dumps(status))
        output = self.root / "activate.req"
        command = [sys.executable, str(TOOL), "control", "--action", "activate",
                   "--status", str(query), "--output", str(output)]
        self.run_ok(command)
        self.assertEqual(output.read_bytes(), struct.pack("<4s4I32s", b"OTA1", 7,
                         0x1234, 0x5678, 99, bytes.fromhex(status["digest"])))
        self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)
        output.unlink()
        status["state"] = "VERIFYING"
        query.write_text(json.dumps(status))
        self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)

    def test_durable_layout_and_resume(self):
        self.run_ok(self.signing_command() + ["--layout", "0x20001", "--slot-size", "262144"])
        self.run_ok([str(VALIDATOR), str(self.image), str(self.der), "0x20001"])
        self.assertNotEqual(subprocess.run([str(VALIDATOR), str(self.image), str(self.der)],
                                          capture_output=True).returncode, 0)
        data = self.image.read_bytes()
        query = self.root / "status.json"
        offset = 512  # 夹具演示稳定后缀；实机偏移由已提交的擦除单元检查点决定。
        status = {"persistent": True, "trial": False, "state": "RESUMABLE", "locked": True,
                  "session": 7, "vendor": 0x1234, "product": 0x5678, "hardware": 1,
                  "serial": 99, "capacity": 262144-4096, "layout": 0x20001,
                  "checkpoint": offset, "total": len(data),
                  "file_hash": hashlib.sha256(data).hexdigest(),
                  "prefix_hash": hashlib.sha256(data[:offset]).hexdigest()}
        query.write_text(json.dumps(status))
        request, payload = self.root / "download.req", self.root / "tail.bin"
        command = [sys.executable, str(TOOL), "download", "--status", str(query),
                   "--image", str(self.image), "--request", str(request), "--payload", str(payload), "--resume"]
        self.run_ok(command)
        self.assertEqual(len(request.read_bytes()), 108)
        self.assertEqual(struct.unpack_from("<I", request.read_bytes(), 72)[0], offset)
        self.assertEqual(payload.read_bytes(), data[offset:])
        request.unlink(); payload.unlink()
        status["file_hash"] = "00" * 32
        query.write_text(json.dumps(status))
        self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)

    def test_audit_decoder_from_c_journal(self):
        self.assertIsNotNone(PERSISTENCE)
        binary, output = self.root / "update-audit.bin", self.root / "audit.json"
        self.run_ok([str(PERSISTENCE), str(binary)])
        command = [sys.executable, str(TOOL), "audit", "--input", str(binary), "--output", str(output)]
        self.run_ok(command)
        audit = json.loads(output.read_text())
        self.assertEqual(audit["corrupt_records"], 0)
        self.assertTrue(audit["truncated_history"])
        self.assertEqual(audit["records"][-1]["sequence"], audit["last_sequence"])
        self.assertIn("RELEASE", [x["event"] for x in audit["records"]])
        output.unlink()
        raw = bytearray(binary.read_bytes())
        changed = False
        for off in range(32, len(raw), 256):
            if raw[off+248:off+256] == b"OTACOMM1":
                raw[off+100] ^= 1
                changed = True
                break
        self.assertTrue(changed)
        binary.write_bytes(raw)
        self.run_ok(command)
        self.assertEqual(json.loads(output.read_text())["corrupt_records"], 1)


if __name__ == "__main__":
    unittest.main()
