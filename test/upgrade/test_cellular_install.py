#!/usr/bin/env python3
"""Native regression for the optional cellular installer with fake USB and QDloader."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
VERSION = "RG255AACNAAR02A06M16_BETA261204_001"
OLD = "RG255AACNAAR02A06M16"
HARNESS = r"""
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "upgrade_cellular.h"
#include "linkg_network_task.h"
#include "rg255_at_device.h"

static int submitted;
static bool released = true;
bool linkg_thread_is_running(const linkg_thread_t *thread)
{
    (void)thread;
    return true;
}
int rg255_at_device_find(char *device, size_t size)
{
    (void)device;
    (void)size;
    return getenv("AT_MISSING") ? -ENODEV : 0;
}
int linkg_network_cellular_task_start_ex(linkg_network_cellular_task_run_t run,
    linkg_network_cellular_task_finish_t finish, linkg_network_cellular_task_ready_t ready, void *context)
{
    linkg_thread_t thread = {0};
    int ret;
    if (ready != NULL)
        return -EINVAL;
    ++submitted;
    if (getenv("BUSY"))
        return -EBUSY;
    ret = run(&thread, context, &released);
    finish(context, ret, 0, released);
    return 0;
}
int main(int argc, char **argv)
{
    upgrade_cellular_package_t package = {0};
    int ret;
    if (argc != 3)
        return 2;
    package.present = strcmp(argv[2], "absent") != 0;
    snprintf(package.firmware_path, sizeof(package.firmware_path), "%s/cellular/firmware_fbf.bin", argv[1]);
    snprintf(package.version, sizeof(package.version), "%s", "RG255AACNAAR02A06M16_BETA261204_001");
    ret = upgrade_cellular_install(argv[1], &package);
    printf("result=%d submitted=%d released=%d\n", ret, submitted, released);
    return 0;
}
"""
TOOL = """#!/bin/sh
printf '%s\\n' "$*" >> "$CALL_LOG"
case "$1" in
-c)
    [ "$#" = 3 ] && [ "$2" = -f ] || exit 2
    exit "${CHECK_EXIT:-0}"
    ;;
-q)
    [ "$#" = 1 ] || exit 2
    if [ "$QUERY_BAD" = 1 ]; then
        printf 'not a revision\\n'
    else
        printf '[000:001] ATI Revision: %s\\n' "$CURRENT"
    fi
    exit "${QUERY_EXIT:-0}"
    ;;
-f)
    [ "$#" = 4 ] && [ "$3" = -t ] && [ "$4" = "$TARGET" ] || exit 2
    if [ "$BURN_SIGNAL" = 1 ]; then kill -TERM $$; fi
    exit "${BURN_EXIT:-0}"
    ;;
