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

#define _T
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

static int WriteUSB(struct CBinFileWtp *me, WTPCOMMAND *pWtpCmd, size_t dwSize)
{
    int ret = sendSync(me->usbfd, pWtpCmd, dwSize, 0);
    return ret >= 0 && (size_t)ret == dwSize;
}

static int WriteUSBWithNoRsp(struct CBinFileWtp *me, BYTE *pData, size_t dwSize)
{
    int ret = sendSync(me->usbfd, pData, dwSize, 0);
    return ret >= 0 && (size_t)ret == dwSize;
}

static int ReadUSB(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus)
{
    int bRes = TRUE;
    int dwBytes = -1;

    memset(pWtpStatus, 0, 16);
    dwBytes = recvSync(me->usbfd, pWtpStatus, DATALENGTH, 5000);
    if (dwBytes <= 0) bRes = FALSE;

    return bRes;
}

static int SendWtpMessage(struct CBinFileWtp *me, WTPCOMMAND *pWtpCmd, WTPSTATUS *pWtpStatus)
{
    size_t dwSize;

    if (pWtpCmd->CMD == PREAMBLE)
        dwSize = 4;
    else
        dwSize = 8 + le32toh(pWtpCmd->LEN);

    if (!WriteUSB(me, pWtpCmd, dwSize))
    {
        dprintf("CMD: 0x%x - WriteUSB failed\n", pWtpCmd->CMD);
        return FALSE;
    }

    memset(pWtpStatus, 0, sizeof(WTPSTATUS));
    if (!ReadUSB(me, pWtpStatus))
    {
        dprintf("CMD: 0x%x - ReadUSB failed\n", pWtpCmd->CMD);
        return FALSE;
    }

    if (pWtpCmd->CMD != pWtpStatus->CMD)
    {
        dprintf("CMD: 0x%x - Get CMD %d failed\n", pWtpCmd->CMD, pWtpStatus->CMD);
        return FALSE;
    }

    if ((pWtpCmd->CMD == PREAMBLE) || (pWtpCmd->CMD == MESSAGE && pWtpStatus->Status == NACK))
        ;
    else if (pWtpStatus->Status != ACK)
    {
        dprintf("CMD: 0x%x - Get Status %d failed\n", pWtpCmd->CMD, pWtpStatus->Status);
    }

    if ((pWtpStatus->Flags & 0x1) == MESSAGEPENDING)
    {
        // dprintf("message pending\n");
    }

    return TRUE;
}

static int SendPreamble(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus)
{
    int IsOk;
    WTPCOMMAND WtpCmd = {PREAMBLE, 0xD3, 0x02, 0x2B, htole32(0x00D3022B), {0}};

    dprintf("WtpCmd: %s\n", __func__);
    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus);
    if (IsOk)
    {
        IsOk = (pWtpStatus->Status == ACK && pWtpStatus->SEQ != 0xD3 && pWtpStatus->CID != 0x02);
    }

    return IsOk;
}

static int GetWtpMessage(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus)
{
    int IsOk;
    WTPCOMMAND WtpCmd = {MESSAGE, 0, 0x00, 0x00, htole32(0x00000000), {0}};

    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus);
    if (!IsOk) return IsOk;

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
        else if (pWtpStatus->Data[0] == WTPTPERRORREPORT)
        {
            dprintf("User customized ErrorCode: 0x%X\n", ReturnCode);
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

    return IsOk;
}

static int GetVersion(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus)
{
    int IsOk;
    WTPCOMMAND WtpCmd = {GETVERSION, 0, 0x00, 0x00, htole32(0x00000000), {0}};

    dprintf("WtpCmd: %s\n", __func__);
    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus);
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
    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus);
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
    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus);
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

    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus);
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

