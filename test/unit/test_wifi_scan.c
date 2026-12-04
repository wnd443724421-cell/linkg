/**
 * @file test_wifi_scan.c
 * @brief 信道统计与附近网络解析回归
 * @author Dawn
 * @version 1.0.0
 * @date 2026-11-13
 */
#include "wifi_scan.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "linkg_wifi_ops.h"

#include "wifi_platform_internal.h"

/**
 * @brief 按信道查找结果索引，避免依赖测试版和正式版的固定排列位置。
 */
static uint32_t channel_index(const linkg_wifi_scan_result_t *result, uint32_t channel)
{
    uint32_t index;

    for (index = 0U; index < result->channel_count; index++)
    {
        if (result->channels[index].channel == channel)
        {
            return index;
        }
    }

    assert(0);
    return 0U;
}

/**
 * @brief 验证加权计数、零繁忙和缺失数据。
 */
int main(void)
{
    linkg_wifi_scan_result_t result;
    char                     row[256];
    uint32_t                 ch149;
    uint32_t                 ch153;
    uint32_t                 ch157;
    uint32_t                 index;

    wifi_scan_result_init(&result);
    assert(result.channel_count == (LINKG_WIFI_ENABLE_EXTENDED_CHANNELS ? 28U : 5U));
    assert(!linkg_wifi_channel_valid(LINKG_WIFI_WORK_MODE_NARROW, 144U));
    assert(!linkg_wifi_channel_valid(LINKG_WIFI_WORK_MODE_WIDE, 144U));
    assert(!linkg_wifi_wide_channel_bandwidth_valid(144U, LINKG_WIFI_WIDE_BANDWIDTH_20_MHZ));
    assert(!linkg_wifi_wide_channel_bandwidth_valid(144U, LINKG_WIFI_WIDE_BANDWIDTH_40_MHZ));
    assert(!linkg_wifi_wide_channel_bandwidth_valid(144U, LINKG_WIFI_WIDE_BANDWIDTH_80_MHZ));
    assert(linkg_wifi_channel_valid(LINKG_WIFI_WORK_MODE_NARROW, 140U) == (LINKG_WIFI_ENABLE_EXTENDED_CHANNELS != 0));
    assert(linkg_wifi_wide_channel_bandwidth_valid(140U, LINKG_WIFI_WIDE_BANDWIDTH_20_MHZ) == (LINKG_WIFI_ENABLE_EXTENDED_CHANNELS != 0));
    assert(!linkg_wifi_wide_channel_bandwidth_valid(140U, LINKG_WIFI_WIDE_BANDWIDTH_40_MHZ));
    assert(!linkg_wifi_wide_channel_bandwidth_valid(140U, LINKG_WIFI_WIDE_BANDWIDTH_80_MHZ));
    assert(!linkg_wifi_wide_channel_bandwidth_valid(165U, LINKG_WIFI_WIDE_BANDWIDTH_40_MHZ));
    assert(!linkg_wifi_wide_channel_bandwidth_valid(165U, LINKG_WIFI_WIDE_BANDWIDTH_80_MHZ));
    assert(result.channel_count <= LINKG_WIFI_SCAN_CHANNEL_MAX);
    for (index = 0U; index < result.channel_count; index++)
    {
        assert(result.channels[index].channel != 144U);
        assert(linkg_wifi_channel_valid(LINKG_WIFI_WORK_MODE_WIDE, (uint16_t)result.channels[index].channel));
    }
    ch149 = channel_index(&result, 149U);
    ch153 = channel_index(&result, 153U);
    ch157 = channel_index(&result, 157U);
    assert(result.channels[channel_index(&result, 165U)].frequency_mhz == 5825U);
    if (LINKG_WIFI_ENABLE_EXTENDED_CHANNELS)
    {
        assert(result.channels[channel_index(&result, 36U)].frequency_mhz == 5180U);
        assert(result.channels[channel_index(&result, 184U)].frequency_mhz == 4920U);
        assert(result.channels[channel_index(&result, 196U)].frequency_mhz == 4980U);
    }
    assert(wifi_scan_parse_survey(&result, "frequency: 5745 MHz\nnoise: -96 dBm\nchannel active time: 35 ms\nchannel busy time: 7 ms\n") == 0);
    assert(wifi_scan_parse_survey(&result, "frequency: 5745 MHz\nnoise: -98 dBm\nchannel active time: 65 ms\nchannel busy time: 13 ms\nfrequency: 5765 MHz\nnoise: -99 dBm\nchannel active time: 35 ms\nchannel busy time: 0 ms\n") == 0);
    assert(result.channels[ch149].active_ms == 100U && result.channels[ch149].busy_ms == 20U);
    assert(result.channels[ch149].peak_busy_percent == 20.0);
    assert(result.channels[ch153].samples == 1U && result.channels[ch153].busy_ms == 0U);
    assert(result.channels[ch157].samples == 0U);
    assert(wifi_scan_parse_survey(&result, "frequency: 5785 MHz\nchannel active time: 0 ms\nchannel busy time: 0 ms\nfrequency: 5805 MHz\nchannel active time: 35 ms\nchannel busy time: 36 ms\n") == -ENODATA);
    assert(wifi_scan_parse_survey(&result, "frequency: 5825 MHz\nchannel active time: 35 ms\nchannel busy time: 0 ms\nfrequency: 5825 MHz\nchannel active time: 35 ms\nchannel busy time: 0 ms\n") == -ENODATA);
    assert(wifi_scan_parse_survey(&result, "frequency: 4920 MHz\nchannel active time: 35 ms\nchannel busy time: 0 ms\n") ==
           (LINKG_WIFI_ENABLE_EXTENDED_CHANNELS ? 0 : -ENODATA));
    assert(wifi_scan_parse_survey(&result, "frequency: 5180 MHz\nchannel active time: 35 ms\nchannel busy time: 5 ms\n") ==
           (LINKG_WIFI_ENABLE_EXTENDED_CHANNELS ? 0 : -ENODATA));
    assert(wifi_scan_parse_survey(&result, "frequency: 5920 MHz\nchannel active time: 35 ms\nchannel busy time: 0 ms\n") == -ENODATA);
    assert(wifi_scan_parse_survey(&result, "frequency: 5720 MHz\nnoise: -96 dBm\nchannel active time: 35 ms\nchannel busy time: 5 ms\n") == -ENODATA);
    assert(wifi_scan_parse_survey(&result, "") == -ENODATA);
    for (unsigned i = 0; i < 30U; i++)
    {
        (void)wifi_scan_parse_survey(&result, "frequency: 5745 MHz\nnoise: -96 dBm\nchannel active time: 35 ms\nchannel busy time: 7 ms\n");
    }
    assert(result.channels[ch149].samples == LINKG_WIFI_SCAN_ROUND_COUNT);
    assert(result.channels[ch149].noise_samples == LINKG_WIFI_SCAN_ROUND_COUNT);
    wifi_scan_result_init(&result);
    assert(wifi_scan_parse_bss(&result, "AA:BB:CC:DD:EE:01\t5745\t-51\t[ESS]\tLinkG\naa:bb:cc:dd:ee:02\t5765\t-69\t[ESS]\tLinkG\naa:bb:cc:dd:ee:03\t5805\t-67\t[ESS]\t\n") == 0);
    assert(result.bss_count == 3U && result.bss[2].ssid[0] == '\0');
    assert(wifi_scan_parse_bss(&result, "aa:bb:cc:dd:ee:01\t5745\t-71\t[WPA2]\tLinkG\n") == 0);
    assert(result.bss_count == 3U && result.bss[0].signal_dbm == -71);
    assert(wifi_scan_parse_bss(&result, "aa:bb:cc:dd:ee:04\t2412\t-41\t[ESS]\tother\naa:bb:cc:dd:ee:05\t5745\t0\t[ESS]\tinvalid\naa:bb:cc:dd:ee:0z\t5745\t-60\t[ESS]\tinvalid\n") == 0);
    assert(result.bss_count == 3U);
    for (unsigned i = 0; i < LINKG_WIFI_SCAN_BSS_MAX + 3U; i++)
    {
        (void)snprintf(row, sizeof(row), "02:00:00:00:%02x:%02x\t5745\t-60\t[ESS]\tcap\n", i / 256U, i % 256U);
        assert(wifi_scan_parse_bss(&result, row) == 0);
    }
    assert(result.bss_count == LINKG_WIFI_SCAN_BSS_MAX && result.bss_truncated);
    wifi_scan_result_init(&result);
    assert(wifi_scan_parse_bss(&result, "aa:bb:cc:dd:ee:01\t5180\t-51\t[ESS]\tExtended36\naa:bb:cc:dd:ee:02\t4920\t-60\t[ESS]\tExtended184\naa:bb:cc:dd:ee:03\t5920\t-55\t[ESS]\tWrong\n") == 0);
    assert(result.bss_count == (LINKG_WIFI_ENABLE_EXTENDED_CHANNELS ? 2U : 0U));
    if (LINKG_WIFI_ENABLE_EXTENDED_CHANNELS)
    {
        assert(result.bss[0].channel == 36U && result.bss[1].channel == 184U);
    }
    wifi_scan_result_init(&result);
    assert(wifi_scan_parse_bss(&result, "aa:bb:cc:dd:ee:01\t5720\t-51\t[ESS]\tUnsupported144\n") == 0);
    assert(result.bss_count == 0U);
    puts("scan parser regression passed");
    return 0;
}
