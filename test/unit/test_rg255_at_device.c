/**
 * @file test_rg255_at_device.c
 * @brief RG255 USB身份匹配及重枚举回归
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-01
 */

#define _XOPEN_SOURCE 700 // realpath及nftw接口

#include <assert.h>
#include <ftw.h>
#include <stdarg.h>
#include <unistd.h>

#include "../../platform/cellular/rg255/rg255_at_device.c"

static char g_test_root[] = "/tmp/linkg-at-device-XXXXXX";
static char g_test_sys[PATH_MAX];
static char g_test_dev[PATH_MAX];

/**
 * @brief 构造有长度检查的临时路径。
 */
static void _test_path(char *path, const char *format, ...)
{
    va_list args;
    int     length;

    va_start(args, format);
    length = vsnprintf(path, PATH_MAX, format, args);
    va_end(args);
    assert(length > 0 && length < PATH_MAX);
}

/**
 * @brief 写入模拟USB属性。
 */
static void _test_write(const char *directory, const char *name, const char *value)
{
    char  path[PATH_MAX];
    FILE *file;

    _test_path(path, "%s/%s", directory, name);
    file = fopen(path, "w");
    assert(file != NULL);
    assert(fputs(value, file) >= 0);
    assert(fclose(file) == 0);
}

/**
 * @brief 创建带有真实父目录关系的sysfs和字符设备替身。
 */
static void _test_add(const char *name, const char *vendor, const char *product, const char *interface)
{
    char usb[PATH_MAX];
    char port[PATH_MAX];
    char path[PATH_MAX];

    _test_path(usb, "%s/usb-%s", g_test_root, name);
    assert(mkdir(usb, 0700) == 0);
    _test_write(usb, "idVendor", vendor);
    _test_write(usb, "idProduct", product);
    _test_path(port, "%s/interface", usb);
    assert(mkdir(port, 0700) == 0);
    _test_write(port, "bInterfaceNumber", interface);
    _test_path(path, "%s/device", port);
    assert(symlink(port, path) == 0);
    _test_path(path, "%s/%s", g_test_sys, name);
    assert(symlink(port, path) == 0);
    _test_path(path, "%s/%s", g_test_dev, name);
    assert(symlink("/dev/null", path) == 0);
}

/**
 * @brief 仅删除本测试创建的临时树。
 */
static int _test_remove(const char *path, const struct stat *status, int type, struct FTW *walk)
{
    (void)status;
    (void)type;
    (void)walk;
    return remove(path);
}

/**
 * @brief 覆盖编号变化、错误身份、缺失属性、多候选及设备消失。
 */
int main(void)
{
    char device[PATH_MAX];
    char source[PATH_MAX];
    char target[PATH_MAX];

    assert(mkdtemp(g_test_root) != NULL);
    _test_path(g_test_sys, "%s/tty", g_test_root);
    _test_path(g_test_dev, "%s/dev", g_test_root);
    assert(mkdir(g_test_sys, 0700) == 0);
    assert(mkdir(g_test_dev, 0700) == 0);
    assert(_rg255_at_device_find(g_test_sys, g_test_dev, NULL, 1) == -EINVAL);
    assert(_rg255_at_device_find(g_test_sys, g_test_dev, device, 0) == -EINVAL);
    assert(_rg255_at_device_find(g_test_sys, g_test_dev, device, sizeof(device)) == -ENODEV);
    assert(device[0] == '\0');

    _test_add("ttyUSB1", "2c7c\n", "600b\n", "03\n");
    assert(_rg255_at_device_find(g_test_sys, g_test_dev, device, sizeof(device)) == 0);
    _test_path(target, "%s/ttyUSB1", g_test_dev);
    assert(strcmp(device, target) == 0);
    assert(_rg255_at_device_find(g_test_sys, g_test_dev, device, 2) == -ENOSPC);
    assert(device[0] == '\0');

    _test_path(source, "%s/ttyUSB1", g_test_sys);
    _test_path(target, "%s/ttyUSB7", g_test_sys);
    assert(rename(source, target) == 0);
    _test_path(source, "%s/ttyUSB1", g_test_dev);
    _test_path(target, "%s/ttyUSB7", g_test_dev);
    assert(rename(source, target) == 0);
    _test_add("ttyUSB0", "2c7c", "600b", "02");
    _test_add("ttyUSB2", "2c7c", "600b", "04");
    _test_add("ttyUSB3", "1234", "600b", "03");
    _test_add("ttyUSB4", "2c7c", "1234", "03");
    assert(_rg255_at_device_find(g_test_sys, g_test_dev, device, sizeof(device)) == 0);
    assert(strcmp(device, target) == 0);

    _test_add("ttyUSB8", "2c7c", "600b", "03");
    assert(_rg255_at_device_find(g_test_sys, g_test_dev, device, sizeof(device)) == -ENOTUNIQ);
    assert(device[0] == '\0');
    _test_path(source, "%s/ttyUSB8", g_test_sys);
    assert(unlink(source) == 0);

    _test_path(source, "%s/usb-ttyUSB1/idProduct", g_test_root);
    assert(unlink(source) == 0);
    assert(_rg255_at_device_find(g_test_sys, g_test_dev, device, sizeof(device)) == -ENODATA);
    _test_path(source, "%s/usb-ttyUSB1", g_test_root);
    _test_write(source, "idProduct", "600b garbage");
    assert(_rg255_at_device_find(g_test_sys, g_test_dev, device, sizeof(device)) == -ENODATA);
    _test_write(source, "idProduct", "600B");

    _test_path(source, "%s/ttyUSB7", g_test_sys);
    assert(unlink(source) == 0);
    assert(_rg255_at_device_find(g_test_sys, g_test_dev, device, sizeof(device)) == -ENODEV);
    assert(device[0] == '\0');
    assert(nftw(g_test_root, _test_remove, 16, FTW_DEPTH | FTW_PHYS) == 0);
    puts("RG255 AT identity and re-enumeration regression passed");
    return 0;
}
