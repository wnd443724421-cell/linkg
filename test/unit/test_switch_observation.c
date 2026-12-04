/**
 * @file test_switch_observation.c
 * @brief 精简观测后的信号时效、关联判定与策略比特率回归测试
 */
#include "test_assert.h"
#include <string.h>
#include "../../core/switch/switch_observation.c"

static void test_radio_freshness_and_association(void)
{
    linkg_switch_observation_raw_t raw = {0};
    linkg_switch_wifi_radio_observation_t radio;
    linkg_wifi_peer_status_t *peer = &raw.wifi_status.role.sta.peer;

    raw.wifi_status_valid = true;
    raw.wifi_status.local.role = LINKG_DEVICE_ROLE_STA;
    raw.wifi_status.local.updated_ms = 10000U;
    raw.wifi_status.local.interface_state = LINKG_WIFI_INTERFACE_STATE_CONNECTED;
    raw.wifi_path_state = LINKG_SWITCH_OBSERVATION_USABLE;
    peer->valid = true;
    peer->statistics_valid = true;
    peer->statistics_updated_ms = 10000U;
    peer->state = LINKG_WIFI_PEER_STATE_CONNECTED;
    peer->rssi_dbm = -61;
    _linkg_switch_observation_build_wifi_radio(&raw, 20000000ULL, 10000ULL, &radio);
    TEST_CHECK(radio.valid);
    TEST_CHECK(radio.statistics_valid);
    TEST_CHECK_EQ(radio.rssi_dbm, -61);
    TEST_CHECK_EQ(_linkg_switch_observation_wifi_state(&raw, &radio), LINKG_SWITCH_OBSERVATION_USABLE);

    peer->statistics_updated_ms = 6999U;
    _linkg_switch_observation_build_wifi_radio(&raw, 20000000ULL, 10000ULL, &radio);
    TEST_CHECK(radio.valid);
    TEST_CHECK(!radio.statistics_valid);
    raw.wifi_status.local.updated_ms = 6999U;
    _linkg_switch_observation_build_wifi_radio(&raw, 20000000ULL, 10000ULL, &radio);
    TEST_CHECK(!radio.valid);
    TEST_CHECK_EQ(_linkg_switch_observation_wifi_state(&raw, &radio), LINKG_SWITCH_OBSERVATION_UNKNOWN);
    raw.wifi_status.local.updated_ms = 10000U;
    peer->statistics_updated_ms = 10001U;
    _linkg_switch_observation_build_wifi_radio(&raw, 20000000ULL, 10000ULL, &radio);
    TEST_CHECK(!radio.statistics_valid);
    raw.wifi_status.local.interface_state = LINKG_WIFI_INTERFACE_STATE_READY;
    TEST_CHECK_EQ(_linkg_switch_observation_wifi_state(&raw, &radio), LINKG_SWITCH_OBSERVATION_UNUSABLE);
    raw.wifi_status.local.interface_state = LINKG_WIFI_INTERFACE_STATE_CONNECTED;
    peer->state = LINKG_WIFI_PEER_STATE_DISCONNECTED;
    TEST_CHECK_EQ(_linkg_switch_observation_wifi_state(&raw, &radio), LINKG_SWITCH_OBSERVATION_UNUSABLE);
    raw.wifi_status_valid = false;
    _linkg_switch_observation_build_wifi_radio(&raw, 20000000ULL, 10000ULL, &radio);
    TEST_CHECK(!radio.valid);
    raw.wifi_status_valid = true;
    raw.wifi_status.local.role = LINKG_DEVICE_ROLE_AP;
    _linkg_switch_observation_build_wifi_radio(&raw, 20000000ULL, 10000ULL, &radio);
    TEST_CHECK(!radio.valid);
}

static void test_policy_bitrate_baselines(void)
{
    linkg_switch_traffic_sampler_t base = {0};
    linkg_switch_traffic_observation_t traffic;
    linkg_path_stats_t stats = {0};

    _linkg_switch_observation_update_traffic_locked(&base, 1U, &stats, 1000000ULL, &traffic);
    TEST_CHECK(!traffic.valid);
    stats.tx_bytes = 1000U;
    stats.rx_bytes = 2000U;
    _linkg_switch_observation_update_traffic_locked(&base, 1U, &stats, 2000000ULL, &traffic);
    TEST_CHECK(traffic.valid);
    TEST_CHECK_EQ(traffic.tx_bps, 8000U);
    TEST_CHECK_EQ(traffic.rx_bps, 16000U);
    TEST_CHECK_EQ(traffic.updated_us, 2000000ULL);
    _linkg_switch_observation_update_traffic_locked(&base, 1U, &stats, 3000000ULL, &traffic);
    TEST_CHECK(traffic.valid);
    TEST_CHECK_EQ(traffic.tx_bps, 0U);
    TEST_CHECK_EQ(traffic.rx_bps, 0U);
    stats.rx_bytes = 1U;
    _linkg_switch_observation_update_traffic_locked(&base, 1U, &stats, 4000000ULL, &traffic);
    TEST_CHECK(!traffic.valid);
    stats.tx_bytes += 100U;
    _linkg_switch_observation_update_traffic_locked(&base, 2U, &stats, 5000000ULL, &traffic);
    TEST_CHECK(!traffic.valid);
    _linkg_switch_observation_update_traffic_locked(&base, 2U, NULL, 6000000ULL, &traffic);
    TEST_CHECK(!base.initialized);
    TEST_CHECK(!traffic.valid);
}

int main(void)
{
    TEST_RUN(test_radio_freshness_and_association);
    TEST_RUN(test_policy_bitrate_baselines);
    return linkg_test_finish("switch_observation");
}
