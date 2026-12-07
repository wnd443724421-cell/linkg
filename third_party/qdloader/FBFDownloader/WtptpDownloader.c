/******************************************************************************
  @file    WtptpDownloader.c
  @brief   WtptpDownloader.

  DESCRIPTION
  QDloader Tool for USB and PCIE of Quectel wireless cellular modules.

  INITIALIZATION AND SEQUENCING REQUIREMENTS
  None.

  ---------------------------------------------------------------------------
  Copyright (c) 2016 - 2021 Quectel Wireless Solution, Co., Ltd.  All Rights Reserved.
  Quectel Wireless Solution Proprietary and Confidential.
  ---------------------------------------------------------------------------
******************************************************************************/
#include "../std_c.h"
#include "../usbfs/usbfs.h"
#include "BinFile.h"
#include "wtp.h"

#include <errno.h>
#include <stddef.h>
#include <time.h>

#define _T
#define QD_WTP_WRITE_MS       3000   // 原厂单次 Bulk 发送超时
#define QD_WTP_READ_MS        5000   // 原厂单次 Bulk 接收超时
#define QD_WTP_FLASH_POLL_MS   500   // 原厂无待处理消息时的轮询间隔
#define QD_WTP_FLASH_WAIT_MS 300000  // Flash 完成通知的主机侧异常上限
static const NOTIFICATIONTABLE WTPTPNotificationMsg[] = {{PlatformBusy, _T("Platform is busy")},
                                                         {PlatformReady, _T("Platform is Ready")},
                                                         {PlatformResetBBT, _T("Reset BBT")},
                                                         {PlatformEraseAllFlash, _T("Erase All flash begin")},
                                                         {PlatformDisconnect, _T("platform is disconnect")},
                                                         {PlatformEraseAllFlashDone, _T("Erase All flash done")},
                                                         {PlatformEraseAllFlashWithoutBurn, _T("Erase All flash without burning begin")},
                                                         {PlatformEraseAllFlashWithoutBurnDone, _T("Erase All flash without burning Done")},
                                                         {PlatformFuseOperationStart, _T("Platform Fuse Operation Start")},
                                                         {PlatformFuseOperationDone, _T("Platform Fuse Operation Done")},
                                                         {PlatformUEInfoStart, _T("Platform UE Info Operation Start")},
                                                         {PlatformUEInfoDone, _T("Platform UE Info Operation Done")}};
static WTPSTATUS gWtpStatus;

static unsigned int update_size = 0;

/**
 * @brief 将原厂单次 USB 超时限制在 Flash 轮询的剩余时间内。
 */
static unsigned qd_wtp_timeout_ms(uint64_t deadline_ms, unsigned request_ms)
{
    if (deadline_ms == 0)
    {
        return request_ms;
    }

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t now_ms = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    if (now_ms >= deadline_ms)
    {
        return 0;
    }
    uint64_t remaining_ms = deadline_ms - now_ms;
    return remaining_ms < request_ms ? (unsigned)remaining_ms : request_ms;
}

static int WriteUSB(struct CBinFileWtp *me, WTPCOMMAND *pWtpCmd, size_t dwSize, unsigned timeout_ms)
{
    int ret = qd_usb_send(me->usbfd, pWtpCmd, dwSize, timeout_ms);
    return ret >= 0 && (size_t)ret == dwSize;
}

static int WriteUSBWithNoRsp(struct CBinFileWtp *me, BYTE *pData, size_t dwSize)
{
    int ret = sendSync(me->usbfd, pData, dwSize, 0);
    return ret >= 0 && (size_t)ret == dwSize;
}

/**
 * @brief 验证响应命令及完整性，保留 PREAMBLE 的短回复格式。
 */
static int ReadUSB(struct CBinFileWtp *me, WTPSTATUS *status, uint8_t command, unsigned timeout_ms)
{
    const size_t header_size = offsetof(WTPSTATUS, Data);
    // PREAMBLE 握手只读取 CMD、SEQ、CID 和 Status。
    size_t minimum = command == PREAMBLE ? offsetof(WTPSTATUS, Flags) : header_size;
    int received = recvSync(me->usbfd, status, DATALENGTH, timeout_ms);
    if (received < 0)
    {
        return FALSE;
    }
    if ((size_t)received < minimum ||
        (command != PREAMBLE && (size_t)received - header_size < status->DLEN))
    {
        dprintf("CMD: 0x%x - incomplete WTP response (%d bytes)\n", command, received);
        return FALSE;
    }
    if (status->CMD != command)
    {
        dprintf("CMD: 0x%x - unexpected WTP response 0x%x\n", command, status->CMD);
        return FALSE;
    }
    return TRUE;
}

