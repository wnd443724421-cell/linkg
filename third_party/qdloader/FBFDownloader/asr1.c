/**
 * @file asr1.c
 * @brief RG255AA-CN FBF 目录、型号校验及逻辑镜像读取
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-07
 *
 * FBF map and image layout derived from Quectel QDloader V1.2.0.
 * Copyright (c) 2016 - 2021 Quectel Wireless Solution, Co., Ltd.
 * All Rights Reserved. Quectel Wireless Solution Proprietary and Confidential.
 */
#include "../std_c.h"
#include "BinFile.h"
#include "wtp.h"

#include <limits.h>
#include <sys/stat.h>

/****************************** 全局上下文 ******************************/

static struct CBinFileWtp g_qd_fbf;
static const char *const g_qd_fbf_names[QD_FBF_IMAGES] =
{
    "DKB_ntimheader.bin",
    "Dkb.bin",
    "FBF_Ntimheader.bin",
    "FBF_h.bin",
};

/****************************** 内部辅助 ******************************/

/**
 * @brief 按原厂尾部索引格式读取一个镜像的物理区段。
 */
static int qd_fbf_read_entry(FILE *file, long end, struct qd_fbf_image *image)
{
    uint32_t size;
    uint32_t offsets[6];
    char name[512];
    long position = ftell(file);

    if (position < 0 || end - position < (long)sizeof(size) ||
        fread(&size, sizeof(size), 1, file) != 1)
    {
        return 0;
    }
    size = le32toh(size);
    if (!size || size > sizeof(name) ||
        end - position < (long)(sizeof(size) + size + sizeof(offsets)) ||
        fread(name, 1, size, file) != size ||
        fread(offsets, sizeof(offsets), 1, file) != 1)
    {
        return 0;
    }

    size_t length = 0;
    for (uint32_t i = 0; i < size; ++i)
    {
        if (name[i] == '\\' || name[i] == '/')
        {
            length = 0;
        }
        else if (name[i] != '\0')
        {
            name[length++] = name[i];
        }
    }
    for (size_t i = 0; i < QD_FBF_IMAGES; ++i)
    {
        if (strlen(g_qd_fbf_names[i]) == length && memcmp(g_qd_fbf_names[i], name, length) == 0)
        {
            if (image[i].end)
            {
                return 0;
            }
            for (size_t j = 0; j < 6; ++j)
            {
                image[i].range[j] = le32toh(offsets[j]);
            }
            image[i].end = image[i].range[5];
            return image[i].end != 0;
        }
    }
    return 0;
}

/**
 * @brief 校验区段边界并给不分段的镜像补齐逻辑映射。
 */
static int qd_fbf_check_layout(struct CBinFileWtp *fbf, uint32_t map)
{
    for (size_t i = 0; i < QD_FBF_IMAGES; ++i)
    {
        struct qd_fbf_image *image = &fbf->images[i];
        uint32_t *range = image->range;
        if (image->end > map || range[0] >= range[5])
        {
            return 0;
        }
        if (i != QD_FBF_FLASH)
        {
            if (range[1] || range[2] || range[3] || range[4])
            {
                return 0;
            }
            range[1] = range[2] = range[3] = range[4] = range[5];
        }
        else if (range[0] >= range[1] || range[1] > range[2] ||
                 range[2] >= range[3] || range[3] > range[4] || range[4] >= range[5])
        {
            return 0;
        }

        image->size = 0;
        for (size_t j = 0; j < 6; j += 2)
        {
            image->size += range[j + 1] - range[j];
        }
    }

    const struct qd_fbf_image *image = fbf->images;
    return image[QD_FBF_ROM_TIM].end <= image[QD_FBF_ROM].range[0] &&
           image[QD_FBF_ROM].end <= image[QD_FBF_FLASH].range[0] &&
           image[QD_FBF_FLASH].end <= image[QD_FBF_FLASH_TIM].range[0] &&
           image[QD_FBF_FLASH_TIM].end == map;
}

/**
 * @brief 检查 TIM header、固件内型号及禁止全片擦除的标志。
 */
