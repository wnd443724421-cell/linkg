/**
 * @file rg255_at_device.c
 * @brief 根据USB身份识别RG255当前AT串口
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-01
 */

#include "rg255_at_device.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/****************************** 模块常量 ******************************/

#define RG255_USB_VENDOR_ID     0x2c7cU // Quectel USB厂商
#define RG255_USB_PRODUCT_ID    0x600bU // 当前RG255 USB组合
#define RG255_USB_AT_INTERFACE  0x03U   // 当前组合中的AT控制接口

/****************************** 内部辅助 ******************************/

/**
 * @brief 严格读取sysfs十六进制属性。
 */
static bool _rg255_at_read_hex(const char *directory, const char *name, unsigned int *value)
{
    char  path[PATH_MAX];
    char  extra;
    FILE *file;
    int   length;
    int   fields;

    length = snprintf(path, sizeof(path), "%s/%s", directory, name);
    if (length < 0 || (size_t)length >= sizeof(path))
    {
        return false;
    }

    file = fopen(path, "r");
    if (file == NULL)
    {
        return false;
    }

    fields = fscanf(file, "%x %c", value, &extra);
    (void)fclose(file);
    return fields == 1;
}

/**
 * @brief 沿真实父目录定位USB接口及所属模组，避免依赖tty编号和USB总线号。
 */
static int _rg255_at_matches(const char *sys_root, const char *name)
{
    char         path[PATH_MAX];
    char         parent[PATH_MAX];
    char        *separator;
    unsigned int interface;
    unsigned int vendor;
    unsigned int product;
    int          length;

    length = snprintf(path, sizeof(path), "%s/%s/device", sys_root, name);
    if (length < 0 || (size_t)length >= sizeof(path) || realpath(path, parent) == NULL)
    {
        return -ENODATA;
    }

    while ((separator = strrchr(parent, '/')) != NULL && separator != parent)
    {
        if (_rg255_at_read_hex(parent, "bInterfaceNumber", &interface))
        {
            if (interface != RG255_USB_AT_INTERFACE)
            {
                return false;
            }

            *separator = '\0';
            if (!_rg255_at_read_hex(parent, "idVendor", &vendor) ||
                !_rg255_at_read_hex(parent, "idProduct", &product))
            {
                return -ENODATA;
            }
            return vendor == RG255_USB_VENDOR_ID && product == RG255_USB_PRODUCT_ID;
        }

        *separator = '\0';
    }

    return -ENODATA;
}

/**
 * @brief 扫描当前sysfs，唯一匹配成功后才发布设备路径。
 */
static int _rg255_at_device_find(const char *sys_root, const char *dev_root, char *device, size_t size)
{
    struct dirent *entry;
    struct stat    status;
    DIR           *directory;
    char           candidate[PATH_MAX];
    const char    *digit;
    int            length;
    int            match;
    int            identity_error = 0;
    int            ret = -ENODEV;

    if (device == NULL || size == 0U)
    {
        return -EINVAL;
    }

    device[0] = '\0';
    directory = opendir(sys_root);
    if (directory == NULL)
    {
        return errno == ENOENT ? -ENODEV : -errno;
    }

    while (true)
    {
        errno = 0;
        entry = readdir(directory);
        if (entry == NULL)
        {
            if (errno != 0)
            {
                ret = -errno;
            }
            break;
        }

        if (strncmp(entry->d_name, "ttyUSB", 6U) != 0 || entry->d_name[6] == '\0')
        {
            continue;
        }

        digit = entry->d_name + 6;
        while (isdigit((unsigned char)*digit))
        {
            digit++;
        }
        if (*digit != '\0')
        {
            continue;
        }

        match = _rg255_at_matches(sys_root, entry->d_name);
        if (match < 0)
        {
            identity_error = match;
        }
        if (match <= 0)
        {
            continue;
        }

        length = snprintf(candidate, sizeof(candidate), "%s/%s", dev_root, entry->d_name);
        if (length < 0 || (size_t)length >= sizeof(candidate))
        {
            ret = -ENAMETOOLONG;
            break;
        }
        if (stat(candidate, &status) != 0 || !S_ISCHR(status.st_mode))
        {
            continue;
        }
        if (ret == 0)
        {
            ret = -ENOTUNIQ;
            break;
        }
        if ((size_t)length >= size)
        {
            ret = -ENOSPC;
            break;
        }

        memcpy(device, candidate, (size_t)length + 1U);
        ret = 0;
    }

    (void)closedir(directory);
    if ((ret == 0 || ret == -ENODEV) && identity_error != 0)
    {
        ret = identity_error;
    }
    if (ret != 0)
    {
        device[0] = '\0';
    }
    return ret;
}

/****************************** 设备识别 ******************************/

/**
 * @brief 每次打开前重新解析AT节点；多个匹配模组返回ENOTUNIQ。
 */
int rg255_at_device_find(char *device, size_t size)
{
    return _rg255_at_device_find("/sys/class/tty", "/dev", device, size);
}
