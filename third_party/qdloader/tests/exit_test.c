/**
 * @file exit_test.c
 * @brief 通过真实命令入口验证进程退出码及 Flash 状态跨层传递。
 */
#include "upgrade.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#include "FBFDownloader/BinFile.h"
#include "usbfs/usbfs.h"

#define main qdloader_entry
#include "main.c"
#undef main

int qd_wtp_test_stage(const char *name, qd_flash_state_t *flash_state);

static const char *test_name;
static long long elapsed_ms;
static unsigned opens;
static unsigned upgrades;
static unsigned queries;
static unsigned download_sends;
static unsigned loader_scans;

static int is_case(const char *name)
{
    return strcmp(test_name, name) == 0;
}

int mock_clock_gettime(clockid_t id, struct timespec *now)
{
    assert(id == CLOCK_MONOTONIC);
    now->tv_sec = elapsed_ms / 1000;
    now->tv_nsec = (elapsed_ms % 1000) * 1000000;
    return 0;
}

int mock_usleep(useconds_t delay)
{
    elapsed_ms += delay / 1000;
    return 0;
}

int __wrap_open(const char *path, int flags, ...)
{
    assert(strcmp(path, "/var/lock/linkg-qdloader.lock") == 0);
    assert(flags & O_CREAT);
    return 90;
}

int mock_flock(int fd, int operation)
{
    assert(fd == 90 && operation == (LOCK_EX | LOCK_NB));
    return 0;
}

int mock_close(int fd)
{
    assert(fd == 90);
    return 0;
}

int fbfdownloader_read_map(FILE *image)
{
    assert(image != NULL);
    return !is_case("invalid-image");
}

int fbfdownloader_main(int fd, qd_flash_state_t *state)
{
    assert(*state == QD_FLASH_NOT_STARTED);
    ++upgrades;
    if (is_case("rom-handoff") || is_case("rom-handoff-timeout") ||
        is_case("rom-repeat") || is_case("auto-download"))
    {
        assert(fd == (upgrades == 1 ? 7 : 9));
        return qd_wtp_test_stage(upgrades == 1 || is_case("rom-repeat") ? "rom-lapw" : "normal", state);
    }
    else
    {
        assert(fd == 7);
    }
    if (is_case("early-io"))
    {
        return -ETIMEDOUT;
    }
    if (is_case("flash-timeout") || is_case("flash-error") || is_case("flash-io"))
    {
        *state = QD_FLASH_UNKNOWN;
        return is_case("flash-error") ? -EREMOTEIO : is_case("flash-io") ? -EIO : -ETIMEDOUT;
    }
    *state = QD_FLASH_COMPLETED;
    return 0;
}

int qd_usb_scan(const char *port, int mode, qd_usb_device_t *device)
{
    if (port == NULL)
    {
        assert(strncmp(test_name, "auto-", 5) == 0);
        if (is_case("auto-query-download"))
        {
            assert(mode == QD_USB_NORMAL);
            return 0;
        }
        assert(mode == -1);
        if (is_case("auto-multiple"))
        {
            return -EEXIST;
        }
    }
    else
    {
        const char *expected = is_case("manual-other-port") ? "3-2" : "1-1";
        assert(strcmp(port, expected) == 0);
    }
    if (mode == -1)
    {
        if (is_case("switch-flood") || is_case("auto-normal"))
        {
            *device = (qd_usb_device_t){ .port = "1-1", .node = "/dev/null",
                                        .bus = 1, .address = 2, .mode = QD_USB_NORMAL };
            return 1;
        }
        *device = (qd_usb_device_t){ .port = "1-1", .node = "/dev/null/nonexistent",
                                    .bus = 1, .address = 2, .mode = QD_USB_DOWNLOAD };
        if (is_case("auto-other-port") || is_case("manual-other-port"))
        {
            strcpy(device->port, "3-2");
        }
        return 1;
    }
    if (mode == QD_USB_DOWNLOAD)
    {
        ++loader_scans;
        if (is_case("auto-normal"))
        {
            assert(upgrades == 0 && download_sends == 1);
            *device = (qd_usb_device_t){ .port = "1-1", .node = "/dev/null/nonexistent",
                                        .bus = 1, .address = 2, .mode = QD_USB_DOWNLOAD };
            return 1;
        }
        assert(upgrades == 1);
        if (!is_case("rom-handoff-timeout") && elapsed_ms >= 2400 && elapsed_ms < 2800)
        {
            return 0;
        }
        unsigned address = !is_case("rom-handoff-timeout") && elapsed_ms >= 2800 ? 3 : 2;
        *device = (qd_usb_device_t){ .port = "1-1", .node = "/dev/null/nonexistent",
                                    .bus = 1, .address = address, .mode = QD_USB_DOWNLOAD };
        return 1;
    }
    assert(mode == QD_USB_NORMAL);
    if (is_case("usb-not-recovered"))
    {
        return 0;
    }
    *device = (qd_usb_device_t){ .port = "1-1", .node = "/dev/null/nonexistent", .bus = 1,
                                 .address = 5, .mode = QD_USB_NORMAL };
    if (is_case("manual-other-port"))
    {
        strcpy(device->port, "3-2");
    }
    return 1;
}

int qd_usb_is_onboard(const qd_usb_device_t *device)
{
    assert(device->mode == QD_USB_DOWNLOAD);
    assert(is_case("auto-download") || is_case("auto-other-port"));
    return strcmp(device->port, "1-1") == 0;
}