static int qd_fbf_check_headers(struct CBinFileWtp *fbf)
{
    const struct qd_fbf_image *image = fbf->images;
    uint32_t word;
    const uint32_t magic[] = { TIMH, DKBI, TIMH, FBFD };

    for (size_t i = 0; i < QD_FBF_IMAGES; ++i)
    {
        uint32_t skip = i == QD_FBF_ROM_TIM || i == QD_FBF_FLASH_TIM ? 4 : 0;
        if (image[i].size <= skip + sizeof(word) ||
            fseek(fbf->file, (long)(image[i].range[0] + skip), SEEK_SET) != 0 ||
            fread(&word, sizeof(word), 1, fbf->file) != 1 || le32toh(word) != magic[i])
        {
            return 0;
        }
    }

    const uint32_t *range = image[QD_FBF_FLASH].range;
    static const char model[] = "RG255AACN_AA ";
    char marker[sizeof(model) - 1];
    if (range[3] - range[2] < sizeof(marker) ||
        fseek(fbf->file, (long)range[2], SEEK_SET) != 0 ||
        fread(marker, 1, sizeof(marker), fbf->file) != sizeof(marker) ||
        memcmp(marker, model, sizeof(marker)) != 0)
    {
        qd_log("FBF embedded model does not match RG255AA-CN\n");
        return 0;
    }

    const long master = (long)range[0] + 4;
    const uint32_t head_size = range[1] - range[0];
    if (head_size < 4 + sizeof(MasterBlockHeader) ||
        fseek(fbf->file, master + offsetof(MasterBlockHeader, deviceHeaderOffset), SEEK_SET) != 0 ||
        fread(&word, sizeof(word), 1, fbf->file) != 1)
    {
        return 0;
    }
    uint32_t device_offset = le32toh(word);
    if (device_offset > head_size - 4 ||
        head_size - 4 - device_offset < offsetof(DeviceHeader_V11, ChipID) + 1 ||
        fseek(fbf->file, master + device_offset + offsetof(DeviceHeader_V11, FlashOpt), SEEK_SET) != 0 ||
        fread(&word, sizeof(word), 1, fbf->file) != 1 || le32toh(word) != 0)
    {
        qd_log("FBF device header invalid or requests erase-all\n");
        return 0;
    }
    return fseek(fbf->file, master + device_offset + offsetof(DeviceHeader_V11, ChipID), SEEK_SET) == 0 &&
           fgetc(fbf->file) == PLAT_NEZHA3;
}

/****************************** 生命周期 ******************************/

/**
 * @brief 在 USB 操作之前验证 RG255AA-CN FBF 容器。
 */
int fbfdownloader_read_map(FILE *file)
{
    struct stat statbuf;
    uint32_t map;
    uint32_t count;
    if (fstat(fileno(file), &statbuf) != 0 || !S_ISREG(statbuf.st_mode) ||
        statbuf.st_size < 2 * (off_t)sizeof(map) || statbuf.st_size > LONG_MAX)
    {
        return 0;
    }
    long end = (long)statbuf.st_size - (long)sizeof(map);

    memset(&g_qd_fbf, 0, sizeof(g_qd_fbf));
    g_qd_fbf.file = file;
    if (fseek(file, end, SEEK_SET) != 0 || fread(&map, sizeof(map), 1, file) != 1)
    {
        return 0;
    }
    map = le32toh(map);
    if (map > (unsigned long)end - sizeof(count) || fseek(file, (long)map, SEEK_SET) != 0 ||
        fread(&count, sizeof(count), 1, file) != 1 || le32toh(count) != QD_FBF_IMAGES)
    {
        return 0;
    }
    for (size_t i = 0; i < QD_FBF_IMAGES; ++i)
    {
        if (!qd_fbf_read_entry(file, end, g_qd_fbf.images))
        {
            return 0;
        }
    }
    return ftell(file) == end && qd_fbf_check_layout(&g_qd_fbf, map) && qd_fbf_check_headers(&g_qd_fbf);
}

/**
 * @brief 将已通过预检的镜像交给原厂 WTP 传输流程。
 */
int fbfdownloader_main(int fd, qd_flash_state_t *flash_state)
{
    g_qd_fbf.usbfd = fd;
    return WtptpDownLoad_GetDeviceBootType(&g_qd_fbf, flash_state);
}

/****************************** 数据读取 ******************************/

/**
 * @brief 按原厂逻辑连续读取映射的一个或三个物理区段。
 */
size_t qd_fbf_read(struct CBinFileWtp *fbf, unsigned image_index, uint32_t offset, void *buffer, size_t size)
{
    const struct qd_fbf_image *image = &fbf->images[image_index];
    uint8_t *output = buffer;
    size_t total = 0;

    if (offset > image->size || size > image->size - offset)
    {
        return 0;
    }
    for (size_t i = 0; size && i < 6; i += 2)
    {
        uint32_t start = image->range[i];
        uint32_t length = image->range[i + 1] - start;
        if (offset >= length)
        {
            offset -= length;
            continue;
        }

        size_t transfer = length - offset;
        if (transfer > size)
        {
            transfer = size;
        }
        if (fseek(fbf->file, (long)(start + offset), SEEK_SET) != 0 ||
            fread(output + total, 1, transfer, fbf->file) != transfer)
        {
            break;
        }
        total += transfer;
        size -= transfer;
        offset = 0;
    }
    return total;
}
