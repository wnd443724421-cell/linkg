/**
 * @file upgrade.c
 * @brief RG255AA-CN 下载模式切换、升级及版本回读
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-07
 *
 * Upgrade sequencing derived from Quectel QDloader V1.2.0.
 * Copyright (c) 2016 - 2021 Quectel Wireless Solution, Co., Ltd.
 * All Rights Reserved. Quectel Wireless Solution Proprietary and Confidential.
 */
#include "upgrade.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/file.h>
#include <time.h>

#include "std_c.h"
#include "FBFDownloader/BinFile.h"
#include "usbfs/usbfs.h"

/****************************** 模块常量 ******************************/

#define QD_SCAN_POLLS        50                         // 原厂枚举轮询次数
#define QD_SCAN_INTERVAL_US  (200 * 1000)               // 原厂枚举轮询间隔
#define QD_REBOOT_POLLS      100                        // 原厂旧 USB 节点消失轮询次数
#define QD_REBOOT_INTERVAL_US (10 * 1000)               // 原厂旧节点轮询间隔
#define QD_POST_FLASH_WAIT_S 150                        // 原厂刷写完成固定等待
#define QD_AT_TIMEOUT_MS     1000                       // 原厂 AT 接收超时
#define QD_LOCK_PATH         "/var/lock/linkg-qdloader.lock" // 本机升级互斥锁
#define QD_AT_REVISION       "Revision: "               // ATI 版本行前缀

/****************************** 全局上下文 ******************************/

static struct timespec g_qd_start;  // 单调时钟，供日志记录耗时
static long long g_qd_total_bytes;  // 当前 WTP 图像长度
static long long g_qd_written_bytes; // 当前 WTP 烧录进度

/****************************** 状态查询 ******************************/

/**
 * @brief 按单调时间记录升级事件。
 */
void qd_log(const char *format, ...)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long long elapsed_ms = (now.tv_sec - g_qd_start.tv_sec) * 1000LL +
                           (now.tv_nsec - g_qd_start.tv_nsec) / 1000000;
    printf("[%03lld:%03lld] ", elapsed_ms / 1000, elapsed_ms % 1000);
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    fflush(stdout);
}

/**
 * @brief 记录当前 WTP 图像的总字节数。
 */
void set_transfer_allbytes(long long bytes)
{
    g_qd_written_bytes = 0;
    g_qd_total_bytes = bytes;
}

/**
 * @brief 记录原厂 WTP 烧录阶段的进度。
 */
void update_transfer_bytes(long long bytes)
{
    g_qd_written_bytes += bytes;
    if (bytes && g_qd_total_bytes > 0)
    {
        long long percent = g_qd_written_bytes * 100 / g_qd_total_bytes;
        qd_log("Flash progress: %lld%%\n", percent < 100 ? percent : 99);
    }
}

/****************************** 内部辅助 ******************************/

/**
 * @brief 按原厂枚举周期等待选中的物理 USB 端口。
 */
static int qd_wait_usb(const char *port, int mode, qd_usb_device_t *device)
{
    for (int attempt = 0; attempt < QD_SCAN_POLLS; attempt++)
    {
        int ret = qd_usb_scan(port, mode, device);
        if (ret != 0)
        {
            return ret > 0 ? 0 : ret;
        }
        usleep(QD_SCAN_INTERVAL_US);
    }
    return -ENODEV;
}

/**
 * @brief 按原厂 ATI 接收超时回读完整版本及 OK。
 */
static int qd_read_revision(int fd, const char *expected)
{
    const char command[] = "ATI\r";
    char line[256];
    char buffer[256];
    size_t length = 0;
    int matches = 0;
    int ok = 0;

    if (sendSync(fd, command, sizeof(command) - 1, 0) != sizeof(command) - 1)
    {
        return -EIO;
    }

    int count;
    while ((count = recvSync(fd, buffer, sizeof(buffer), QD_AT_TIMEOUT_MS)) > 0)
    {
        for (int i = 0; i < count; i++)
        {
            if (buffer[i] == '\r' || buffer[i] == '\n')
            {
                line[length] = '\0';
                if (strncmp(line, QD_AT_REVISION, sizeof(QD_AT_REVISION) - 1) == 0)
                {
                    const char *revision = line + sizeof(QD_AT_REVISION) - 1;
                    qd_log("ATI Revision: %s\n", revision);
                    matches = *revision != '\0' && (!expected || strcmp(revision, expected) == 0);
                }
                ok |= strcmp(line, "OK") == 0;
                length = 0;
            }
            else if (length < sizeof(line) - 1)
            {
                line[length++] = buffer[i];
            }
        }
    }
    return matches && ok ? 0 : -EIO;
}

/**
 * @brief 按原厂命令顺序切换至下载模式，避免在日志写入 IMEI。
 */
static int qd_switch_download(int fd, const char *node)
{
    const char command[] = "AT+QDownLOAD=1\r";
    char buffer[256];

    sendSync(fd, "ATI\r", 4, 0);
    sendSync(fd, "AT+EGMR=0,5\r", 12, 0);
    sendSync(fd, "AT+EGMR=0,7\r", 12, 0);

    int sent = 0;
    for (int attempt = 0; attempt < 10 && access(node, F_OK) == 0; ++attempt)
    {
        qd_log("AT > AT+QDownLOAD=1\n");
        if (sendSync(fd, command, sizeof(command) - 1, 0) != sizeof(command) - 1)
        {
            break;
        }
        sent = 1;
        int count;
        do
        {
            count = recvSync(fd, buffer, sizeof(buffer), QD_AT_TIMEOUT_MS);
        } while (count > 0);
        if (errno != ETIMEDOUT)
        {
            sleep(1);
            break;
        }

    }
    return sent ? 0 : -EIO;
}