int qd_usb_at_ready(const qd_usb_device_t *device)
{
    assert(device->mode == QD_USB_NORMAL);
    return !is_case("query-driver-missing");
}

int qd_usb_open(const qd_usb_device_t *device)
{
    ++opens;
    if (device->mode == QD_USB_DOWNLOAD)
    {
        if (is_case("open-failed"))
        {
            return -EACCES;
        }
        return device->address == 3 ? 9 : 7;
    }
    return 8;
}

int qd_usb_close(int fd)
{
    assert(fd == 7 || fd == 8 || fd == 9);
    return fd == 7 && is_case("close-after-flash") ? -EIO : 0;
}

int sendSync(int fd, const void *data, size_t length, int zlp)
{
    assert(fd == 8 && !zlp);
    if (is_case("switch-flood") || (is_case("auto-normal") && !upgrades))
    {
        assert((length == 4 && memcmp(data, "ATI\r", 4) == 0) ||
               (length == 12 && memcmp(data, "AT+EGMR=0,", 10) == 0));
        return (int)length;
    }
    assert(length == 4 && memcmp(data, "ATI\r", 4) == 0);
    ++queries;
    return (int)length;
}

int qd_usb_send(int fd, const void *data, size_t length, unsigned timeout_ms)
{
    const char command[] = "AT+QDownLOAD=1\r";
    assert((is_case("switch-flood") || is_case("auto-normal")) &&
           fd == 8 && timeout_ms > 0 && timeout_ms <= 3000);
    assert(length == sizeof(command) - 1 && memcmp(data, command, length) == 0);
    ++download_sends;
    return (int)length;
}

int recvSync(int fd, void *buffer, size_t size, unsigned timeout_ms)
{
    assert(fd == 8 && timeout_ms > 0);
    if (is_case("switch-flood"))
    {
        assert(timeout_ms <= 1000 && elapsed_ms + timeout_ms <= 50000);
        elapsed_ms += timeout_ms < 100 ? timeout_ms : 100;
        ((char *)buffer)[0] = '+';
        return 1;
    }
    if (is_case("auto-normal") && !upgrades)
    {
        assert(download_sends == 1);
        return 0;
    }
    const char *response = is_case("wrong-version") || is_case("no-target")
        ? "Revision: OTHER\r\nOK\r\n"
        : "Revision: TARGET\r\nOK\r\n";
    size_t length = strlen(response);
    assert(length <= size);
    memcpy(buffer, response, length);
    return (int)length;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    test_name = argv[1];

    char *args[] = {"qdloader", "-s", "1-1", "-f", "/dev/null", "-t", "TARGET", NULL};
    int arg_count = 7;
    if (is_case("usage"))
    {
        arg_count = 1;
        args[1] = NULL;
    }
    else if (is_case("no-target"))
    {
        arg_count = 5;
        args[5] = NULL;
    }
    else if (is_case("auto-query-download"))
    {
        args[1] = "-q";
        args[2] = NULL;
        arg_count = 2;
    }
    else if (strncmp(test_name, "auto-", 5) == 0)
    {
        memmove(args + 1, args + 3, 5 * sizeof(*args));
        arg_count = 5;
    }
    else if (is_case("manual-other-port"))
    {
        args[2] = "3-2";
    }
    else if (is_case("query-driver-missing"))
    {
        arg_count = 4;
        args[3] = "-q";
        args[4] = NULL;
    }

    int result = qdloader_entry(arg_count, args);
    if (is_case("usage"))
    {
        assert(result == 2 && upgrades == 0 && queries == 0);
    }
    else if (is_case("invalid-image") || is_case("open-failed") || is_case("early-io"))
    {
        assert(result == 1 && queries == 0);
    }
    else if (is_case("auto-multiple") || is_case("auto-other-port") || is_case("auto-query-download"))
    {
        assert(result == 1 && opens == 0 && upgrades == 0 && queries == 0);
    }
    else if (is_case("auto-normal"))
    {
        assert(result == 0 && download_sends == 1 && upgrades == 1 && queries == 1);
    }
    else if (is_case("rom-handoff") || is_case("auto-download"))
    {
        assert(result == 0 && upgrades == 2 && queries == 1 && loader_scans > 10);
    }
    else if (is_case("rom-handoff-timeout"))
    {
        assert(result == 1 && upgrades == 1 && queries == 0 && elapsed_ms == 11000);
    }
    else if (is_case("rom-repeat"))
    {
        assert(result == 1 && upgrades == 2 && queries == 0);
    }
    else if (is_case("switch-flood"))
    {
        assert(result == 1 && upgrades == 0 && download_sends == 1 && elapsed_ms == 50000);
    }
    else if (is_case("query-driver-missing"))
    {
        assert(result == 1 && upgrades == 0 && queries == 1 && elapsed_ms == 2000);
    }
    else if (is_case("flash-timeout") || is_case("flash-error") || is_case("flash-io"))
    {
        assert(result == 3 && upgrades == 1 && queries == 0);
    }
    else if (is_case("usb-not-recovered") || is_case("wrong-version") || is_case("close-after-flash"))
    {
        assert(result == 4 && upgrades == 1);
    }
    else
    {
        assert(result == 0 && upgrades == 1 && queries == 1);
    }
    printf("%s: PASS (exit=%d)\n", test_name, result);
    return 0;
}