static int SendWtpMessage(struct CBinFileWtp *me, WTPCOMMAND *pWtpCmd, WTPSTATUS *pWtpStatus, uint64_t deadline_ms)
{
    size_t dwSize = pWtpCmd->CMD == PREAMBLE ? 4 : 8 + le32toh(pWtpCmd->LEN);
    unsigned timeout_ms = qd_wtp_timeout_ms(deadline_ms, QD_WTP_WRITE_MS);
    if (!timeout_ms || !WriteUSB(me, pWtpCmd, dwSize, timeout_ms))
    {
        dprintf("CMD: 0x%x - WriteUSB failed\n", pWtpCmd->CMD);
        return FALSE;
    }

    timeout_ms = qd_wtp_timeout_ms(deadline_ms, QD_WTP_READ_MS);
    if (!timeout_ms || !ReadUSB(me, pWtpStatus, pWtpCmd->CMD, timeout_ms))
    {
        dprintf("CMD: 0x%x - ReadUSB failed\n", pWtpCmd->CMD);
        return FALSE;
    }

    if (pWtpCmd->CMD == PREAMBLE || pWtpStatus->Status == ACK ||
        (pWtpCmd->CMD == MESSAGE && pWtpStatus->Status == NACK))
    {
        return TRUE;
    }
    dprintf("CMD: 0x%x - Get Status %d failed\n", pWtpCmd->CMD, pWtpStatus->Status);
    return FALSE;
}

static int SendPreamble(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus)
{
    int IsOk;
    WTPCOMMAND WtpCmd = {PREAMBLE, 0xD3, 0x02, 0x2B, htole32(0x00D3022B), {0}};

    dprintf("WtpCmd: %s\n", __func__);
    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus, 0);
    if (IsOk)
    {
        IsOk = (pWtpStatus->Status == ACK && pWtpStatus->SEQ != 0xD3 && pWtpStatus->CID != 0x02);
    }

    return IsOk;
}

static int GetWtpMessage(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus, uint64_t deadline_ms)
{
    WTPCOMMAND WtpCmd = {MESSAGE, 0, 0x00, 0x00, htole32(0x00000000), {0}};

    if (!SendWtpMessage(me, &WtpCmd, pWtpStatus, deadline_ms))
    {
        return -EIO;
    }

    if (pWtpStatus->DLEN && pWtpStatus->Data[0] == WTPTPERRORREPORT)
    {
        if (pWtpStatus->DLEN != 6)
        {
            dprintf("Invalid WTP error report length: %u\n", pWtpStatus->DLEN);
            return -EPROTO;
        }
        uint32_t code;
        memcpy(&code, &pWtpStatus->Data[2], sizeof(code));
        // 设备报告错误时，主机无法确认写入成功。
        dprintf("Module reported WTP error: 0x%X\n", le32toh(code));
        return -EREMOTEIO;
    }

    if (pWtpStatus->DLEN == 6)
    {
        int i;
        uint32_t ReturnCode = le32toh(*(uint32_t *)&pWtpStatus->Data[2]);

        if (pWtpStatus->Data[0] == WTPTPNOTIFICATION)
        {
            int bFound = FALSE;

            for (i = 0; i < (int)(sizeof(WTPTPNotificationMsg) / sizeof(WTPTPNotificationMsg[0])); i++)
            {
                if (WTPTPNotificationMsg[i].NotificationCode == ReturnCode)
                {
                    dprintf("Notification: %s 0x%X\n", WTPTPNotificationMsg[i].Description, ReturnCode);
                    bFound = TRUE;
                    break;
                    ;
                }
            }

            if (!bFound)
            {
                dprintf("Notification Code: 0x%X\n", ReturnCode);
            }
        }
        else if (WTPTPNOTIFICATION_UPLOAD == pWtpStatus->Data[0])
        {
            dprintf("Flash_NandID: 0x%X\n", ReturnCode);
        }
        else if (WTPTPNOTIFICATION_FLASHSIZE == pWtpStatus->Data[0])
        {
            dprintf("Flash_Size: 0x%X bytes\n", ReturnCode);
        }
        else if (WTPTPNOTIFICATION_BURNTSIZE == pWtpStatus->Data[0])
        {
            static uint32_t Burnt_Size = 0;
            // make a round to burnt size to multiple of 4096(FBF_Sector size)
            if (ReturnCode % 4096)
            {
                uint32_t pad_size = 4096 - (ReturnCode % 4096);
                ReturnCode += pad_size;
            }
            update_size = ReturnCode;
            Burnt_Size += ReturnCode;
            dprintf("Burnt_Size: %d bytes\n", Burnt_Size);
        }
        else
        {
            dprintf("WTPTP Data: 0x%X\n", pWtpStatus->Data[0]);
        }
    }
    else if (pWtpStatus->DLEN != 0)
    {
        dprintf("WTPTP DLEN: %d\n", pWtpStatus->DLEN);
    }

    return 0;
}

