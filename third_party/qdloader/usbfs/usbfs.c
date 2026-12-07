/**
 * @file usbfs.c
 * @brief RG255AA-CN 的 Linux USBFS 通信
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-07
 *
 * Bulk I/O and driver handling derived from Quectel QDloader V1.2.0.
 * Copyright (c) 2016 - 2021 Quectel Wireless Solution, Co., Ltd.
 * All Rights Reserved. Quectel Wireless Solution Proprietary and Confidential.
 */
#include "usbfs.h"

#include <ctype.h>
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/usb/ch9.h>
#include <linux/usbdevice_fs.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../std_c.h"

/****************************** 模块常量 ******************************/

#define QD_USB_ROOT         "/sys/bus/usb/devices"    // USB 设备的 sysfs 目录
#define QD_USB_BULK_BYTES   (16 * 1024)               // 原厂单次接收上限
#define QD_USB_AT_IFACE     3                         // RG255AA-CN 正常 AT 接口号
#define QD_LINKG_USB_PORT   1                         // 板载模组接 T113 USB1 根端口 1
#define QD_LINKG_USB_EHCI   "4200000.ehci1-controller" // 高速控制器的 sysfs 名称
#define QD_LINKG_USB_OHCI   "4200400.ohci1-controller" // 同一物理接口的全速伴随控制器

/****************************** 全局上下文 ******************************/

static unsigned g_qd_usb_in;             // 当前 IN 端点
static unsigned g_qd_usb_out;            // 当前 OUT 端点
static unsigned g_qd_usb_interface;      // 当前占用的 USB 接口
static int      g_qd_usb_restore_driver; // 关闭时是否应恢复内核驱动

/****************************** 内部辅助 ******************************/

/**
 * @brief 从单个物理端口读取真实 VID、PID、型号及设备地址。
 */
static int qd_usb_read(const char *port, qd_usb_device_t *device)
{
    char path[160];
    char line[160];
    unsigned vid = 0;
    unsigned pid = 0;
    unsigned bus = 0;
    unsigned address = 0;

    snprintf(path, sizeof(path), QD_USB_ROOT "/%.63s/uevent", port);
    FILE *file = fopen(path, "r");
    if (file == NULL)
    {
        return 0;
    }
    while (fgets(line, sizeof(line), file) != NULL)
    {
        if (sscanf(line, "PRODUCT=%x/%x/", &vid, &pid) == 2 ||
            sscanf(line, "BUSNUM=%u", &bus) == 1 ||
            sscanf(line, "DEVNUM=%u", &address) == 1)
        {
            continue;
        }
    }
    fclose(file);

    if (bus == 0 || bus > 999 || address == 0 || address > 127)
    {
        return 0;
    }
    if (vid == 0x2c7c && pid == 0x600b)
    {
        snprintf(path, sizeof(path), QD_USB_ROOT "/%.63s/product", port);
        file = fopen(path, "r");
        if (file == NULL)
        {
            return 0;
        }
        int found = fgets(line, sizeof(line), file) != NULL;
        fclose(file);
        if (!found || strcmp(line, "RG255AA-CN\n") != 0)
        {
            return -ENODEV;
        }
        device->mode = QD_USB_NORMAL;
    }
    else if (vid == 0x2ecc && pid == 0x3002)
    {
        device->mode = QD_USB_DOWNLOAD;
    }
    else
    {
        return 0;
    }
    snprintf(device->port, sizeof(device->port), "%.63s", port);
    snprintf(device->node, sizeof(device->node), "/dev/bus/usb/%03u/%03u", bus, address);
    device->bus = bus;
    device->address = address;
    return 1;
}

/**
 * @brief 从 USB 描述符识别指定接口的原厂 Bulk 端点。
 */
