/******************************************************************************
  @file    BinFile.h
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
#ifndef _BIN_FILE_H_
#define _BIN_FILE_H_
typedef unsigned long DWORD;
typedef uint8_t UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
#define TRUE 1
#define FALSE 0
#define BYTE uint8_t

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define PLAT_NEZHA3 15

#define NUM_OF_SUPPORTED_FLASH_DEVS 4
#define MAX_NUMBER_OF_FLASH_DEVICES_IN_MASTER_HEADER 4
#define MAX_RESEVERD_LEN 4
#define MAX_NUM_SKIP_BLOCKS 32

#define MAX_NUMBER_OF_IMAGE_STRUCTS_IN_DEVICE_HEADER 30

#pragma pack(1)

typedef struct
{
    char Unique[24];
    UINT16 Flash_Device_Spare_Area_Size[NUM_OF_SUPPORTED_FLASH_DEVS];
    UINT16 Format_Version;
    UINT16 Size_of_Block;
    UINT32 Bytes_To_Program;
    UINT32 Bytes_To_Verify;
    UINT32 Number_of_Bytes_To_Erase;
    UINT32 Main_Commands;
    UINT32 nOfDevices;                                                       /* number of devices to burn in parallel */
    UINT32 DLerVersion;                                                      /* Version of downloader current 1		  */
    UINT32 deviceHeaderOffset[MAX_NUMBER_OF_FLASH_DEVICES_IN_MASTER_HEADER]; /* offset in Sector 0 for each flash device header  */
} __attribute__((packed)) MasterBlockHeader;

typedef struct
{
    UINT32 Image_ID;            /* image id*/
    UINT32 Image_In_TIM;        /* indicate this image is in TIM or not*/
    UINT32 Flash_partition;     /* partition number of the image */
    UINT32 Flash_erase_size;    /* erase size of the image */
    UINT32 commands;            /* bit switches */
    UINT32 First_Sector;        /* First sector of the image in the block device */
    UINT32 length;              /*  Image length in bytes */
    UINT32 Flash_Start_Address; /* start address in flash */
    UINT32 Reserved[MAX_RESEVERD_LEN];
    UINT32 ChecksumFormatVersion2; /* new format version image checksum (left for backwards compatibility) */
} ImageStruct_V11;

typedef struct
{
    UINT32 Total_Number_Of_SkipBlocks; // total numbers of skip blocks
    UINT32 Skip_Blocks[MAX_NUM_SKIP_BLOCKS];
} SkipBlocksInfoStruct;

typedef struct
{
    UINT32 EraseAll; // erase all flag for user partition
    UINT32 ResetBBT; // indicate if reset BBT
    UINT32 NandID;   // nand flash ID
    UINT32 Reserved[MAX_RESEVERD_LEN - 1];
    SkipBlocksInfoStruct Skip_Blocks_Struct;
} __attribute__((packed)) FlashOptStruct;

typedef struct
{
    UINT32 DeviceFlags;          /* NAND, eMMC, SPI-NOR, etc*/
    UINT32 DeviceParameters[16]; /*  Device Parameters, reserve 16 U32 here, will be defined depending on different devices */
    FlashOptStruct FlashOpt;
    UINT32 ProductionMode; // production mode
    UINT8 OptValue;        // choice: 0 - Not reset after download, 1 - Reset after download
    UINT8 ChipID;
    UINT8 BBCS_EN;
    UINT8 CRCS_EN;
    UINT32 Reserved[MAX_RESEVERD_LEN - 2];
    UINT32 nOfImages;                                                          /* number of images */
    ImageStruct_V11 imageStruct[MAX_NUMBER_OF_IMAGE_STRUCTS_IN_DEVICE_HEADER]; /* array of image structs */
} __attribute__((packed)) DeviceHeader_V11;

#pragma pack()

#define QD_FBF_MAX_IMAGES 20       // 原厂 FBF 索引容量
#define QD_FBF_DDR_ANY    UINT32_MAX // 不含 DDR 前缀的目录条目

enum
{
    QD_FBF_ROM_TIM,   // ROM TIM 固定槽位
    QD_FBF_ROM,       // ROM DKB 固定槽位
    QD_FBF_FLASH_TIM, // Flash TIM 目录类型
    QD_FBF_FLASH,     // Flash 数据目录类型
    QD_FBF_IMAGES,    // 最简单的单组包包含四条目录记录
};

struct qd_fbf_image
{
    uint32_t range[6]; // 最多三组物理起止偏移
    uint32_t size;     // 由区段组合得到的逻辑长度
    uint32_t id;       // 目标请求的 WTP 镜像标识
    uint32_t ddr;      // 目录给出的 DDR 限定
    unsigned kind;    // ROM 或 Flash 目录类型
};

struct CBinFileWtp
{
    FILE *file;                                  // 已验证的 FBF
    struct qd_fbf_image images[QD_FBF_MAX_IMAGES]; // 经过预检的镜像索引
    unsigned image_count;                        // 索引中的镜像数
    int usbfd;                                   // 当前 USBFS 下载接口
    uint8_t m_iSequence;                         // WTP 命令序号
};

typedef enum
{
    QD_FLASH_NOT_STARTED, // 本次升级尚未进入写入相关阶段
    QD_FLASH_UNKNOWN,     // 模组可能已开始写入，尚未收到完成通知
    QD_FLASH_COMPLETED    // 收到有效的 Flash 完成通知
} qd_flash_state_t;

int    fbfdownloader_read_map(FILE *file);
int    fbfdownloader_main(int fd, qd_flash_state_t *flash_state);
size_t qd_fbf_read(struct CBinFileWtp *fbf, unsigned image_index, uint32_t offset, void *buffer, size_t size);

#endif