*) exit 2 ;;
esac
"""


class CellularInstallTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.root = Path(cls.temp.name)
        cls.usb = cls.root / "usb"
        cls.program = cls.root / "check"
        harness = cls.root / "check.c"
        harness.write_text(HARNESS)
        subprocess.run([
            os.environ.get("CC", "cc"), "-std=gnu17", "-Wall", "-Wextra", "-Werror",
            "-pthread", '-DUPGRADE_CELLULAR_USB_ROOT="' + str(cls.usb) + '"',
            "-I" + str(ROOT / "core/upgrade"),
            "-I" + str(ROOT / "include/linkg/base"),
            "-I" + str(ROOT / "include/linkg/service/network"),
            "-I" + str(ROOT / "platform/cellular/rg255"),
            str(harness), str(ROOT / "core/upgrade/upgrade_cellular_install.c"),
            "-o", str(cls.program),
        ], check=True)

    def setUp(self):
        shutil.rmtree(self.usb, ignore_errors=True)
        self.usb.mkdir()
        self.package = self.root / "upgrade"
        shutil.rmtree(self.package, ignore_errors=True)
        (self.package / "app/bin").mkdir(parents=True)
        (self.package / "cellular").mkdir()
        self.firmware = self.package / "cellular/firmware_fbf.bin"
        self.firmware.write_bytes(b"fake firmware")
        tool = self.package / "app/bin/qdloader"
        tool.write_text(TOOL)
        tool.chmod(0o755)
        self.calls = self.package / "calls"

    def device(self, port="2-1", vendor="2c7c", product="600b", model="RG255AA-CN"):
        device = self.usb / port
        device.mkdir()
        (device / "idVendor").write_text(vendor + "\n")
        (device / "idProduct").write_text(product + "\n")
        (device / "product").write_text(model + "\n")

    def run_case(self, expected, submitted, released, commands, absent=False, **values):
        env = dict(os.environ, CALL_LOG=str(self.calls), CURRENT=VERSION, TARGET=VERSION)
        env.update({key: str(value) for key, value in values.items()})
        result = subprocess.run([str(self.program), str(self.package), "absent" if absent else "present"],
                                env=env, capture_output=True, text=True, check=True, timeout=10)
        self.assertEqual(result.stdout.strip(),
                         f"result={expected} submitted={submitted} released={int(released)}",
                         result.stderr)
        actual = self.calls.read_text().splitlines() if self.calls.exists() else []
        self.assertEqual(actual, [c.replace("@FBF@", str(self.firmware)) for c in commands])

    def test_absent(self):
        self.run_case(0, 0, True, [], absent=True)

    def test_same_version(self):
        self.device()
        self.run_case(0, 1, True, ["-c -f @FBF@", "-q"])

    def test_different_version(self):
        self.device()
        self.run_case(0, 1, True, ["-c -f @FBF@", "-q", "-f @FBF@ -t " + VERSION], CURRENT=OLD)

    def test_download_recovery(self):
        self.device(vendor="2ecc", product="3002")
        self.run_case(0, 1, True, ["-c -f @FBF@", "-f @FBF@ -t " + VERSION])

    def test_no_modem(self):
        import errno
        self.run_case(-errno.ENODEV, 1, True, ["-c -f @FBF@"])

    def test_ambiguous(self):
        import errno
        self.device()
        self.device("1-1", "2ecc", "3002")
        self.run_case(-errno.ENOTUNIQ, 1, True, ["-c -f @FBF@"])

    def test_wrong_model(self):
        import errno
        self.device(model="OTHER")
        self.run_case(-errno.ENODEV, 1, True, ["-c -f @FBF@"])

    def test_precheck_failure(self):
        import errno
        self.device()
        self.run_case(-errno.EIO, 0, True, ["-c -f @FBF@"], CHECK_EXIT=1)

    def test_query_failure(self):
        import errno
        self.device()
        self.run_case(-errno.EIO, 1, True, ["-c -f @FBF@", "-q"], QUERY_EXIT=1)

    def test_invalid_query_output(self):
        import errno
        self.device()
        self.run_case(-errno.ENODATA, 1, True, ["-c -f @FBF@", "-q"], QUERY_BAD=1)

    def test_query_driver_not_restored(self):
        import errno
        self.device()
        self.run_case(-errno.EIO, 1, False, ["-c -f @FBF@", "-q"], QUERY_EXIT=1, AT_MISSING=1)

    def test_unknown_flash(self):
        import errno
        self.device()
        self.run_case(-errno.EUCLEAN, 1, False, ["-c -f @FBF@", "-q", "-f @FBF@ -t " + VERSION],
                      CURRENT=OLD, BURN_EXIT=3)

    def test_failed_recovery_before_flash(self):
        import errno
        self.device(vendor="2ecc", product="3002")
        self.run_case(-errno.EIO, 1, False, ["-c -f @FBF@", "-f @FBF@ -t " + VERSION], BURN_EXIT=1)

    def test_recovery_after_flash_failed(self):
        import errno
        self.device()
        self.run_case(-errno.EREMOTEIO, 1, False, ["-c -f @FBF@", "-q", "-f @FBF@ -t " + VERSION],
                      CURRENT=OLD, BURN_EXIT=4)

    def test_signaled_burn(self):
        import errno
        self.device(vendor="2ecc", product="3002")
        self.run_case(-errno.EINTR, 1, False, ["-c -f @FBF@", "-f @FBF@ -t " + VERSION], BURN_SIGNAL=1)

    def test_busy(self):
        import errno
        self.device()
        self.run_case(-errno.EBUSY, 1, True, ["-c -f @FBF@"], BUSY=1)


if __name__ == "__main__":
    unittest.main()
