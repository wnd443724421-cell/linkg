/**
 * @file test_switch_member_status.c
 * @brief 成员展示独立差分、方向、会话及失效测试
 */
#include "test_assert.h"
#include <errno.h>
#include <string.h>
#include "../../core/switch/switch_member_status.c"

linkg_switch_context_t g_switch = {.lock = PTHREAD_MUTEX_INITIALIZER};
static uint64_t test_now = 1000000ULL;
static linkg_discovery_session_snapshot_t test_sessions = {11U, 22U};

uint64_t linkg_time_monotonic_us(void)
{
    return test_now;
}

linkg_switch_peer_runtime_t *linkg_switch_find_peer_locked(uint8_t node_id)
{
    for (uint32_t index = 0U; index < LINKG_SWITCH_PEER_MAX; index++)
    {
        if (g_switch.peers[index].used && g_switch.peers[index].peer_node_id == node_id)
        {
            return &g_switch.peers[index];
        }
    }
    return NULL;
}

linkg_switch_peer_runtime_t *linkg_switch_find_peer_generation_locked(uint8_t node_id, uint32_t generation)
{
    linkg_switch_peer_runtime_t *peer = linkg_switch_find_peer_locked(node_id);
    return peer != NULL && peer->generation == generation ? peer : NULL;
}

int linkg_discovery_get_session_snapshot(uint8_t node_id, linkg_discovery_session_snapshot_t *out)
{
    (void)node_id;
    *out = test_sessions;
    return 0;
}

static void test_loss_windows(void)
{
    linkg_switch_member_rx_base_t base = {0};
    linkg_switch_member_loss_t loss;
    linkg_switch_wire_member_rx_t sample = {.flags = 1U, .counter_epoch = 1U, .received_packets = 100U};

    _linkg_switch_member_loss(&base, &sample, 1000000ULL, &loss);
    TEST_CHECK_EQ(loss.state, LINKG_SWITCH_MEMBER_LOSS_PENDING);
    _linkg_switch_member_loss(&base, &sample, 2000000ULL, &loss);
    TEST_CHECK_EQ(loss.state, LINKG_SWITCH_MEMBER_LOSS_IDLE);
    TEST_CHECK_EQ(loss.loss_permille, 0U);
    sample.received_packets += 90U;
    sample.lost_packets += 10U;
    _linkg_switch_member_loss(&base, &sample, 3000000ULL, &loss);
    TEST_CHECK_EQ(loss.state, LINKG_SWITCH_MEMBER_LOSS_SAMPLED);
    TEST_CHECK_EQ(loss.loss_permille, 100U);
    sample.counter_epoch++;
    _linkg_switch_member_loss(&base, &sample, 4000000ULL, &loss);
    TEST_CHECK_EQ(loss.state, LINKG_SWITCH_MEMBER_LOSS_PENDING);
    sample.received_packets = 1U;
    sample.lost_packets = 0U;
    _linkg_switch_member_loss(&base, &sample, 5000000ULL, &loss);
    TEST_CHECK_EQ(loss.state, LINKG_SWITCH_MEMBER_LOSS_PENDING);
    _linkg_switch_member_loss(&base, &sample, 9000001ULL, &loss);
    TEST_CHECK_EQ(loss.state, LINKG_SWITCH_MEMBER_LOSS_PENDING);
    sample.flags = 0U;
    _linkg_switch_member_loss(&base, &sample, 10000000ULL, &loss);
    TEST_CHECK_EQ(loss.state, LINKG_SWITCH_MEMBER_LOSS_UNAVAILABLE);
    TEST_CHECK(!base.initialized);
    sample.flags = 1U;
    sample.counter_epoch = 8U;
    sample.received_packets = UINT64_MAX - 100U;
    sample.lost_packets = UINT64_MAX - 100U;
    _linkg_switch_member_loss(&base, &sample, 11000000ULL, &loss);
    sample.received_packets += 90U;
    sample.lost_packets += 10U;
    _linkg_switch_member_loss(&base, &sample, 12000000ULL, &loss);
    TEST_CHECK_EQ(loss.loss_permille, 100U);
}