static int GetVersion(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus)
{
    int IsOk;
    WTPCOMMAND WtpCmd = {GETVERSION, 0, 0x00, 0x00, htole32(0x00000000), {0}};

    dprintf("WtpCmd: %s\n", __func__);
    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus, 0);
    if (IsOk)
    {
        IsOk = (pWtpStatus->Status == ACK);
    }

    return IsOk;
}

static int SelectImage(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus, UINT32 *pImageType)
{
    int IsOk = TRUE;
    WTPCOMMAND WtpCmd = {SELECTIMAGE, 0x00, 0x00, 0x00, htole32(0x00000000), {0}};

    dprintf("WtpCmd: %s\n", __func__);
    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus, 0);
    if (IsOk)
    {
        IsOk = (pWtpStatus->Status == ACK && pWtpStatus->DLEN == 4);
        if (IsOk)
        {
            *pImageType = le32toh(*(uint32_t *)&pWtpStatus->Data[0]);
        }
    }

    return IsOk;
}

static int VerifyImage(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus, BYTE AckOrNack)
{
    int IsOk;
    WTPCOMMAND WtpCmd = {VERIFYIMAGE, 0, 0x00, 0x00, htole32(0x00000001), {AckOrNack}};

    dprintf("WtpCmd: %s ack=%d\n", __func__, AckOrNack);
    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus, 0);
    if (IsOk)
    {
        IsOk = (pWtpStatus->Status == ACK);
    }

    return IsOk;
}

static int DataHeader(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus, unsigned int uiRemainingData, uint32_t *uiBufferSize)
{
    int IsOk;
    WTPCOMMAND WtpCmd = {DATAHEADER, ++me->m_iSequence, 0x00, 0x00, htole32(4), {0}};

    // dprintf("WtpCmd: %s uiRemainingData=%u\n", __func__, uiRemainingData);
    set_transfer_allbytes(uiRemainingData);

    WtpCmd.Flags = 0x4;
    *(uint32_t *)&WtpCmd.Data[0] = htole32(uiRemainingData);

    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus, 0);
    if (IsOk)
    {
        IsOk = (pWtpStatus->Status == ACK && pWtpStatus->DLEN == 4);
        if (IsOk)
        {
            *uiBufferSize = le32toh(*(uint32_t *)&pWtpStatus->Data[0]);
        }
    }

    return IsOk;
}

static int Data(struct CBinFileWtp *me, WTPSTATUS *status, uint8_t *pData, UINT32 Length, int isLastData, int fmode)
{
    if (isLastData) dprintf("WtpCmd: %s Length=%u, isLastData=%d\n", __func__, Length, isLastData);

    ++me->m_iSequence;
    if (fmode)
    {
        if (!WriteUSBWithNoRsp(me, pData, (DWORD)Length))
        {
            return FALSE;
        }
        if (!isLastData)
        {
            return TRUE;
        }
    }
    else
    {
        WTPCOMMAND WtpCmd = {DATA, me->m_iSequence, 0x00, 0x00, htole32(Length), {0}};
        memcpy(WtpCmd.Data, pData, Length);
        if (!WriteUSB(me, &WtpCmd, 8 + (DWORD)Length, QD_WTP_WRITE_MS))
        {
            return FALSE;
        }
    }

    if (!ReadUSB(me, status, DATA, QD_WTP_READ_MS))
    {
        return FALSE;
    }
    if (status->Status != ACK)
    {
        dprintf("WTP DATA was not acknowledged: status=%u\n", status->Status);
        return FALSE;
    }
    return TRUE;
}

