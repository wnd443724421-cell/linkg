/**
 * @file usbfs_test.c
 * @brief 验证 USBFS 驱动解绑、恢复及错误传播。
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <stdarg.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "usbfs/usbfs.h"

static const char *test_name;
static unsigned restore_calls;
static unsigned closes;

static int is_case(const char *name)
{
    return strcmp(test_name, name) == 0;
}

char *__wrap_realpath(const char *path, char *resolved)
{
    assert(strcmp(path, "/sys/bus/usb/devices/7-1/../..") == 0);
    const char *name = is_case("topology-ehci") ? "4200000.ehci1-controller" :
                       is_case("topology-ohci") ? "4200400.ohci1-controller" :
                                                 "4101000.ehci0-controller";
    strcpy(resolved, "/sys/devices/platform/soc@3000000/");
    strcat(resolved, name);
    return resolved;
}

void qd_log(const char *format, ...)
{
    (void)format;
}

int __wrap_open(const char *path, int flags, ...)
{
    assert(strcmp(path, "/dev/bus/usb/001/002") == 0);
    assert((flags & O_ACCMODE) == O_RDWR);
    return 7;
}

ssize_t __wrap_read(int fd, void *data, size_t size)
{
    const unsigned char descriptors[] = {
        18, 1, 0, 2, 0, 0, 0, 64, 0x7c, 0x2c, 0x0b, 0x60, 0, 0, 0, 0, 0, 1,
        9, 4, 3, 0, 2, 0xff, 0xff, 0xff, 0,
        7, 5, 0x81, 2, 0, 2, 0,
        7, 5, 0x01, 2, 0, 2, 0,
    };
    assert(fd == 7 && size >= sizeof(descriptors));
    memcpy(data, descriptors, sizeof(descriptors));
    return (ssize_t)sizeof(descriptors);
}

int __wrap_close(int fd)
{
    assert(fd == 7);
    ++closes;
    return 0;
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    assert(fd == 7);
    va_list args;
    va_start(args, request);
    void *argument = va_arg(args, void *);
    va_end(args);

    if (request == USBDEVFS_GETDRIVER)
    {
        const struct usbdevfs_getdriver *driver = argument;
        assert(driver->interface == 3);
        if (is_case("restore-unbound") || (restore_calls > 0 && is_case("restore-failed")))
        {
            errno = ENODATA;
            return -1;
        }
        return 0;
    }

    if (request == USBDEVFS_CLAIMINTERFACE || request == USBDEVFS_RELEASEINTERFACE)
    {
        assert(*(const unsigned *)argument == 3);
        if (is_case("claim-failed-restore"))
        {
            errno = request == USBDEVFS_CLAIMINTERFACE ? EBUSY : EINVAL;
            return -1;
        }
        return 0;
    }

    assert(request == USBDEVFS_IOCTL);
    const struct usbdevfs_ioctl *request_data = argument;
    assert(request_data->ifno == 3);
    if (request_data->ioctl_code == USBDEVFS_DISCONNECT)
    {
        assert(!is_case("restore-unbound"));
        return 0;
    }

    assert(request_data->ioctl_code == USBDEVFS_CONNECT);
    ++restore_calls;
    if (is_case("restore-unbound") && restore_calls == 1)
    {
        errno = EINTR;
        return -1;
    }
    if (is_case("restore-failed") || is_case("already-restored"))
    {
        errno = is_case("restore-failed") ? EACCES : EBUSY;
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    test_name = argv[1];
    if (strncmp(test_name, "topology-", 9) == 0)
    {
        qd_usb_device_t target = { .port = "7-1", .bus = 7 };
        if (is_case("topology-downstream"))
        {
            strcpy(target.port, "7-1.1");
        }
        assert(qd_usb_is_onboard(&target) == (is_case("topology-ehci") || is_case("topology-ohci")));
        return 0;
    }

    const qd_usb_device_t device = { .node = "/dev/bus/usb/001/002", .mode = QD_USB_NORMAL };
    int fd = qd_usb_open(&device);

    if (is_case("claim-failed-restore"))
    {
        assert(fd == -EBUSY);
    }
    else
    {
        assert(fd == 7);
        int ret = qd_usb_close(fd);
        assert(ret == (is_case("restore-failed") ? -EACCES : 0));
    }

    assert(closes == 1 && restore_calls == (is_case("restore-unbound") ? 2U : 1U));
    return 0;
}