static void test_local_reset_and_rates(void)
{
    linkg_switch_member_path_runtime_t state = {0};
    linkg_switch_member_raw_t raw = {.link_id = 1U, .available = true, .stats_valid = true, .rx_valid = true};
    linkg_switch_wire_member_rx_t wire;
    uint32_t epoch;

    _linkg_switch_member_local_locked(&state, &raw, true, 1000000ULL, &wire);
    epoch = wire.counter_epoch;
    TEST_CHECK(!state.view.traffic_valid);
    raw.stats.tx_bytes = 1000U;
    raw.stats.rx_bytes = 2000U;
    _linkg_switch_member_local_locked(&state, &raw, true, 2000000ULL, &wire);
    TEST_CHECK_EQ(state.view.tx_bps, 8000U);
    TEST_CHECK_EQ(state.view.rx_bps, 16000U);
    TEST_CHECK_EQ(state.local_loss.state, LINKG_SWITCH_MEMBER_LOSS_IDLE);
    TEST_CHECK_EQ(epoch, wire.counter_epoch);
    raw.link_id++;
    _linkg_switch_member_local_locked(&state, &raw, true, 3000000ULL, &wire);
    TEST_CHECK(!state.view.traffic_valid);
    TEST_CHECK(wire.counter_epoch != epoch);
    _linkg_switch_member_local_locked(&state, &raw, false, 4000000ULL, &wire);
    TEST_CHECK(!state.view.available);
    TEST_CHECK_EQ(wire.flags, 0U);
}

static void test_direction_signal_and_staleness(void)
{
    linkg_switch_member_runtime_t runtime = {0};
    linkg_switch_member_status_t ap;
    linkg_switch_member_status_t sta;

    for (uint32_t index = 0U; index < 2U; index++)
    {
        runtime.paths[index].view.available = true;
        runtime.paths[index].view.observed = true;
        runtime.paths[index].view.updated_us = 1000000ULL;
        runtime.paths[index].local_loss.state = LINKG_SWITCH_MEMBER_LOSS_SAMPLED;
        runtime.paths[index].local_loss.loss_permille = 10U;
        runtime.paths[index].remote_loss.state = LINKG_SWITCH_MEMBER_LOSS_SAMPLED;
        runtime.paths[index].remote_loss.loss_permille = 20U;
    }
    runtime.remote_us = 1000000ULL;
    runtime.signal_flags = 1U;
    runtime.rsrp_dbm = -95;
    runtime.signal_age_ms = 4000U;
    linkg_switch_member_status_copy_locked(&ap, &runtime, LINKG_DEVICE_ROLE_AP, 2000000ULL);
    linkg_switch_member_status_copy_locked(&sta, &runtime, LINKG_DEVICE_ROLE_STA, 2000000ULL);
    TEST_CHECK_EQ(ap.links[0].uplink_loss.loss_permille, 10U);
    TEST_CHECK_EQ(ap.links[0].downlink_loss.loss_permille, 20U);
    TEST_CHECK_EQ(sta.links[0].uplink_loss.loss_permille, 20U);
    TEST_CHECK_EQ(sta.links[0].downlink_loss.loss_permille, 10U);
    TEST_CHECK_EQ(ap.links[1].signal_dbm, -95);
    TEST_CHECK_EQ(sta.links[1].signal_dbm, -95);
    TEST_CHECK_EQ(sta.links[1].signal_age_ms, 5000U);
    runtime.signal_flags = 0U;
    runtime.paths[1].view.signal_valid = true;
    runtime.paths[1].view.signal_dbm = -50;
    linkg_switch_member_status_copy_locked(&sta, &runtime, LINKG_DEVICE_ROLE_STA, 2000000ULL);
    TEST_CHECK(!sta.links[1].signal_valid);
    linkg_switch_member_status_copy_locked(&ap, &runtime, LINKG_DEVICE_ROLE_AP, 5000000ULL);
    TEST_CHECK(!ap.links[0].observed);
    TEST_CHECK_EQ(ap.links[0].uplink_loss.state, LINKG_SWITCH_MEMBER_LOSS_STALE);
    TEST_CHECK_EQ(ap.links[0].downlink_loss.state, LINKG_SWITCH_MEMBER_LOSS_STALE);
}

