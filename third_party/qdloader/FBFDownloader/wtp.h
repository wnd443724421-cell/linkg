/******************************************************************************
  @file    wtp.h
  @brief   define.

  DESCRIPTION
  QDloader Tool for USB and PCIE of Quectel wireless cellular modules.

  INITIALIZATION AND SEQUENCING REQUIREMENTS
  None.

  ---------------------------------------------------------------------------
  Copyright (c) 2016 - 2021 Quectel Wireless Solution, Co., Ltd.  All Rights Reserved.
  Quectel Wireless Solution Proprietary and Confidential.
  ---------------------------------------------------------------------------
******************************************************************************/
#ifndef WTPDEF_H // Only make declarations once.
#define WTPDEF_H

#define DATALENGTH 0x4000

#define ACK 0
#define NACK 1
#define MESSAGEPENDING 1

// Image ID definitions
#define TIMH 0x54494D48
#define DKBI 0x444B4249
#define FBFI 0x46424649
#define FBFD 0x46424644
#define PART 0x50415254

// Protocol command definitions
#define PREAMBLE 0x00
#define GETVERSION 0x20
#define SELECTIMAGE 0x26
#define VERIFYIMAGE 0x27
#define DATAHEADER 0x2A
#define DATA 0x22
#define MESSAGE 0x2B
#define DONE 0x30
#define DISCONNECT 0x31

typedef enum
{
    WTPTPNOTIFICATION = 0,
    WTPTPERRORREPORT = 1,
    WTPTPNOTIFICATION_BURNTSIZE = 2,
    WTPTPNOTIFICATION_UPLOAD = 3,
    WTPTPNOTIFICATION_FLASHSIZE = 4,
} WTPTP;

typedef enum
{
    PlatformBusy = 0x1,
    PlatformReady = 0x2,
    PlatformResetBBT = 0x3,
    PlatformEraseAllFlash = 0x4,
    PlatformDisconnect = 0x5,
    PlatformEraseAllFlashDone = 0x6,
    PlatformEraseAllFlashWithoutBurn = 0x7,
    PlatformEraseAllFlashWithoutBurnDone = 0x8,
    PlatformFuseOperationStart = 0x9,
    PlatformFuseOperationDone = 0xA,
    PlatformUEInfoStart = 0xB,
    PlatformUEInfoDone = 0xc,
} WTPTPNotification;

typedef struct
{
    WTPTPNotification NotificationCode;
    char Description[100];
} NOTIFICATIONTABLE;

#pragma pack(push, 1)

typedef struct
{
    uint8_t CMD;
    uint8_t SEQ;
    uint8_t CID;
    uint8_t Flags;
    uint32_t LEN;
    uint8_t Data[DATALENGTH];
} WTPCOMMAND;

typedef struct
{
    uint8_t CMD;
    uint8_t SEQ;
    uint8_t CID;
    uint8_t Status;
    uint8_t Flags;
    uint8_t DLEN;
    uint8_t Data[DATALENGTH];
} WTPSTATUS;

#pragma pack(pop)

int WtptpDownLoad_GetDeviceBootType(struct CBinFileWtp *me, qd_flash_state_t *flash_state);

#endif
