# SPDX-License-Identifier: Apache-2.0
import importlib.util
from pathlib import Path
import sys
import subprocess
import tempfile
import unittest

sys.dont_write_bytecode = True

source = Path(__file__).resolve().parents[1] / "tools" / "generate_esi.py"
spec = importlib.util.spec_from_file_location("generate_esi", source)
generator = importlib.util.module_from_spec(spec)
spec.loader.exec_module(generator)


class EsiTest(unittest.TestCase):
    def test_identity_mapping_and_capabilities(self):
        # 仅在测试夹具中使用；不输出可出厂的第三方 Vendor ID。
        root = generator.create_esi(0x1234, 0x5678, 2).getroot()
        self.assertEqual(root.findtext("Vendor/Id"), "#x00001234")
        device = root.find("Descriptions/Devices/Device")
        self.assertEqual(device.find("Type").get("ProductCode"), "#x00005678")
        self.assertEqual(device.findall("Sm")[3].get("StartAddress"), "#x1030")
        for tag in ("RxPdo", "TxPdo"):
            self.assertEqual(sum(int(x.findtext("BitLen")) for x in device.findall(tag + "/Entry")), 128)
            self.assertEqual(device.find(tag).get("Fixed"), "1")
        self.assertEqual(device.find("Mailbox/CoE").get("CompleteAccess"), "0")
        self.assertIsNone(device.find("Mailbox/EoE"))
        self.assertIsNone(device.find("Mailbox/FoE"))
        self.assertEqual(len(device.findall("Dc/OpMode")), 1)

    def test_optional_flags_and_invalid_identity(self):
        device = generator.create_esi(0x1234, 1, 0, foe=True, eoe=True, dc=True).find("Descriptions/Devices/Device")
        self.assertIsNotNone(device.find("Mailbox/FoE"))
        self.assertIsNotNone(device.find("Mailbox/EoE"))
        self.assertEqual(device.findall("Dc/OpMode")[1].findtext("AssignActivate"), "#x0300")
        with self.assertRaises(ValueError):
            generator.create_esi(0, 1, 0)
        with self.assertRaises(ValueError):
            generator.create_esi(1, 0, 0)

    def test_cli_identity_header_and_no_overwrite(self):
        with tempfile.TemporaryDirectory(prefix="seagull-esi-test-") as directory:
            command = [sys.executable, str(source), "--vendor-id", "0x1234",
                       "--product-code", "0x5678", "--revision", "2", "--output", directory]
            result = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            header = Path(directory, "ecat_identity_generated.h").read_text()
            self.assertIn("ECAT_VENDOR_ID 0x00001234U", header)
            second = subprocess.run(command, capture_output=True, text=True)
            self.assertNotEqual(second.returncode, 0)
            self.assertEqual(Path(directory, "ecat_identity_generated.h").read_text(), header)


if __name__ == "__main__":
    unittest.main()