static void test_sessions_sequences_and_peers(void)
{
    linkg_switch_wire_member_status_t report = {.sender_session_id = 22U, .receiver_session_id = 11U};
    linkg_switch_peer_runtime_t *peer = &g_switch.peers[0];

    g_switch.running = true;
    memset(g_switch.peers, 0, sizeof(g_switch.peers));
    peer->used = true;
    peer->peer_node_id = 2U;
    peer->generation = 1U;
    g_switch.peers[1].used = true;
    g_switch.peers[1].peer_node_id = 3U;
    g_switch.peers[1].generation = 2U;
    TEST_CHECK_EQ(linkg_switch_member_status_receive(2U, UINT32_MAX, &report), 0);
    TEST_CHECK_EQ(peer->member.remote_id, UINT32_MAX);
    test_now += 1000000ULL;
    TEST_CHECK_EQ(linkg_switch_member_status_receive(2U, 1U, &report), 0);
    TEST_CHECK_EQ(peer->member.remote_id, 1U);
    TEST_CHECK_EQ(g_switch.peers[1].member.remote_id, 0U);
    report.rsrp_dbm = -70;
    TEST_CHECK_EQ(linkg_switch_member_status_receive(2U, UINT32_MAX, &report), 0);
    TEST_CHECK_EQ(peer->member.rsrp_dbm, 0);
    report.sender_session_id = 99U;
    TEST_CHECK_EQ(linkg_switch_member_status_receive(2U, 2U, &report), -ESTALE);
    report.sender_session_id = 22U;
    report.receiver_session_id = 99U;
    TEST_CHECK_EQ(linkg_switch_member_status_receive(2U, 2U, &report), -ESTALE);
    report.receiver_session_id = 11U;
    linkg_switch_status_reset_peer(2U);
    TEST_CHECK_EQ(peer->member.remote_us, 0U);
    TEST_CHECK_EQ(peer->member.revision, 1U);
    TEST_CHECK_EQ(linkg_switch_member_status_receive(2U, 2U, &report), 0);
    TEST_CHECK_EQ(peer->member.remote_id, 2U);
    TEST_CHECK_EQ(linkg_switch_member_status_receive(9U, 2U, &report), -ENOENT);
}


/****************************** 周期采集与发送流程 ******************************/

static linkg_wifi_status_snapshot_t source_wifi;
static linkg_cellular_status_snapshot_t source_cellular;
static linkg_switch_wire_member_status_t sent_reports[LINKG_SWITCH_PEER_MAX];
static uint32_t sent_count;
static uint32_t radio_queries;
static uint32_t config_reads;
static bool cellular_enabled = true;
static uint8_t source_mac[6] = {1U, 2U, 3U, 4U, 5U, 6U};
static unsigned char path_token;

uint64_t linkg_time_elapsed_ms(void)
{
    return test_now / 1000ULL;
}

uint32_t linkg_link_manager_get_id(linkg_link_access_t access)
{
    return access == LINKG_LINK_ACCESS_WIFI ? 1U : 2U;
}

static uint32_t g_test_link_references;

/**
 * @brief 模拟成员采集持有的Link引用。
 */
int linkg_link_manager_acquire(uint32_t link_id, linkg_link_t **out)
{
    (void)link_id;
    *out = (linkg_link_t *)&path_token;
    g_test_link_references++;

    return 0;
}

/**
 * @brief 检查成员采集对称释放Link引用。
 */
void linkg_link_manager_release(linkg_link_t *link)
{
    TEST_CHECK(link == (linkg_link_t *)&path_token);
    TEST_CHECK(g_test_link_references > 0U);
    g_test_link_references--;
}

int linkg_node_acquire_path(uint8_t node_id, uint32_t link_id, linkg_path_t **path, linkg_path_endpoint_t *next_hop)
{
    (void)node_id;
    (void)link_id;
    (void)next_hop;
    *path = (linkg_path_t *)&path_token;
    return 0;
}

void linkg_path_release(linkg_path_t *path)
{
    (void)path;
}

int linkg_path_get_stats(linkg_path_t *path, linkg_path_stats_t *stats)
{
    (void)path;
    memset(stats, 0, sizeof(*stats));
    stats->tx_bytes = test_now / 1000ULL;
    stats->rx_bytes = test_now / 500ULL;
    return 0;
}

int linkg_wifi_link_get_rx_stats(linkg_link_t *link, uint8_t node_id, linkg_wifi_rx_stats_t *stats)
{
    (void)link;
    (void)node_id;
    memset(stats, 0, sizeof(*stats));
    stats->received_packets = test_now / 100000ULL;
    return 0;
}

