#!/usr/bin/env python3
"""Host-side regression tests for the optional cellular packaging area."""
import hashlib
import json
import shutil
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
REVISION = "RG255AACNAAR02A06M16_BETA261204_001"


class CellularPackageTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        root = Path(self.temp.name)
        self.upgrade = root / "upgrade"
        self.upgrade.mkdir()
        (root / "VERSION").write_text("V1.0.0\n", encoding="utf-8")
        shutil.copy2(ROOT / "upgrade/build.sh", self.upgrade / "build.sh")
        for name in (
            "app/bin/linkg", "app/bin/qdloader", "app/modules/linkg_fast_nat.ko",
            "app/modules/plat_1105.ko", "app/modules/tun.ko", "app/modules/wifi_1105.ko",
            "www/index.html", "www/cgi-bin/cmain", "www/cgi-bin/upgrade", "www/version.json",
        ):
            path = self.upgrade / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"fixture")
            path.chmod(0o755)
        self.cellular = self.upgrade / "cellular"
        self.archive = self.upgrade / "output/linkg-upgrade-v1.0.0.tar.gz"

    def add_cellular(self):
        self.cellular.mkdir()
        (self.cellular / "firmware_fbf.bin").write_bytes(b"mock FBF payload")
        (self.cellular / "firmware.json").write_text(
            json.dumps({"model": "RG255AA-CN", "version": REVISION}), encoding="utf-8")

    def build(self, ok=True):
        result = subprocess.run(["bash", str(self.upgrade / "build.sh")],
                                capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode == 0, ok, result.stdout + result.stderr)
        return result

    def test_absent(self):
        self.assertIn("Cellular: not included", self.build().stdout)
        with tarfile.open(self.archive, "r:gz") as tar:
            self.assertFalse(any(n.startswith("upgrade/cellular") for n in tar.getnames()))

    def test_included(self):
        self.add_cellular()
        self.assertIn("Cellular: included (" + REVISION + ")", self.build().stdout)
        with tarfile.open(self.archive, "r:gz") as tar:
            manifest = tar.extractfile("upgrade/FILES.txt").read().decode().splitlines()
            for path in self.cellular.iterdir():
                relative = "cellular/" + path.name
                member = tar.getmember("upgrade/" + relative)
                self.assertTrue(member.isfile())
                self.assertEqual(member.mode, 0o644)
                data = tar.extractfile(member).read()
                self.assertEqual(data, path.read_bytes())
                self.assertIn("F\t{}\t{}\t0644\t{}".format(
                    len(data), hashlib.sha256(data).hexdigest(), relative), manifest)
            self.assertFalse(any(n.startswith("upgrade/app/") and n.endswith("_fbf.bin")
                                 for n in tar.getnames()))
            self.assertEqual(tar.getmember("upgrade/app/bin/qdloader").mode, 0o755)

    def test_empty_directory(self):
        self.cellular.mkdir()
        self.build(False)

    def test_missing_metadata(self):
        self.add_cellular()
        (self.cellular / "firmware.json").unlink()
        self.build(False)

    def test_missing_firmware(self):
        self.add_cellular()
        (self.cellular / "firmware_fbf.bin").unlink()
        self.build(False)

    def test_invalid_metadata(self):
        self.add_cellular()
        metadata = self.cellular / "firmware.json"
        for content in ("{", '{"model":"OTHER","version":"' + REVISION + '"}',
                        '{"model":"RG255AA-CN","version":""}',
                        '{"model":"RG255AA-CN","model":"RG255AA-CN","version":"' + REVISION + '"}'):
            with self.subTest(content=content):
                metadata.write_text(content, encoding="utf-8")
                self.build(False)

    def test_extra_file(self):
        self.add_cellular()
        (self.cellular / "extra").touch()
        self.build(False)

    def test_symlink(self):
        self.add_cellular()
        firmware = self.cellular / "firmware_fbf.bin"
        firmware.unlink()
        firmware.symlink_to("../app/bin/linkg")
        self.build(False)

    def test_missing_qdloader(self):
        self.add_cellular()
        (self.upgrade / "app/bin/qdloader").unlink()
        self.build(False)

    def test_missing_qdloader_without_firmware(self):
        (self.upgrade / "app/bin/qdloader").unlink()
        self.build(False)

    def test_empty_qdloader_without_firmware(self):
        (self.upgrade / "app/bin/qdloader").write_bytes(b"")
        self.build(False)

    def test_symlink_qdloader_without_firmware(self):
        path = self.upgrade / "app/bin/qdloader"
        path.unlink()
        path.symlink_to("linkg")
        self.build(False)

    def test_persistent_fbf_rejected(self):
        (self.upgrade / "app/firmware_fbf.bin").write_bytes(b"fixture")
        self.build(False)


if __name__ == "__main__":
    unittest.main()
