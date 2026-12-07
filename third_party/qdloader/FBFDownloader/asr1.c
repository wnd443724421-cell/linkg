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

#include <ctype.h>
#include <limits.h>
#include <sys/stat.h>

/****************************** 全局上下文 ******************************/

static struct CBinFileWtp g_qd_fbf;

/****************************** 内部辅助 ******************************/

/**
 * @brief 按原厂名称识别镜像，保留带 DDR 前缀或编号的 Flash 变体。
 */
static int qd_fbf_parse_name(const char *name, struct qd_fbf_image *image)
{
    image->ddr = QD_FBF_DDR_ANY;
    if (strcmp(name, "DKB_timheader.bin") == 0 || strcmp(name, "DKB_ntimheader.bin") == 0)
    {
        image->kind = QD_FBF_ROM_TIM;
    }
    else if (strcmp(name, "Dkb.bin") == 0)
    {
        image->kind = QD_FBF_ROM;
    }
    else if (strstr(name, "FBF_timheader.bin") || strstr(name, "FBF_Ntimheader.bin"))
    {
        image->kind = QD_FBF_FLASH_TIM;
    }
    else if (strstr(name, "FBF") && strstr(name, "_h.bin"))
    {
        image->kind = QD_FBF_FLASH;
    }
    else
    {
        qd_log("Unsupported RG255AA-CN FBF entry: %s\n", name);
        return 0;
    }

    if (image->kind >= QD_FBF_FLASH_TIM)
    {
        const char *prefix = strstr(name, "0x");
        if (prefix)
        {
            if (strlen(prefix) < 6 || !isxdigit((unsigned char)prefix[2]) ||
                !isxdigit((unsigned char)prefix[3]) || !isxdigit((unsigned char)prefix[4]) ||
                !isxdigit((unsigned char)prefix[5]))
            {
                return 0;
            }
            char ddr[5];
            memcpy(ddr, prefix + 2, 4);
            ddr[4] = '\0';
            image->ddr = (uint32_t)strtoul(ddr, NULL, 16);
        }
    }

    return 1;
}

/**
 * @brief 按原厂尾部索引格式读取一个镜像的物理区段。
 */
static int qd_fbf_read_entry(FILE *file, long end, struct qd_fbf_image *image)
{
    uint32_t size;
    uint32_t ranges[6];
    char name[513];
    long position = ftell(file);

    if (position < 0 || end - position < (long)sizeof(size) ||
        fread(&size, sizeof(size), 1, file) != 1)
    {
        return 0;
    }
    size = le32toh(size);
    if (!size || size >= sizeof(name) ||
        end - position < (long)(sizeof(size) + size + sizeof(ranges)) ||
        fread(name, 1, size, file) != size ||
        fread(ranges, sizeof(ranges), 1, file) != 1)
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
    name[length] = '\0';
    if (!qd_fbf_parse_name(name, image))
    {
        return 0;
    }
    for (size_t i = 0; i < 6; ++i)
    {
        image->range[i] = le32toh(ranges[i]);
    }
    return 1;
}

/**
 * @brief 统一连续与三段索引，并拒绝越界和同一镜像内的区段重叠。
 */
static int qd_fbf_check_layout(struct qd_fbf_image *image, uint32_t map)
{
    uint32_t *range = image->range;
    if (!range[1] && !range[2] && !range[3] && !range[4])
    {
        range[1] = range[5];
        range[5] = 0;
    }
    uint32_t end = 0;
    for (size_t i = 0; i < 6; i += 2)
    {
        if (!range[i] && !range[i + 1])
        {
            continue;
        }
        if (range[i] < end || range[i] >= range[i + 1] || range[i + 1] > map)
        {
            return 0;
        }
        image->size += range[i + 1] - range[i];
        end = range[i + 1];
    }
    return image->size != 0;
}

/**
 * @brief 拒绝镜像间的部分覆盖，允许不同 DDR 配置共享完全相同的区段。
 */
static int qd_fbf_ranges_disjoint(const struct qd_fbf_image *a, const struct qd_fbf_image *b)
{
    for (size_t i = 0; i < 6; i += 2)
    {
        for (size_t j = 0; j < 6; j += 2)
        {
            uint32_t start_a = a->range[i];
            uint32_t end_a = a->range[i + 1];
            uint32_t start_b = b->range[j];
            uint32_t end_b = b->range[j + 1];
            if (start_a < end_b && start_b < end_a && (start_a != start_b || end_a != end_b))
            {
                return 0;
            }
        }
    }
    return 1;
}

/**
 * @brief 通过逻辑镜像读取目标设备头，保留原厂 Flash 参数和校准数据。
 */