static int Done(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus)
{
    int IsOk;
    WTPCOMMAND WtpCmd = {DONE, 0, 0x00, 0x00, htole32(0x00000000), {0}};

    dprintf("WtpCmd: %s\n", __func__);
    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus, 0);
    if (IsOk)
    {
        IsOk = (pWtpStatus->Status == ACK);
    }

    return IsOk;
}

static int Disconnect(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus)
{
    int IsOk;
    WTPCOMMAND WtpCmd = {DISCONNECT, 0, 0x00, 0x00, htole32(0x00000000), {0}};

    dprintf("WtpCmd: %s\n", __func__);
    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus, 0);
    if (IsOk)
    {
        IsOk = (pWtpStatus->Status == ACK);
    }

    return IsOk;
}

static unsigned short GetPacketSize(void)
{
    unsigned short a = (((0x4000 + 63) / 64) * 64) - 8;
    return a;
}

/**
 * @brief 根据设备请求发送对应时序的 TIM、DKB 或 Flash 镜像。
 */
static int WtptpDownLoad_DownloadImage(struct CBinFileWtp *me, WTPSTATUS *status, int bootloader,
                                      qd_flash_state_t *flash_state, unsigned *completed_images)
{
    UINT32 image_type = 0;
    if (!SelectImage(me, status, &image_type))
    {
        return -1;
    }
    dprintf("ImageType: %x\n", image_type);

    unsigned image;
    uint32_t offset = 0;
    if (image_type == TIMH)
    {
        image = bootloader ? QD_FBF_FLASH_TIM : QD_FBF_ROM_TIM;
    }
    else if (image_type == DKBI && !bootloader)
    {
        image = QD_FBF_ROM;
        offset = 4;
    }
    else if (image_type == FBFD && bootloader)
    {
        image = QD_FBF_FLASH;
        offset = 4;
    }
    else
    {
        dprintf("Unsupported image ID for this WTP phase\n");
        return -1;
    }
    dprintf("Transfer image %u\n", image);

    if (bootloader)
    {
        // 接受首个 Flash 阶段镜像之前保守标记，后续可能已经修改 Flash。
        *flash_state = QD_FLASH_UNKNOWN;
    }

    uint32_t remaining = me->images[image].size - offset;
    uint32_t buffer_size = 0;
    if (!VerifyImage(me, status, ACK) ||
        !DataHeader(me, status, remaining, &buffer_size) || !buffer_size)
    {
        return -1;
    }
    dprintf("Flags: %u, BufferSize is 0x%X\n", status->Flags, buffer_size);

    if (buffer_size > remaining)
    {
        buffer_size = remaining;
    }
    BYTE *buffer = malloc(buffer_size);
    if (buffer == NULL)
    {
        return -1;
    }
    uint32_t capacity = buffer_size;
    int first = 1;
    int result = -1;
    while (remaining > 0)
    {
        if (!bootloader && !first && !DataHeader(me, status, remaining, &buffer_size))
        {
            goto done;
        }
        first = 0;
        uint32_t chunk = buffer_size > remaining ? remaining : buffer_size;
        if (!chunk)
        {
            goto done;
        }
        if (chunk > capacity)
        {
            BYTE *larger = realloc(buffer, chunk);
            if (larger == NULL)
            {
                goto done;
            }
            buffer = larger;
            capacity = chunk;
        }
        if (qd_fbf_read(me, image, offset, buffer, chunk) != chunk)
        {
            dprintf("Short FBF image read\n");
            goto done;
        }
        offset += chunk;
        remaining -= chunk;
        uint32_t packet = bootloader ? chunk : GetPacketSize();
        for (uint32_t sent = 0; sent < chunk;)
        {
            uint32_t length = chunk - sent > packet ? packet : chunk - sent;
            if (!Data(me, status, buffer + sent, length, remaining == 0, bootloader))
            {
                dprintf("WTP data transfer failed\n");
                goto done;
            }
            sent += length;
        }
    }

    if (Done(me, status))
    {
        *completed_images |= 1U << image;
        if (image == QD_FBF_FLASH)
        {
            dprintf("Flash payload accepted, awaiting module burn status\n");
        }
        result = 0;
    }
done:
    free(buffer);
    return result;
}

/**
 * @brief 运行原厂双镜像握手、ROM 接力和 Flash 完成轮询。
 */