static int qd_usb_decode(int fd, const qd_usb_device_t *device, unsigned interface)
{
    uint8_t descriptors[2048];
    ssize_t size = read(fd, descriptors, sizeof(descriptors));
    int selected = 0;

    if (size < USB_DT_DEVICE_SIZE)
    {
        return -EIO;
    }

    const struct usb_device_descriptor *id = (const void *)descriptors;
    unsigned vid = le16toh(id->idVendor);
    unsigned pid = le16toh(id->idProduct);
    if ((device->mode == QD_USB_NORMAL && (vid != 0x2c7c || pid != 0x600b)) ||
        (device->mode == QD_USB_DOWNLOAD && (vid != 0x2ecc || pid != 0x3002)))
    {
        return -ENODEV;
    }

    g_qd_usb_in = 0;
    g_qd_usb_out = 0;
    for (size_t offset = 0; offset + 2 <= (size_t)size;)
    {
        const uint8_t *desc = descriptors + offset;
        if (desc[0] < 2 || desc[0] > (size_t)size - offset)
        {
            return -EPROTO;
        }
        if (desc[1] == USB_DT_INTERFACE && desc[0] >= USB_DT_INTERFACE_SIZE)
        {
            selected = desc[2] == interface && desc[3] == 0;
        }
        if (selected && desc[1] == USB_DT_ENDPOINT && desc[0] >= USB_DT_ENDPOINT_SIZE &&
            (desc[3] & USB_ENDPOINT_XFERTYPE_MASK) == USB_ENDPOINT_XFER_BULK)
        {
            if (desc[2] & USB_DIR_IN)
            {
                g_qd_usb_in = desc[2];
            }
            else
            {
                g_qd_usb_out = desc[2];
            }
        }
        if (g_qd_usb_in && g_qd_usb_out)
        {
            return 0;
        }
        offset += desc[0];
    }
    return -ENODEV;
}

/****************************** 生命周期 ******************************/

/**
 * @brief 扫描正常模式或下载模式，可按已选物理端口限定目标。
 */
int qd_usb_scan(const char *port, int mode, qd_usb_device_t *device)
{
    DIR *dir = opendir(QD_USB_ROOT);
    if (dir == NULL)
    {
        return -errno;
    }

    int found = 0;
    int mismatch = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL)
    {
        const char *name = entry->d_name;
        if (!isdigit((unsigned char)name[0]) || strchr(name, ':') != NULL ||
            strlen(name) >= sizeof(device->port) || (port != NULL && strcmp(port, name) != 0))
        {
            continue;
        }

        qd_usb_device_t candidate;
        int ret = qd_usb_read(name, &candidate);
        if (ret < 0)
        {
            mismatch = ret;
        }
        if (ret <= 0 || (mode >= 0 && candidate.mode != (qd_usb_mode_t)mode))
        {
            continue;
        }
        if (found)
        {
            found = -EEXIST;
            break;
        }
        *device = candidate;
        found = 1;
    }
    closedir(dir);
    return found ? found : mismatch;
}

/**
 * @brief 按 T113 USB1 控制器和根端口识别 LinkG 板载模组。
 */
int qd_usb_is_onboard(const qd_usb_device_t *device)
{
    char root_port[sizeof(device->port)];
    char sysfs[128];
    char resolved[PATH_MAX];

    snprintf(root_port, sizeof(root_port), "%u-%u", device->bus, QD_LINKG_USB_PORT);
    if (strcmp(device->port, root_port) != 0)
    {
        return 0;
    }

    snprintf(sysfs, sizeof(sysfs), QD_USB_ROOT "/%.63s/../..", device->port);
    if (realpath(sysfs, resolved) == NULL)
    {
        return 0;
    }

    const char *controller = strrchr(resolved, '/');
    return controller && (strcmp(controller + 1, QD_LINKG_USB_EHCI) == 0 ||
                          strcmp(controller + 1, QD_LINKG_USB_OHCI) == 0);
}

/**
 * @brief 确认该 USB 实例的 AT 接口已生成可用的 tty 字符设备。
 */
int qd_usb_at_ready(const qd_usb_device_t *device)
{
    char path[160];
    unsigned config = 0;
    qd_usb_device_t current;
    if (device->mode != QD_USB_NORMAL ||
        qd_usb_read(device->port, &current) != 1 ||
        current.mode != QD_USB_NORMAL ||
        current.bus != device->bus || current.address != device->address)
    {
        return 0;
    }

    snprintf(path, sizeof(path), QD_USB_ROOT "/%.63s/bConfigurationValue", device->port);
    FILE *file = fopen(path, "r");
    if (file == NULL)
    {
        return 0;
    }
    int configured = fscanf(file, "%u", &config) == 1 && config > 0 && config <= 255;
    fclose(file);
    if (!configured)
    {
        return 0;
    }

    snprintf(path, sizeof(path), QD_USB_ROOT "/%.63s:%u.%u",
             device->port, config, QD_USB_AT_IFACE);
    DIR *interface = opendir(path);
    if (interface == NULL)
    {
        return 0;
    }

    int ready = 0;
    struct dirent *entry;
    while ((entry = readdir(interface)) != NULL)
    {
        const char *name = entry->d_name;
        if (strncmp(name, "ttyUSB", 6) != 0 || !isdigit((unsigned char)name[6]) ||
            name[6 + strspn(name + 6, "0123456789")] != '\0')
        {
            continue;
        }

        struct stat info;
        snprintf(path, sizeof(path), "/dev/%.31s", name);
        if (stat(path, &info) == 0 && S_ISCHR(info.st_mode))
        {
            ready = 1;
            break;
        }
    }
    closedir(interface);
    return ready;
}

