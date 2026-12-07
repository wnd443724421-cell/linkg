/**
 * @file usbfs.h
 * @brief RG255AA-CN USB 发现、接口占用与 Bulk I/O
 */
#ifndef QDLOADER_USBFS_H
#define QDLOADER_USBFS_H

#include <stddef.h>

typedef enum
{
    QD_USB_NORMAL,   // RG255AA-CN 正常运行态
    QD_USB_DOWNLOAD, // ASR 下载态
} qd_usb_mode_t;

typedef struct
{
    char          port[64]; // USB 物理端口名
    char          node[32]; // USBFS 设备节点
    unsigned      bus;      // USB 总线号
    unsigned      address;  // 当前设备地址
    qd_usb_mode_t mode;     // 当前枚举模式
} qd_usb_device_t;

int qd_usb_scan(const char *port, int mode, qd_usb_device_t *device);
int qd_usb_is_onboard(const qd_usb_device_t *device);
int qd_usb_at_ready(const qd_usb_device_t *device);
int qd_usb_open(const qd_usb_device_t *device);
int qd_usb_close(int fd);
int qd_usb_send(int fd, const void *data, size_t length, unsigned timeout_ms);
int sendSync(int fd, const void *data, size_t length, int need_zlp);
int recvSync(int fd, void *data, size_t length, unsigned timeout_ms);

#endif