static int qd_fbf_check_flash(struct CBinFileWtp *fbf, unsigned index)
{
    static const char model[] = "RG255AACN_AA ";
    MasterBlockHeader master;
    char marker[sizeof(model) - 1];
    uint32_t erase;
    uint8_t chip;
    const struct qd_fbf_image *image = &fbf->images[index];

    if (qd_fbf_read(fbf, index, 4, &master, sizeof(master)) != sizeof(master) ||
        memcmp(master.Unique, "Marvell_FBF", sizeof("Marvell_FBF") - 1) != 0)
    {
        return 0;
    }
    uint32_t marker_offset = 4U + le16toh(master.Size_of_Block);
    if (qd_fbf_read(fbf, index, marker_offset, marker, sizeof(marker)) != sizeof(marker) ||
        memcmp(marker, model, sizeof(marker)) != 0)
    {
        qd_log("FBF embedded model does not match RG255AA-CN\n");
        return 0;
    }

    uint32_t devices = le32toh(master.nOfDevices);
    if (!devices || devices > MAX_NUMBER_OF_FLASH_DEVICES_IN_MASTER_HEADER)
    {
        return 0;
    }
    for (uint32_t i = 0; i < devices; ++i)
    {
        uint32_t offset = le32toh(master.deviceHeaderOffset[i]);
        if (image->size < 4U + offsetof(DeviceHeader_V11, ChipID) + sizeof(chip) ||
            offset > image->size - 4U - offsetof(DeviceHeader_V11, ChipID) - sizeof(chip))
        {
            return 0;
        }
        offset += 4;
        if (qd_fbf_read(fbf, index, offset + offsetof(DeviceHeader_V11, ChipID), &chip, sizeof(chip)) != sizeof(chip) ||
            chip != PLAT_NEZHA3 ||
            qd_fbf_read(fbf, index, offset + offsetof(DeviceHeader_V11, FlashOpt), &erase, sizeof(erase)) != sizeof(erase) ||
            le32toh(erase) != 0)
        {
            qd_log("FBF device header invalid or requests erase-all\n");
            return 0;
        }
    }
    return 1;
}

/**
 * @brief 预检 TIM 标识、设备头和每个 Flash 包声明的镜像 ID。
 */
static int qd_fbf_check_headers(struct CBinFileWtp *fbf)
{
    int has_flash = 0;
    int has_flash_tim = 0;
    for (unsigned i = 0; i < fbf->image_count; ++i)
    {
        struct qd_fbf_image *image = &fbf->images[i];
        uint32_t magic;
        unsigned offset = image->kind == QD_FBF_ROM_TIM || image->kind == QD_FBF_FLASH_TIM ? 4 : 0;

        if (image->size <= offset + sizeof(magic) ||
            qd_fbf_read(fbf, i, offset, &magic, sizeof(magic)) != sizeof(magic))
        {
            return 0;
        }
        image->id = le32toh(magic);

        switch (image->kind)
        {
            case QD_FBF_ROM_TIM:
            case QD_FBF_FLASH_TIM:
                if (image->id != TIMH)
                {
                    return 0;
                }
                has_flash_tim |= image->kind == QD_FBF_FLASH_TIM;
                break;
            case QD_FBF_ROM:
                if (image->id != DKBI)
                {
                    return 0;
                }
                break;
            case QD_FBF_FLASH:
                if (image->id == FBFD || image->id == FBFI)
                {
                    if (!qd_fbf_check_flash(fbf, i))
                    {
                        return 0;
                    }
                    has_flash = 1;
                }
                else if (image->id != PART)
                {
                    return 0;
                }
                break;
            default:
                return 0;
        }
    }
    return has_flash && has_flash_tim;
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
        fread(&count, sizeof(count), 1, file) != 1)
    {
        return 0;
    }
    count = le32toh(count);
    if (count < QD_FBF_IMAGES || count > QD_FBF_MAX_IMAGES)
    {
        return 0;
    }

    unsigned flash_index = QD_FBF_FLASH_TIM;
    for (uint32_t i = 0; i < count; ++i)
    {
        struct qd_fbf_image image = {0};
        if (!qd_fbf_read_entry(file, end, &image) || !qd_fbf_check_layout(&image, map))
        {
            return 0;
        }
        unsigned index = image.kind < QD_FBF_FLASH_TIM ? image.kind : flash_index++;
        if (index >= QD_FBF_MAX_IMAGES || g_qd_fbf.images[index].size != 0)
        {
            return 0;
        }
        g_qd_fbf.images[index] = image;
    }
    if (ftell(file) != end || flash_index != count ||
        !g_qd_fbf.images[QD_FBF_ROM_TIM].size || !g_qd_fbf.images[QD_FBF_ROM].size)
    {
        return 0;
    }

    for (unsigned i = 0; i < count; ++i)
    {
        for (unsigned j = i + 1; j < count; ++j)
        {
            if (!qd_fbf_ranges_disjoint(&g_qd_fbf.images[i], &g_qd_fbf.images[j]))
            {
                return 0;
            }
        }
    }
    g_qd_fbf.image_count = count;
    return qd_fbf_check_headers(&g_qd_fbf);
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
    if (image_index >= fbf->image_count)
    {
        return 0;
    }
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
