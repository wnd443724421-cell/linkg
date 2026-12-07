/**
 * @file fbf_test.c
 * @brief 校验 FBF 的原厂索引变体、连续读取和非法边界。
 */
#include <assert.h>
#include <endian.h>
#include <string.h>
#include <unistd.h>

#include "FBFDownloader/asr1.c"

#define TEST_MAP 24576
#define TEST_FLASH_START 512
#define TEST_FLASH_BYTES 4352
#define TEST_BLOCK_BYTES 4096

static const char *test_name;

static int is_case(const char *name)
{
    return strcmp(test_name, name) == 0;
}

void qd_log(const char *format, ...)
{
    (void)format;
}

int WtptpDownLoad_GetDeviceBootType(struct CBinFileWtp *me, qd_flash_state_t *flash_state)
{
    (void)me;
    (void)flash_state;
    assert(!"FBF validation must not start WTP");
    return -1;
}

static void write_at(FILE *file, long offset, const void *data, size_t size)
{
    assert(fseek(file, offset, SEEK_SET) == 0);
    assert(fwrite(data, 1, size, file) == size);
}

static void write_u32(FILE *file, uint32_t value)
{
    value = htole32(value);
    assert(fwrite(&value, sizeof(value), 1, file) == 1);
}

static void write_entry(FILE *file, const char *name, const uint32_t ranges[6])
{
    write_u32(file, strlen(name));
    assert(fwrite(name, 1, strlen(name), file) == strlen(name));
    for (size_t i = 0; i < 6; ++i)
    {
        write_u32(file, ranges[i]);
    }
}

static void make_flash(uint8_t data[TEST_FLASH_BYTES])
{
    memset(data, 0x3c, TEST_FLASH_BYTES);
    uint32_t id = htole32(FBFD);
    memcpy(data, &id, sizeof(id));
    MasterBlockHeader header = {
        .Unique = "Marvell_FBF",
        .Size_of_Block = htole16(TEST_BLOCK_BYTES),
        .nOfDevices = htole32(1),
        .deviceHeaderOffset = { htole32(128) },
    };
    memcpy(data + 4, &header, sizeof(header));
    data[4 + 128 + offsetof(DeviceHeader_V11, ChipID)] = is_case("bad-chip") ? 1 : PLAT_NEZHA3;

    uint32_t erase = htole32(is_case("erase-all"));
    memcpy(data + 4 + 128 + offsetof(DeviceHeader_V11, FlashOpt), &erase, sizeof(erase));
    memcpy(data + 4 + TEST_BLOCK_BYTES, is_case("wrong-model") ? "Wrong model " : "RG255AACN_AA ", 13);
}

static void make_container(FILE *file, const uint8_t flash[TEST_FLASH_BYTES])
{
    const uint32_t tim = htole32(TIMH);
    const uint32_t dkb = htole32(DKBI);
    write_at(file, 4, &tim, sizeof(tim));
    write_at(file, 256, &dkb, sizeof(dkb));
    write_at(file, 14004, &tim, sizeof(tim));
    write_at(file, 15004, &tim, sizeof(tim));

    uint32_t flash_ranges[6] = { TEST_FLASH_START, 0, 0, 0, 0,
                                 TEST_FLASH_START + TEST_FLASH_BYTES };
    if (is_case("segmented-layout") || is_case("overlap"))
    {
        flash_ranges[1] = TEST_FLASH_START + 4000;
        flash_ranges[2] = 9000;
        flash_ranges[3] = 9200;
        flash_ranges[4] = is_case("overlap") ? 9199 : 13000;
        flash_ranges[5] = flash_ranges[4] + TEST_FLASH_BYTES - 4200;
        write_at(file, TEST_FLASH_START, flash, 4000);
        write_at(file, 9000, flash + 4000, 200);
        write_at(file, flash_ranges[4], flash + 4200, TEST_FLASH_BYTES - 4200);
    }
    else
    {
        write_at(file, TEST_FLASH_START, flash, TEST_FLASH_BYTES);
    }

    assert(fseek(file, TEST_MAP, SEEK_SET) == 0);
    const uint32_t dkb_ranges[6] = { 256, 0, 0, 0, 0, 300 };
    const uint32_t rom_tim_ranges[6] = { 0, 0, 0, 0, 0, 128 };
    const uint32_t flash_tim_ranges[6] = { 14000, 0, 0, 0, 0, 14128 };
    const uint32_t other_tim_ranges[6] = { 15000, 0, 0, 0, 0, 15128 };
    if (is_case("too-many"))
    {
        write_u32(file, QD_FBF_MAX_IMAGES + 1);
    }
    else if (is_case("multiple-ddr"))
    {
        write_u32(file, 6);
    }
    else
    {
        write_u32(file, 4);
    }
    write_entry(file, "Dkb.bin", dkb_ranges);
    write_entry(file, "DKB_timheader.bin", rom_tim_ranges);
    write_entry(file, is_case("multiple-ddr") ? "0x0855_FBF_timheader.bin" : "FBF_timheader.bin", flash_tim_ranges);
    write_entry(file, is_case("multiple-ddr") ? "0x0855_FBF0_h.bin" : "FBF0_h.bin", flash_ranges);
    if (is_case("multiple-ddr"))
    {
        write_entry(file, "0x0955_FBF_Ntimheader.bin", other_tim_ranges);
        write_entry(file, "0x0955_FBF1_h.bin", flash_ranges);
    }
    if (is_case("truncated"))
    {
        assert(fseek(file, -1, SEEK_CUR) == 0);
    }
    write_u32(file, TEST_MAP);
    assert(fflush(file) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    test_name = argv[1];
    FILE *file = tmpfile();
    assert(file);

    uint8_t expected[TEST_FLASH_BYTES];
    make_flash(expected);
    make_container(file, expected);

    int ok = fbfdownloader_read_map(file);
    if (is_case("aliases") || is_case("single-layout") || is_case("segmented-layout") || is_case("multiple-ddr"))
    {
        assert(ok);
        uint8_t actual[TEST_FLASH_BYTES];
        assert(qd_fbf_read(&g_qd_fbf, QD_FBF_FLASH, 0, actual, sizeof(actual)) == sizeof(actual));
        assert(memcmp(expected, actual, sizeof(actual)) == 0);
        assert(qd_fbf_read(&g_qd_fbf, QD_FBF_FLASH, sizeof(actual) - 1, actual, 2) == 0);
        if (is_case("multiple-ddr"))
        {
            assert(g_qd_fbf.image_count == 6 && g_qd_fbf.images[3].ddr == 0x0855 &&
                   g_qd_fbf.images[5].ddr == 0x0955);
        }
    }
    else
    {
        assert(!ok);
    }

    assert(fclose(file) == 0);
    return 0;
}