/**
 * @brief 在选定 USB 端口完成 ROM 接力、Flash 烧录和版本回读。
 */
static int qd_run(const char *port, const char *revision, int version_only)
{
    qd_usb_device_t device;
    int mode = (version_only || port == NULL) ? QD_USB_NORMAL : -1;
    int ret = qd_wait_usb(port, mode, &device);
    if (ret < 0)
    {
        qd_log("RG255AA-CN scan: %s\n", strerror(-ret));
        return ret;
    }
    char selected[sizeof(device.port)];
    memcpy(selected, device.port, sizeof(selected));
    qd_log("Selected USB port %s at %s\n", selected, device.node);

    if (version_only || device.mode == QD_USB_NORMAL)
    {
        int fd = qd_usb_open(&device);
        if (fd < 0)
        {
            qd_log("Cannot open USB %s: %s\n", device.node, strerror(-fd));
            return fd;
        }
        ret = version_only ? qd_read_revision(fd, NULL) : qd_switch_download(fd, device.node);
        int close_ret = qd_usb_close(fd);
        if (ret == 0)
        {
            ret = close_ret;
        }
        if (ret < 0 || version_only)
        {
            return ret;
        }
        ret = qd_wait_usb(selected, QD_USB_DOWNLOAD, &device);
        if (ret < 0)
        {
            qd_log("Download USB enumeration failed: %s\n", strerror(-ret));
            return ret;
        }
    }

    int rom_completed = 0;
    do
    {
        qd_log("Download USB enumerated: %s %s\n", selected, device.node);
        int fd = qd_usb_open(&device);
        if (fd < 0)
        {
            qd_log("Cannot open download USB %s: %s\n", device.node, strerror(-fd));
            return fd;
        }
        ret = fbfdownloader_main(fd);
        int close_ret = qd_usb_close(fd);
        if (ret < 0)
        {
            return ret;
        }
        if (close_ret < 0)
        {
            return close_ret;
        }
        for (int i = 0; i < QD_REBOOT_POLLS && access(device.node, F_OK) == 0; ++i)
        {
            usleep(QD_REBOOT_INTERVAL_US);
        }
        if (ret == 10)
        {
            unsigned previous_address = device.address;
            if (rom_completed)
            {
                qd_log("WTP ROM stage repeated without entering the loader\n");
                return -EIO;
            }
            rom_completed = 1;
            ret = qd_wait_usb(selected, QD_USB_DOWNLOAD, &device);
            if (ret == 0 && device.address == previous_address)
            {
                qd_log("WTP ROM stage did not re-enumerate\n");
                return -EIO;
            }
            if (ret < 0)
            {
                qd_log("Loader USB enumeration failed: %s\n", strerror(-ret));
                return ret;
            }
            ret = 10;
        }
    } while (ret == 10);

    qd_log("Waiting %d seconds before ATI\n", QD_POST_FLASH_WAIT_S);
    sleep(QD_POST_FLASH_WAIT_S);

    ret = qd_wait_usb(selected, QD_USB_NORMAL, &device);
    if (ret < 0)
    {
        qd_log("Normal USB enumeration failed: %s\n", strerror(-ret));
        return ret;
    }
    qd_log("Normal USB found after vendor wait: %s %s\n", selected, device.node);
    int fd = qd_usb_open(&device);
    if (fd < 0)
    {
        qd_log("Cannot reopen normal USB %s: %s\n", device.node, strerror(-fd));
        return fd;
    }
    ret = qd_read_revision(fd, revision);
    int close_ret = qd_usb_close(fd);
    return ret == 0 ? close_ret : ret;
}

/****************************** 生命周期 ******************************/

/**
 * @brief 预检固件并执行本机独占升级。
 */
int qd_upgrade(FILE *firmware, const char *port, const char *revision, int check_only, int version_only)
{
    clock_gettime(CLOCK_MONOTONIC, &g_qd_start);
    qd_log("LinkG QDloader 1.0.0 for RG255AA-CN\n");
    if (!version_only)
    {
        if (!fbfdownloader_read_map(firmware))
        {
            qd_log("Invalid or incomplete RG255AA-CN FBF image\n");
            return -EINVAL;
        }
        if (check_only)
        {
            qd_log("RG255AA-CN FBF structure and model verified\n");
            return 0;
        }
    }

    int lock = open(QD_LOCK_PATH, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock < 0)
    {
        qd_log("Cannot open upgrade lock: %s\n", strerror(errno));
        return -errno;
    }
    if (flock(lock, LOCK_EX | LOCK_NB) < 0)
    {
        int error = errno;
        qd_log("Cannot acquire upgrade lock: %s\n", strerror(error));
        close(lock);
        return -error;
    }

    int ret = qd_run(port, revision, version_only);
    qd_log("%s %s\n", version_only ? "Version query" : "Module upgrade", ret == 0 ? "completed" : "failed");
    close(lock);
    return ret;
}
