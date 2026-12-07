#!/usr/bin/env python3
"""Host regression test for device-side optional cellular package admission."""
import hashlib
import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
REVISION = "RG255AACNAAR02A06M16_BETA261204_001"
HARNESS = """
#include <stdio.h>
#include "upgrade_manifest.h"
#include "upgrade_cellular.h"

int main(int argc, char **argv)
{
    upgrade_cellular_package_t package;
    int ret;

    if (argc != 2)
    {
        return 2;
    }
    ret = upgrade_manifest_verify(argv[1]);
    if (ret == 0)
    {
        ret = upgrade_cellular_package_read(argv[1], &package);
    }
    if (ret != 0)
    {
        fprintf(stderr, "%d\\n", ret);
        return 1;
    }
    puts(package.present ? package.version : "absent");
    return 0;
}
"""


class CellularManifestTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not Path("/bin/busybox").is_file():
            raise RuntimeError("需要 /bin/busybox（含 sha256sum applet）")
        cls.build_dir = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.build_dir.cleanup)
        build = Path(cls.build_dir.name)
        source = build / "check.c"
        source.write_text(HARNESS, encoding="utf-8")
        cls.program = build / "check"
        subprocess.run([
            os.environ.get("CC", "cc"), "-std=gnu17", "-Wall", "-Wextra", "-Werror",
            "-I" + str(ROOT / "core/upgrade"),
            "-I" + str(ROOT / "include/linkg/base"),
            "-I" + str(ROOT / "third_party/cjson"),
            str(source),
            str(ROOT / "core/upgrade/upgrade_manifest.c"),
            str(ROOT / "core/upgrade/upgrade_cellular.c"),
            str(ROOT / "infra/base/linkg_atomic_file.c"),
            str(ROOT / "third_party/cjson/cJSON.c"),
            "-lm", "-o", str(cls.program),
        ], check=True)

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.package = Path(temp.name) / "upgrade"
        self.package.mkdir()
        self.write("app/bin/linkg", b"fixture", 0o755)
        self.write("app/bin/qdloader", b"fixture", 0o755)
        self.write("www/index.html", b"fixture")

    def write(self, name, data, mode=0o644):
        path = self.package / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        path.chmod(mode)
        return path

    def cellular(self):
        self.write("cellular/firmware_fbf.bin", b"mock FBF")
        self.write("cellular/firmware.json", json.dumps(
            {"model": "RG255AA-CN", "version": REVISION}).encode())

    def manifest(self):
        records = []
        for path in sorted(self.package.rglob("*")):
            name = path.relative_to(self.package).as_posix()
            if name == "FILES.txt":
                continue
            if path.is_symlink():
                target = os.readlink(path)
                data = target.encode()
                records.append("L\t{}\t{}\t{}\t{}".format(
                    len(data), hashlib.sha256(data).hexdigest(), name, target))
            elif path.is_file():
                data = path.read_bytes()
                records.append("F\t{}\t{}\t{:04o}\t{}".format(
                    len(data), hashlib.sha256(data).hexdigest(), path.stat().st_mode & 0o7777, name))
        self.write("FILES.txt", ("\n".join(records) + "\n").encode())

    def verify(self, expected=None, regenerate=True):
        if regenerate:
            self.manifest()
        result = subprocess.run([str(self.program), str(self.package)],
                                text=True, capture_output=True)
        if expected is None:
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        else:
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(result.stdout.strip(), expected)

    def test_without_firmware(self):
        self.verify("absent")

    def test_missing_tool_without_firmware(self):
        (self.package / "app/bin/qdloader").unlink()
        self.verify()

    def test_empty_tool_without_firmware(self):
        self.write("app/bin/qdloader", b"", 0o755)
        self.verify()

    def test_symlink_tool_without_firmware(self):
        path = self.package / "app/bin/qdloader"
        path.unlink()
        path.symlink_to("linkg")
        self.verify()

    def test_tool_mode_without_firmware(self):
        (self.package / "app/bin/qdloader").chmod(0o644)
        self.verify()

    def test_tool_hash_without_firmware(self):
        self.manifest()
        self.write("app/bin/qdloader", b"changed", 0o755)
        self.verify(regenerate=False)

    def test_complete(self):
        self.cellular()
        self.verify(REVISION)

    def test_empty_directory(self):
        (self.package / "cellular").mkdir()
        self.verify()

    def test_missing_metadata(self):
        self.cellular()
        (self.package / "cellular/firmware.json").unlink()
        self.verify()

    def test_missing_firmware(self):
        self.cellular()
        (self.package / "cellular/firmware_fbf.bin").unlink()
        self.verify()

    def test_missing_tool(self):
        self.cellular()
        (self.package / "app/bin/qdloader").unlink()
        self.verify()

    def test_tampered(self):
        self.cellular()
        self.manifest()
        self.write("cellular/firmware_fbf.bin", b"BAD FBF!")
        self.verify(regenerate=False)

    def test_extra(self):
        self.cellular()
        self.write("cellular/extra.bin", b"extra")
        self.verify()

    def test_extra_directory(self):
        self.cellular()
        (self.package / "cellular/extra").mkdir()
        self.verify()

    def test_symlink(self):
        self.cellular()
        path = self.package / "cellular/firmware_fbf.bin"
        path.unlink()
        path.symlink_to("../app/bin/linkg")
        self.verify()

    def test_persistent_fbf(self):
        self.cellular()
        self.write("app/firmware_fbf.bin", b"fixture")
        self.verify()

    def test_metadata_errors(self):
        self.cellular()
        for data in (b"{", b'{"model":"OTHER","version":"RG255AACN123"}',
                     b'{"model":"RG255AA-CN","version":""}',
                     b'{"model":"RG255AA-CN","model":"RG255AA-CN"}',
                     b'{"model":"RG255AA-CN","version":"RG255AACN\\u0000X"}',
                     b'{"model":"RG255AA-CN","version":"RG255AACN/a"}'):
            with self.subTest(data=data):
                self.write("cellular/firmware.json", data)
                self.verify()

    def test_mode(self):
        self.cellular()
        (self.package / "app/bin/qdloader").chmod(0o644)
        self.verify()


if __name__ == "__main__":
    unittest.main()