static int Data(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus, uint8_t *pData, UINT32 Length, int isLastData, int fmode)
{
    int IsOk;

    IsOk = TRUE;

    WTPCOMMAND WtpCmd = {DATA, ++me->m_iSequence, 0x00, 0x00, htole32(Length), {0}};

    if (isLastData) dprintf("WtpCmd: %s Length=%u, isLastData=%d\n", __func__, Length, isLastData);

    if (fmode)
    {
        IsOk = WriteUSBWithNoRsp(me, pData, (DWORD)Length);
        if (IsOk)
        {
            if (isLastData)
            {
                IsOk = ReadUSB(me, pWtpStatus);
                if (IsOk)
                {
                    IsOk = (pWtpStatus->CMD == DATA && pWtpStatus->Status == ACK);
                }
            }
        }
    }
    else
    {
        memcpy(WtpCmd.Data, pData, Length);
        if (WriteUSB(me, &WtpCmd, 8 + (DWORD)Length) == FALSE)
        {
            IsOk = FALSE;
        }
        else
        {
            if (ReadUSB(me, pWtpStatus) == FALSE)
            {
                IsOk = FALSE;
            }
        }
    }

    return IsOk;
}

static int Done(struct CBinFileWtp *me, WTPSTATUS *pWtpStatus)
{
    int IsOk;
    WTPCOMMAND WtpCmd = {DONE, 0, 0x00, 0x00, htole32(0x00000000), {0}};

    dprintf("WtpCmd: %s\n", __func__);
    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus);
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
    IsOk = SendWtpMessage(me, &WtpCmd, pWtpStatus);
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
static int WtptpDownLoad_DownloadImage(struct CBinFileWtp *me, WTPSTATUS *status, int bootloader)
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
        if (image == QD_FBF_FLASH)
        {
            dprintf("Flash payload accepted, awaiting module burn status\n");
            GetWtpMessage(me, status);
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
int WtptpDownLoad_GetDeviceBootType(struct CBinFileWtp *me)
{
    WTPSTATUS *status = &gWtpStatus;
    int bootloader = 0;
    for (int i = 0; i < 2; ++i)
    {
        me->m_iSequence = 0;
        SendPreamble(me, status);
        GetWtpMessage(me, status);
        if (!GetVersion(me, status) || status->DLEN < 12)
        {
            return -1;
        }
        dprintf("WTP version: %c%c%c%c, date: %08X, processor: %c%c%c%c\n",
                status->Data[3], status->Data[2], status->Data[1], status->Data[0],
                le32toh(*(uint32_t *)&status->Data[4]),
                status->Data[11], status->Data[10], status->Data[9], status->Data[8]);
        if (memcmp(&status->Data[8], "3AZN", 4) != 0)
        {
            dprintf("Unexpected WTP processor for RG255AA-CN\n");
            return -1;
        }
        int loader = memcmp(status->Data, "1133", 4) == 0 &&
                     le32toh(*(uint32_t *)&status->Data[4]) == 0x06012014;
        if (i && loader != bootloader)
        {
            return -1;
        }
        bootloader = loader;

        if (WtptpDownLoad_DownloadImage(me, status, bootloader) != 0)
        {
            return -1;
        }
    }

    if (!bootloader)
    {
        Disconnect(me, status);
        return 10;
    }

    unsigned total_size = 256 * 1024;
    unsigned new_size = 0;
    update_transfer_bytes(total_size);
    for (;;)
    {
        if (!GetWtpMessage(me, status))
        {
            dprintf("GetWtpMessage failed before Flash completion\n");
            return -1;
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
        if (status->DLEN == 6 && status->Data[0] == WTPTPNOTIFICATION)
        {
            uint32_t code = le32toh(*(uint32_t *)&status->Data[2]);
            if (code == PlatformReady || code == PlatformDisconnect)
            {
                break;
            }
        }
        if ((status->Flags & 0x1) != MESSAGEPENDING)
        {
            usleep(500 * 1000);
        }
    }
    dprintf("Flash completed: module reported ready/disconnect\n");

    // 保留原厂在模块重启导致 DISCONNECT 回包中断时的后续验证路径。
    Disconnect(me, status);
    return 0;
}