int linkg_cellular_link_get_rx_stats(linkg_link_t *link, uint8_t node_id, linkg_cellular_rx_stats_t *stats)
{
    (void)link;
    (void)node_id;
    memset(stats, 0, sizeof(*stats));
    stats->received_packets = test_now / 100000ULL;
    return 0;
}

int linkg_config_get_links(linkg_links_config_t *out)
{
    config_reads++;
    memset(out, 0, sizeof(*out));
    out->wifi.enabled = true;
    out->cellular.enabled = cellular_enabled;
    return 0;
}

int linkg_config_get_paths(linkg_paths_config_t *out)
{
    memset(out, 0, sizeof(*out));
    out->wifi.enabled = true;
    out->cellular.enabled = cellular_enabled;
    return 0;
}

int linkg_wifi_get_status(linkg_wifi_status_snapshot_t *out)
{
    radio_queries++;
    *out = source_wifi;
    return 0;
}

int linkg_cellular_get_status(linkg_cellular_status_snapshot_t *out)
{
    radio_queries++;
    *out = source_cellular;
    return 0;
}

int linkg_cellular_get_internet_available(linkg_cellular_available_type_t type, bool *available)
{
    (void)type;
    *available = cellular_enabled;
    return 0;
}

int linkg_path_probe_get_peer_snapshot(uint8_t node_id, linkg_path_probe_peer_snapshot_t *out)
{
    (void)node_id;
    memset(out, 0, sizeof(*out));
    out->wifi.active = true;
    out->cellular.active = cellular_enabled;
    for (uint32_t index = 0U; index < LINKG_TRANSPORT_CLASS_COUNT; index++)
    {
        out->wifi.classes[index].valid = true;
        out->wifi.classes[index].reachable = true;
        out->wifi.classes[index].rtt_us = 2000U;
        out->wifi.classes[index].updated_us = test_now;
    }
    return 0;
}

int linkg_discovery_wifi_rx_get_authorized_mac(uint8_t node_id, uint8_t mac[6], bool *require_mac)
{
    (void)node_id;
    memcpy(mac, source_mac, 6U);
    *require_mac = true;
    return 0;
}

bool linkg_switch_peer_generation_current(uint8_t node_id, uint32_t generation)
{
    return linkg_switch_find_peer_generation_locked(node_id, generation) != NULL;
}

int linkg_switch_tx_send_member_status(linkg_packet_pool_t *pool, uint8_t node_id, uint32_t message_id, const linkg_switch_wire_member_status_t *report)
{
    (void)pool;
    (void)node_id;
    (void)message_id;
    sent_reports[sent_count++] = *report;
    return 0;
}

