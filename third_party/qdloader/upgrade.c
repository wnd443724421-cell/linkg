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

#define QD_SCAN_POLLS         50                             // 原厂枚举轮询次数
#define QD_SCAN_INTERVAL_US   (200 * 1000)                   // 原厂枚举轮询间隔
#define QD_REBOOT_POLLS       100                            // 原厂旧 USB 节点消失轮询次数
#define QD_REBOOT_INTERVAL_US (10 * 1000)                    // 原厂旧节点轮询间隔
#define QD_ROM_REENUM_MAX_MS  11000                          // ROM 退出与 Loader 枚举共用的等待预算
#define QD_DOWNLOAD_MAX_MS    50000                          // 下载切换命令和持续 AT 回包的总预算
#define QD_AT_WRITE_MS        3000                           // 单次 AT 发送预算
#define QD_AT_RESTORE_MAX_MS  2000                           // 查询结束后的 AT 驱动恢复预算
#define QD_POST_FLASH_MAX_MS  165000                         // 慢启动时的 USB 与 ATI 总等待预算
#define QD_AT_RETRY_US        (500 * 1000)                   // 版本回读失败后的重试间隔
#define QD_AT_TIMEOUT_MS      1000                           // 单次 AT 响应预算
#define QD_LOCK_PATH          "/var/lock/linkg-qdloader.lock"  // 本机升级互斥锁
#define QD_AT_REVISION        "Revision: "                   // ATI 版本行前缀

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
 * @brief 读取单调时钟毫秒数，用于限制轮询和单次 AT 响应。
 */
static long long qd_now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000LL + now.tv_nsec / 1000000;
}

/**
 * @brief 等待同一端口上的新下载实例，允许 ROM 在等待期间继续存在。
 */
static int qd_wait_rom_loader(qd_usb_device_t *previous)
{
    long long deadline = qd_now_ms() + QD_ROM_REENUM_MAX_MS;

    while (qd_now_ms() < deadline)
    {
        qd_usb_device_t device;
        int ret = qd_usb_scan(previous->port, QD_USB_DOWNLOAD, &device);

        if (ret < 0)
        {
            return ret;
        }
        if (ret > 0 && (device.bus != previous->bus || device.address != previous->address))
        {
            *previous = device;
            return 0;
        }
        usleep(QD_SCAN_INTERVAL_US);
    }

    qd_log("WTP ROM stage did not re-enumerate on %s within %u ms\n",
           previous->port, QD_ROM_REENUM_MAX_MS);
    return -ETIMEDOUT;
}

/**
 * @brief 版本查询结束后确认原 USB 实例的 AT 字符设备已恢复。
 */
static int qd_wait_at_restore(const qd_usb_device_t *expected)
{
    long long deadline = qd_now_ms() + QD_AT_RESTORE_MAX_MS;

    while (qd_now_ms() < deadline)
    {
        if (qd_usb_at_ready(expected))
        {
            return 0;
        }
        usleep(QD_SCAN_INTERVAL_US);
    }

    qd_log("AT driver or tty did not recover on %s after version query\n", expected->port);
    return -ETIMEDOUT;
}

/**
 * @brief 读到含完整 Revision 行的 ATI 终止 OK 后立即返回。
 */
static int qd_read_revision(int fd, const char *expected)
{
    const char command[] = "ATI\r";
    char line[256];
    char buffer[256];
    char revision[256] = {0};
    size_t length = 0;
    int overflow = 0;

    if (sendSync(fd, command, sizeof(command) - 1, 0) != sizeof(command) - 1)
    {
        return -EIO;
    }

    long long deadline = qd_now_ms() + QD_AT_TIMEOUT_MS;
    long long remaining;
    while ((remaining = deadline - qd_now_ms()) > 0)
    {
        int count = recvSync(fd, buffer, sizeof(buffer), (unsigned)remaining);
        if (count < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return -errno;
        }
        if (count == 0)
        {
            break;
        }

        for (int i = 0; i < count; i++)
        {
            if (buffer[i] != '\r' && buffer[i] != '\n')
            {
                if (length < sizeof(line) - 1 && buffer[i] != '\0')
                {
                    line[length++] = buffer[i];
                }
                else
                {
                    overflow = 1;
                }
                continue;
            }

            line[length] = '\0';
            if (!overflow && strncmp(line, QD_AT_REVISION, sizeof(QD_AT_REVISION) - 1) == 0)
            {
                strcpy(revision, line + sizeof(QD_AT_REVISION) - 1);
            }
            else if (!overflow && strcmp(line, "OK") == 0)
            {
                if (!revision[0])
                {
                    return -ENODATA;
                }
                if (expected && strcmp(revision, expected) != 0)
                {
                    qd_log("ATI revision mismatch: got %s, expected %s\n", revision, expected);
                    return -ESTALE;
                }
                qd_log("ATI Revision: %s\n", revision);
                return 0;
            }
            else if (!overflow && (strcmp(line, "ERROR") == 0 ||
                                   strncmp(line, "+CME ERROR:", 11) == 0))
            {
                return -EIO;
            }
            length = 0;
            overflow = 0;
        }
    }
    return -ETIMEDOUT;
}