/**
 * @brief 打开 USBFS 并占用正常态 AT 接口或下载接口。
 */
int qd_usb_open(const qd_usb_device_t *device)
{
    unsigned interface = device->mode == QD_USB_NORMAL ? QD_USB_AT_IFACE : 0;
    int fd = open(device->node, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (fd < 0)
    {
        return -errno;
    }
    int ret = qd_usb_decode(fd, device, interface);
    if (ret < 0)
    {
        close(fd);
        return ret;
    }

    struct usbdevfs_getdriver driver = { .interface = interface };
    struct usbdevfs_ioctl request = { .ifno = (int)interface, .ioctl_code = USBDEVFS_DISCONNECT };
    g_qd_usb_interface = interface;
    g_qd_usb_restore_driver = 0;
    if (ioctl(fd, USBDEVFS_GETDRIVER, &driver) == 0)
    {
        if (ioctl(fd, USBDEVFS_IOCTL, &request) < 0)
        {
            ret = -errno;
            close(fd);
            return ret;
        }
        g_qd_usb_restore_driver = 1;
    }
    else if (errno != ENODATA)
    {
        ret = -errno;
        close(fd);
        return ret;
    }
    else if (device->mode == QD_USB_NORMAL)
    {
        // 上次工具异常退出后，正常态 AT 接口可能仍处于解绑状态。
        g_qd_usb_restore_driver = 1;
    }

    if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &interface) < 0)
    {
        ret = -errno;
        qd_usb_close(fd);
        return ret;
    }
    return fd;
}

/**
 * @brief 释放用户态接口并恢复先前解绑的内核驱动。
 */
int qd_usb_close(int fd)
{
    int ret = 0;
    if (g_qd_usb_restore_driver)
    {
        struct usbdevfs_ioctl request =
        {
            .ifno = (int)g_qd_usb_interface,
            .ioctl_code = USBDEVFS_CONNECT,
        };
        int result;
        do
        {
            result = ioctl(fd, USBDEVFS_RELEASEINTERFACE, &g_qd_usb_interface);
        } while (result < 0 && errno == EINTR);

        do
        {
            result = ioctl(fd, USBDEVFS_IOCTL, &request);
        } while (result < 0 && errno == EINTR);

        if (result < 0 && errno != ENODEV && errno != ESHUTDOWN)
        {
            ret = -errno;
            struct usbdevfs_getdriver driver = { .interface = g_qd_usb_interface };
            if (ioctl(fd, USBDEVFS_GETDRIVER, &driver) == 0)
            {
                ret = 0;
            }
            else
            {
                qd_log("Cannot restore USB driver: %s\n", strerror(-ret));
            }
        }
    }
    close(fd);
    g_qd_usb_restore_driver = 0;
    return ret;
}

/****************************** 数据发送 ******************************/

/**
 * @brief 按调用方给出的超时发送一个完整的 Bulk 请求。
 */
int qd_usb_send(int fd, const void *data, size_t length, unsigned timeout_ms)
{
    struct usbdevfs_bulktransfer bulk =
    {
        .ep = g_qd_usb_out,
        .len = length,
        .timeout = timeout_ms,
        .data = (void *)data,
    };
    int ret = ioctl(fd, USBDEVFS_BULK, &bulk);
    if (ret < 0 || (size_t)ret != length)
    {
        int error = errno;
        qd_log("USB Bulk OUT %d/%zu: %s\n", ret, length, ret < 0 ? strerror(error) : "short write");
        errno = error;
    }
    return ret;
}

/**
 * @brief 按原厂 3000 ms 超时发送 Bulk。
 */
int sendSync(int fd, const void *data, size_t length, int need_zlp)
{
    if (need_zlp)
    {
        errno = EINVAL;
        return -1;
    }
    return qd_usb_send(fd, data, length, 3000);
}

/****************************** 数据接收 ******************************/

/**
 * @brief 使用调用方原厂超时参数接收 Bulk。
 */
int recvSync(int fd, void *data, size_t length, unsigned timeout_ms)
{
    struct usbdevfs_bulktransfer bulk =
    {
        .ep = g_qd_usb_in,
        .len = length > QD_USB_BULK_BYTES ? QD_USB_BULK_BYTES : length,
        .timeout = timeout_ms,
        .data = data,
    };
    int ret = ioctl(fd, USBDEVFS_BULK, &bulk);
    if (ret < 0 && errno != ETIMEDOUT)
    {
        int error = errno;
        qd_log("USB Bulk IN: %s\n", strerror(error));
        errno = error;
    }
    return ret;
}