static void test_worker_collection_and_forwarding(void)
{
    linkg_switch_peer_runtime_t *peer = &g_switch.peers[0];
    linkg_switch_member_status_t copy;
    uint32_t reads;

    memset(g_switch.peers, 0, sizeof(g_switch.peers));
    memset(&source_wifi, 0, sizeof(source_wifi));
    memset(&source_cellular, 0, sizeof(source_cellular));
    g_switch.role = LINKG_DEVICE_ROLE_AP;
    g_switch.running = true;
    g_switch.next_member_us = 0U;
    peer->used = true;
    peer->peer_node_id = 2U;
    peer->generation = 9U;
    test_now = 10000000ULL;
    source_wifi.role.ap.peer_count = 2U;
    // MAC不匹配的第一个条目不能串用到节点2。
    source_wifi.role.ap.peers[0].rssi_dbm = -10;
    source_wifi.role.ap.peers[1].valid = true;
    source_wifi.role.ap.peers[1].statistics_valid = true;
    source_wifi.role.ap.peers[1].state = LINKG_WIFI_PEER_STATE_CONNECTED;
    source_wifi.role.ap.peers[1].rssi_dbm = -61;
    source_wifi.role.ap.peers[1].statistics_updated_ms = test_now / 1000ULL;
    memcpy(source_wifi.role.ap.peers[1].mac, source_mac, 6U);
    source_cellular.network.serving_cell.rsrp_valid = true;
    source_cellular.network.serving_cell.rsrp_dbm = -91;
    source_cellular.network.serving_cell.updated_ms = test_now / 1000ULL;
    sent_count = 0U;
    TEST_CHECK_EQ(linkg_switch_member_status_process(test_now), 0);
    TEST_CHECK_EQ(sent_count, 1U);
    TEST_CHECK_EQ(g_test_link_references, 0U);
    TEST_CHECK_EQ(sent_reports[0].signal_flags, 1U);
    TEST_CHECK_EQ(sent_reports[0].rsrp_dbm, -91);
    TEST_CHECK_EQ(sent_reports[0].signal_age_ms, 0U);
    TEST_CHECK_EQ(sent_reports[0].sender_session_id, 11U);
    TEST_CHECK_EQ(sent_reports[0].receiver_session_id, 22U);
    TEST_CHECK_EQ(peer->member.paths[0].view.signal_dbm, -61);
    TEST_CHECK_EQ(sent_reports[0].rx[0].flags, 1U);
    reads = radio_queries;
    TEST_CHECK_EQ(linkg_switch_member_status_process(test_now + 500000ULL), 0);
    TEST_CHECK_EQ(sent_count, 1U);
    TEST_CHECK_EQ(radio_queries, reads);
    test_now += 1000000ULL;
    TEST_CHECK_EQ(linkg_switch_member_status_process(test_now), 0);
    TEST_CHECK_EQ(sent_reports[1].signal_age_ms, 1000U);
    TEST_CHECK(peer->member.paths[0].view.traffic_valid);
    // 没收到对端报告时，本机-91 dBm不能成为页面的对端信号。
    linkg_switch_member_status_copy_locked(&copy, &peer->member, LINKG_DEVICE_ROLE_AP, test_now);
    TEST_CHECK(!copy.links[1].signal_valid);
    test_now += 16000000ULL;
    TEST_CHECK_EQ(linkg_switch_member_status_process(test_now), 0);
    TEST_CHECK_EQ(sent_reports[2].signal_flags, 0U);
    cellular_enabled = false;
    test_now += 1000000ULL;
    TEST_CHECK_EQ(linkg_switch_member_status_process(test_now), 0);
    TEST_CHECK_EQ(sent_reports[3].rx[1].flags, 0U);
    TEST_CHECK_EQ(sent_reports[3].rx[0].flags, 1U);
    TEST_CHECK(!peer->member.paths[1].view.enabled);
    TEST_CHECK(config_reads > 0U);
    cellular_enabled = true;
}