/**
 * @brief 等待同一物理端口的正常 USB、AT 回读和驱动恢复。
 */
static int qd_wait_post_flash(const char *port, const char *revision)
{
    long long deadline = qd_now_ms() + QD_POST_FLASH_MAX_MS;
    qd_usb_device_t verified_device;
    int verified = 0;
    int enumerated = 0;
    int last_error = -ENODEV;

    qd_log("Waiting for normal USB and ATI (up to %u ms)\n", QD_POST_FLASH_MAX_MS);
    while (qd_now_ms() < deadline)
    {
        qd_usb_device_t device;
        int ret = qd_usb_scan(port, QD_USB_NORMAL, &device);
        if (ret <= 0)
        {
            verified = 0;
        }
        else
        {
            if (!enumerated)
            {
                qd_log("Normal USB enumerated: %s %s\n", device.port, device.node);
                enumerated = 1;
                last_error = -EAGAIN;
            }
            if (verified && (device.bus != verified_device.bus ||
                             device.address != verified_device.address))
            {
                verified = 0;
            }
            if (qd_usb_at_ready(&device))
            {
                if (verified)
                {
                    qd_log("AT tty ready on %s after ATI\n", device.port);
                    return 0;
                }

                int fd = qd_usb_open(&device);
                if (fd >= 0)
                {
                    ret = qd_read_revision(fd, revision);
                    int close_ret = qd_usb_close(fd);
                    if (close_ret < 0)
                    {
                        return close_ret;
                    }
                    if (ret == 0)
                    {
                        verified_device = device;
                        verified = 1;
                        last_error = -EAGAIN;
                        continue;
                    }
                }
                else
                {
                    ret = fd;
                }
                last_error = ret;
                usleep(QD_AT_RETRY_US);
                continue;
            }
        }
        usleep(QD_SCAN_INTERVAL_US);
    }

    qd_log("Post-flash USB/ATI readiness timed out on %s: %s\n", port, strerror(-last_error));
    return -ETIMEDOUT;
}

/**
 * @brief 按原厂命令顺序切换至下载模式，避免在日志写入 IMEI。
 */
static int qd_switch_download(int fd, const char *node)
{
    const char command[] = "AT+QDownLOAD=1\r";
    char buffer[256];
    long long deadline = qd_now_ms() + QD_DOWNLOAD_MAX_MS;

    sendSync(fd, "ATI\r", 4, 0);
    sendSync(fd, "AT+EGMR=0,5\r", 12, 0);
    sendSync(fd, "AT+EGMR=0,7\r", 12, 0);

    int sent = 0;
    for (int attempt = 0; attempt < 10 && access(node, F_OK) == 0; ++attempt)
    {
        long long remaining = deadline - qd_now_ms();
        if (remaining <= 0)
        {
            break;
        }

        unsigned timeout = remaining < QD_AT_WRITE_MS ? (unsigned)remaining : QD_AT_WRITE_MS;
        qd_log("AT > AT+QDownLOAD=1\n");
        if (qd_usb_send(fd, command, sizeof(command) - 1, timeout) != sizeof(command) - 1)
        {
            break;
        }
        sent = 1;

        int count = 0;
        while ((remaining = deadline - qd_now_ms()) > 0)
        {
            timeout = remaining < QD_AT_TIMEOUT_MS ? (unsigned)remaining : QD_AT_TIMEOUT_MS;
            count = recvSync(fd, buffer, sizeof(buffer), timeout);
            if (count <= 0)
            {
                break;
            }
        }
        if (remaining <= 0)
        {
            break;
        }
        if (count == 0 || errno != ETIMEDOUT)
        {
            usleep((useconds_t)(remaining < 1000 ? remaining : 1000) * 1000);
            break;
        }
    }

    if (qd_now_ms() >= deadline && access(node, F_OK) == 0)
    {
        qd_log("Download mode switch timed out while the normal USB device was present\n");
        return -ETIMEDOUT;
    }

    return sent ? 0 : -EIO;
}

