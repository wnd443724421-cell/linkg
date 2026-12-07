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

static const char *test_name;
static long long elapsed_ms;
static unsigned upgrades;
static unsigned queries;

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
    assert(fd == 7 && *state == QD_FLASH_NOT_STARTED);
    ++upgrades;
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
    assert(port != NULL && strcmp(port, "1-1") == 0);
    if (mode == -1)
    {
        *device = (qd_usb_device_t){ .port = "1-1", .node = "/dev/null/nonexistent", .mode = QD_USB_DOWNLOAD };
        return 1;
    }
    assert(mode == QD_USB_NORMAL);
    if (is_case("usb-not-recovered"))
    {
        return 0;
    }
    *device = (qd_usb_device_t){ .port = "1-1", .node = "/dev/null/nonexistent", .bus = 1,
                                 .address = 5, .mode = QD_USB_NORMAL };
    return 1;
}

int qd_usb_at_ready(const qd_usb_device_t *device)
{
    assert(device->mode == QD_USB_NORMAL);
    return 1;
}

int qd_usb_open(const qd_usb_device_t *device)
{
    if (device->mode == QD_USB_DOWNLOAD)
    {
        return is_case("open-failed") ? -EACCES : 7;
    }
    return 8;
}

int qd_usb_close(int fd)
{
    assert(fd == 7 || fd == 8);
    return fd == 7 && is_case("close-after-flash") ? -EIO : 0;
}

int sendSync(int fd, const void *data, size_t length, int zlp)
{
    assert(fd == 8 && length == 4 && memcmp(data, "ATI\r", 4) == 0 && !zlp);
    ++queries;
    return (int)length;
}

int recvSync(int fd, void *buffer, size_t size, unsigned timeout_ms)
{
    assert(fd == 8 && timeout_ms > 0);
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

    int result = qdloader_entry(arg_count, args);
    if (is_case("usage"))
    {
        assert(result == 2 && upgrades == 0 && queries == 0);
    }
    else if (is_case("invalid-image") || is_case("open-failed") || is_case("early-io"))
    {
        assert(result == 1 && queries == 0);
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