static void test_status_snapshot_is_read_only(void)
{
    linkg_switch_status_t first;
    linkg_switch_status_t second;
    linkg_switch_member_runtime_t before;
    linkg_switch_peer_runtime_t *peer;
    uint32_t queries = radio_queries;

    memset(g_switch.peers, 0, sizeof(g_switch.peers));
    g_switch.initialized = true;
    g_switch.role = LINKG_DEVICE_ROLE_AP;
    g_switch.local_node_id = 1U;
    test_now = 20000000ULL;

    for (uint32_t index = 0U; index < LINKG_SWITCH_PEER_MAX; index++)
    {
        peer = &g_switch.peers[index];
        peer->used = true;
        peer->peer_node_id = (uint8_t)(index + 2U);
        peer->plan.classes[0].primary_link_id = 100U + index;
        peer->member.remote_us = test_now;
        peer->member.signal_flags = 1U;
        peer->member.rsrp_dbm = -90 - (int32_t)index;
        for (uint32_t access = 0U; access < 2U; access++)
        {
            peer->member.paths[access].view.available = true;
            peer->member.paths[access].view.observed = true;
            peer->member.paths[access].view.traffic_valid = true;
            peer->member.paths[access].view.tx_bps = 8000U + index;
            peer->member.paths[access].view.updated_us = test_now;
            peer->member.paths[access].local_loss.state = LINKG_SWITCH_MEMBER_LOSS_SAMPLED;
            peer->member.paths[access].local_loss.loss_permille = 10U;
            peer->member.paths[access].remote_loss.state = LINKG_SWITCH_MEMBER_LOSS_SAMPLED;
            peer->member.paths[access].remote_loss.loss_permille = 20U;
        }
    }

    before = g_switch.peers[0].member;
    TEST_CHECK_EQ(linkg_switch_get_status(&first), 0);
    TEST_CHECK_EQ(linkg_switch_get_status(&second), 0);
    TEST_CHECK_EQ(first.role, LINKG_DEVICE_ROLE_AP);
    TEST_CHECK_EQ(first.local_node_id, 1U);
    TEST_CHECK_EQ(first.member_count, LINKG_SWITCH_PEER_MAX);
    TEST_CHECK_EQ(first.collected_us, test_now);
    TEST_CHECK_EQ(memcmp(&first, &second, sizeof(first)), 0);
    TEST_CHECK_EQ(memcmp(&before, &g_switch.peers[0].member, sizeof(before)), 0);
    TEST_CHECK_EQ(radio_queries, queries);
    for (uint32_t index = 0U; index < first.member_count; index++)
    {
        TEST_CHECK_EQ(first.members[index].node_id, index + 2U);
        TEST_CHECK_EQ(first.members[index].plan.classes[0].primary_link_id, 100U + index);
        TEST_CHECK_EQ(first.members[index].links[1].signal_dbm, -90 - (int32_t)index);
        TEST_CHECK_EQ(first.members[index].links[0].tx_bps, 8000U + index);
        TEST_CHECK_EQ(first.members[index].links[0].uplink_loss.loss_permille, 10U);
        TEST_CHECK_EQ(first.members[index].links[0].downlink_loss.loss_permille, 20U);
    }

    // STA只有直接AP；同一缓存按角色转换方向，不复制旧角色结构。
    for (uint32_t index = 1U; index < LINKG_SWITCH_PEER_MAX; index++)
    {
        g_switch.peers[index].used = false;
    }
    g_switch.role = LINKG_DEVICE_ROLE_STA;
    g_switch.local_node_id = 2U;
    g_switch.peers[0].peer_node_id = 1U;
    TEST_CHECK_EQ(linkg_switch_get_status(&first), 0);
    TEST_CHECK_EQ(first.member_count, 1U);
    TEST_CHECK_EQ(first.members[0].node_id, 1U);
    TEST_CHECK_EQ(first.members[0].links[0].uplink_loss.loss_permille, 20U);
    TEST_CHECK_EQ(first.members[0].links[0].downlink_loss.loss_permille, 10U);
    test_now += LINKG_SWITCH_MEMBER_MAX_AGE_US + 1U;
    TEST_CHECK_EQ(linkg_switch_get_status(&second), 0);
    TEST_CHECK(!second.members[0].links[0].traffic_valid);
    TEST_CHECK(!second.members[0].links[1].signal_valid);
    TEST_CHECK_EQ(memcmp(&before, &g_switch.peers[0].member, sizeof(before)), 0);
}

static void test_status_snapshot_errors(void)
{
    linkg_switch_status_t result;
    linkg_switch_status_t empty = {0};

    TEST_CHECK_EQ(linkg_switch_get_status(NULL), -EINVAL);
    memset(&result, 0xA5, sizeof(result));
    g_switch.initialized = false;
    TEST_CHECK_EQ(linkg_switch_get_status(&result), -ENODEV);
    TEST_CHECK_EQ(memcmp(&result, &empty, sizeof(result)), 0);
    g_switch.initialized = true;
    g_switch.role = LINKG_DEVICE_ROLE_UNKNOWN;
    memset(&result, 0xA5, sizeof(result));
    TEST_CHECK_EQ(linkg_switch_get_status(&result), -EINVAL);
    TEST_CHECK_EQ(memcmp(&result, &empty, sizeof(result)), 0);
    g_switch.role = LINKG_DEVICE_ROLE_AP;
    memset(g_switch.peers, 0, sizeof(g_switch.peers));
    TEST_CHECK_EQ(linkg_switch_get_status(&result), 0);
    TEST_CHECK_EQ(result.member_count, 0U);
}

int main(void)
{
    TEST_RUN(test_worker_collection_and_forwarding);
    TEST_RUN(test_loss_windows);
    TEST_RUN(test_local_reset_and_rates);
    TEST_RUN(test_direction_signal_and_staleness);
    TEST_RUN(test_sessions_sequences_and_peers);
    TEST_RUN(test_status_snapshot_is_read_only);
    TEST_RUN(test_status_snapshot_errors);
    _Static_assert(sizeof(linkg_switch_member_runtime_t) * LINKG_SWITCH_PEER_MAX <= 16384U, "Member cache exceeds budget");
    return linkg_test_finish("switch_member_status");
}