/**
 * @brief 在选定 USB 端口完成 ROM 接力、Flash 烧录和版本回读。
 */
static int qd_run(const char *port, const char *revision, int version_only, qd_flash_state_t *flash_state)
{
    qd_usb_device_t device;
    int mode = version_only ? QD_USB_NORMAL : -1;
    int ret = qd_wait_usb(port, mode, &device);
    if (ret < 0)
    {
        qd_log("RG255AA-CN scan: %s\n", strerror(-ret));
        return ret;
    }
    if (port == NULL && device.mode == QD_USB_DOWNLOAD && !qd_usb_is_onboard(&device))
    {
        qd_log("Download USB at %s is outside the LinkG modem port; verify the device and pass -s\n",
               device.port);
        return -ENODEV;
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
        if (ret < 0)
        {
            return ret;
        }
        if (version_only)
        {
            return qd_wait_at_restore(&device);
        }
        ret = qd_wait_usb(selected, QD_USB_DOWNLOAD, &device);
        if (ret < 0)
        {
            qd_log("Download USB enumeration failed: %s\n", strerror(-ret));
            return ret;
        }
    }
    else
    {
        qd_log("Starting from download mode; prior Flash contents are unverified\n");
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
        ret = fbfdownloader_main(fd, flash_state);
        int close_ret = qd_usb_close(fd);
        if (ret < 0)
        {
            return ret;
        }
        if (close_ret < 0)
        {
            return close_ret;
        }
        if (ret == 10)
        {
            if (rom_completed)
            {
                qd_log("WTP ROM stage repeated without entering the loader\n");
                return -EIO;
            }
            rom_completed = 1;

            int wait_ret = qd_wait_rom_loader(&device);
            if (wait_ret < 0)
            {
                qd_log("Loader USB enumeration failed: %s\n", strerror(-wait_ret));
                return wait_ret;
            }
        }
        else
        {
            for (int i = 0; i < QD_REBOOT_POLLS && access(device.node, F_OK) == 0; ++i)
            {
                usleep(QD_REBOOT_INTERVAL_US);
            }
        }
    } while (ret == 10);

    return qd_wait_post_flash(selected, revision);
}

/****************************** 生命周期 ******************************/

/**
 * @brief 预检固件并执行本机独占升级。
 */
qd_exit_code_t qd_upgrade(FILE *firmware, const char *port, const char *revision, int check_only, int version_only)
{
    clock_gettime(CLOCK_MONOTONIC, &g_qd_start);
    qd_log("LinkG QDloader 1.0.0 for RG255AA-CN\n");
    if (!version_only)
    {
        if (!fbfdownloader_read_map(firmware))
        {
            qd_log("Invalid or incomplete RG255AA-CN FBF image\n");
            return QD_EXIT_FAILURE;
        }
        if (check_only)
        {
            qd_log("RG255AA-CN FBF structure and model verified\n");
            return QD_EXIT_SUCCESS;
        }
    }

    int lock = open(QD_LOCK_PATH, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock < 0)
    {
        qd_log("Cannot open upgrade lock: %s\n", strerror(errno));
        return QD_EXIT_FAILURE;
    }
    if (flock(lock, LOCK_EX | LOCK_NB) < 0)
    {
        int error = errno;
        qd_log("Cannot acquire upgrade lock: %s\n", strerror(error));
        close(lock);
        return QD_EXIT_FAILURE;
    }

    qd_flash_state_t flash_state = QD_FLASH_NOT_STARTED;
    int ret = qd_run(port, revision, version_only, &flash_state);
    close(lock);
    if (ret == 0)
    {
        qd_log("%s completed\n", version_only ? "Version query" : "Module upgrade");
        return QD_EXIT_SUCCESS;
    }
    if (flash_state == QD_FLASH_UNKNOWN)
    {
        qd_log("Module upgrade failed (%d): final Flash state unknown\n", ret);
        return QD_EXIT_FLASH_UNKNOWN;
    }
    if (flash_state == QD_FLASH_COMPLETED)
    {
        qd_log("Flash completed, but modem recovery or verification failed (%d)\n", ret);
        return QD_EXIT_RECOVERY_FAILED;
    }

    qd_log("%s failed (%d)\n", version_only ? "Version query" : "Module upgrade", ret);
    return QD_EXIT_FAILURE;
}