int WtptpDownLoad_GetDeviceBootType(struct CBinFileWtp *me, qd_flash_state_t *flash_state)
{
    WTPSTATUS *status = &gWtpStatus;
    int bootloader = 0;
    unsigned completed_images = 0;
    for (int i = 0; i < 2; ++i)
    {
        me->m_iSequence = 0;
        // 原厂将 PREAMBLE 用作兼容探测，后续 MESSAGE 和 GETVERSION 必须有效。
        (void)SendPreamble(me, status);
        int ret = GetWtpMessage(me, status, 0);
        if (ret < 0)
        {
            return ret;
        }
        if (!GetVersion(me, status) || status->DLEN < 12)
        {
            return -1;
        }
        dprintf("WTP version: %c%c%c%c, date: %08X, processor: %c%c%c%c\n",
                status->Data[3], status->Data[2], status->Data[1], status->Data[0],
                le32toh(*(uint32_t *)&status->Data[4]),
                status->Data[11], status->Data[10], status->Data[9], status->Data[8]);
        // 正常烧录使用NZA3 Loader；实板掉电救援的BootROM回报LAPW/5002/04252024。
        int nezha = memcmp(&status->Data[8], "3AZN", 4) == 0;
        int rom   = memcmp(&status->Data[8], "WPAL", 4) == 0 &&
                    memcmp(status->Data, "2005", 4) == 0 &&
                    le32toh(*(uint32_t *)&status->Data[4]) == 0x04252024;
        if (!nezha && !rom)
        {
            dprintf("Unexpected WTP processor or BootROM signature for RG255AA-CN\n");
            return -1;
        }
        int loader = nezha && memcmp(status->Data, "1133", 4) == 0 &&
                     le32toh(*(uint32_t *)&status->Data[4]) == 0x06012014;
        if (i && loader != bootloader)
        {
            return -1;
        }
        bootloader = loader;

        if (WtptpDownLoad_DownloadImage(me, status, bootloader, flash_state, &completed_images) != 0)
        {
            return -1;
        }
    }

    unsigned required_images = bootloader
        ? (1U << QD_FBF_FLASH_TIM) | (1U << QD_FBF_FLASH)
        : (1U << QD_FBF_ROM_TIM) | (1U << QD_FBF_ROM);
    if (completed_images != required_images)
    {
        dprintf("Missing required WTP images: complete=0x%X required=0x%X\n",
                completed_images, required_images);
        return -EPROTO;
    }

    if (!bootloader)
    {
        Disconnect(me, status);
        return 10;
    }

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t deadline_ms = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000 + QD_WTP_FLASH_WAIT_MS;
    unsigned total_size = 256 * 1024;
    unsigned new_size = 0;
    int first = 1;

    while (qd_wtp_timeout_ms(deadline_ms, 1))
    {
        int ret = GetWtpMessage(me, status, deadline_ms);
        if (ret < 0)
        {
            if (ret == -EIO && !qd_wtp_timeout_ms(deadline_ms, 1))
            {
                break;
            }
            dprintf("WTP failed before Flash completion; final Flash state unknown\n");
            return ret;
        }

        if (status->DLEN == 6 && status->Data[0] == WTPTPNOTIFICATION)
        {
            uint32_t code;
            memcpy(&code, &status->Data[2], sizeof(code));
            code = le32toh(code);
            if (code == PlatformReady || code == PlatformDisconnect)
            {
                *flash_state = QD_FLASH_COMPLETED;
                dprintf("Flash completed: module reported ready/disconnect\n");
                // 完成通知已确认，模组重启时可能来不及回复 DISCONNECT。
                Disconnect(me, status);
                return 0;
            }
        }

        if (first)
        {
            // 原厂在首条 Flash 消息之后紧接着查询，不插入轮询间隔。
            first = 0;
            update_transfer_bytes(total_size);
            continue;
        }

        new_size += 32 * 1024;
        if (new_size >= 256 * 1024)
        {
            update_transfer_bytes(new_size);
            total_size += new_size;
            new_size = 0;
        }
        if (update_size)
        {
            if (update_size > total_size)
            {
                update_transfer_bytes(update_size - total_size);
                total_size = 0;
            }
            update_size = 0;
        }
        if ((status->Flags & MESSAGEPENDING) == 0)
        {
            unsigned delay_ms = qd_wtp_timeout_ms(deadline_ms, QD_WTP_FLASH_POLL_MS);
            if (delay_ms)
            {
                usleep(delay_ms * 1000);
            }
        }
    }

    dprintf("Flash completion timed out after %u ms; final Flash state unknown\n", QD_WTP_FLASH_WAIT_MS);
    return -ETIMEDOUT;
}
