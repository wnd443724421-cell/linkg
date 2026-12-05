/**
 * @file test_discovery_topology.c
 * @brief Discovery会话和拓扑版本回归测试
 */

#include "test_assert.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "linkg_link_manager.h"
#include "linkg_route.h"
#include "linkg_switch.h"
#include "linkg_switch_status.h"
#include "linkg_transport.h"

#include "discovery_internal.h"

linkg_discovery_context_t g_discovery;

static int g_reset_error;
static int g_node_update_error;

int __real_linkg_node_register_peer(const linkg_node_info_t *info);

/**
 * @brief 注入Node注册失败，其他情况复用真实Node实现。
 */
int __wrap_linkg_node_register_peer(const linkg_node_info_t *info)
{
    return g_node_update_error != 0 ? g_node_update_error : __real_linkg_node_register_peer(info);
}

/****************************** 运行依赖替身 ******************************/

/**
 * @brief 测试不绑定业务链路。
 */
uint32_t linkg_link_manager_get_id(linkg_link_access_t access)
{
    (void)access;
    return 0U;
}

/**
 * @brief 测试不启动业务链路。
 */
uint32_t linkg_link_manager_get_running_id(linkg_link_access_t access)
{
    (void)access;
    return 0U;
}

/**
 * @brief 测试Path无排队报文。
 */
int linkg_link_manager_purge_tx_path(linkg_path_t *path, uint32_t *purged_count)
{
    (void)path;
    *purged_count = 0U;
    return 0;
}

/**
 * @brief 模拟创建路由成功。
 */
int linkg_route_add_node(uint8_t node_id)
{
    (void)node_id;
    return 0;
}

/**
 * @brief 模拟删除路由成功。
 */
int linkg_route_remove_node(uint8_t node_id)
{
    (void)node_id;
    return 0;
}

/**
 * @brief 模拟注册Transport Peer成功。
 */
int linkg_transport_register_peer(uint8_t peer_node_id)
{
    (void)peer_node_id;
    return 0;
}

/**
 * @brief 模拟注销Transport Peer成功。
 */
int linkg_transport_unregister_peer(uint8_t peer_node_id)
{
    (void)peer_node_id;
    return 0;
}

/**
 * @brief 注入旧会话的Transport清理结果。
 */
int linkg_transport_reset_peer(uint8_t peer_node_id, bool clear_stats)
{
    (void)peer_node_id;
    (void)clear_stats;
    return g_reset_error;
}

/**
 * @brief 模拟切换计划不存在。
 */
int linkg_switch_get_plan(uint8_t peer_node_id, linkg_send_plan_t *plan)
{
    (void)peer_node_id;
    (void)plan;
    return -ENOENT;
}

/**
 * @brief 模拟设置切换计划成功。
 */
int linkg_switch_set_plan(uint8_t peer_node_id, const linkg_send_plan_t *plan)
{
    (void)peer_node_id;
    (void)plan;
    return 0;
}

/**
 * @brief 模拟移除切换计划成功。
 */
int linkg_switch_remove_plan(uint8_t peer_node_id)
{
    (void)peer_node_id;
    return 0;
}

/**
 * @brief 测试没有切换工作线程。
 */
int linkg_switch_wakeup(void)
{
    return 0;
}

/**
 * @brief 测试没有切换统计。
 */
void linkg_switch_status_reset_peer(uint8_t peer_node_id)
{
    (void)peer_node_id;
}

/****************************** 拓扑回归 ******************************/

/**
 * @brief 初始化AP及一台直接STA。
 */
static void test_topology_setup(linkg_discovery_report_t *report)
{
    const linkg_node_info_t local = {.node_id = 1U, .host_id = 1U, .role = LINKG_DEVICE_ROLE_AP};

    memset(&g_discovery, 0, sizeof(g_discovery));
    memset(report, 0, sizeof(*report));

    g_reset_error       = 0;
    g_node_update_error = 0;

    g_discovery.local_report.node      = local;
    g_discovery.topology_revision      = 1U;
    g_discovery.channels[0].registered = true;

    report->session_id   = 11U;
    report->revision     = 1U;
    report->node.node_id = 2U;
    report->node.host_id = 2U;
    report->node.role    = LINKG_DEVICE_ROLE_STA;
    report->wifi_mac[0]  = 2U;

    TEST_CHECK_EQ(linkg_node_init(&local), 0);
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, report, 100U), 0);
}

/**
 * @brief 核对AP发布的拓扑成员和版本。
 */
static void test_check_topology(uint64_t revision, uint8_t host_id)
{
    linkg_discovery_ap_sync_t sync;

    TEST_CHECK_EQ(_linkg_discovery_build_ap_sync_locked(&sync), 0);
    TEST_CHECK_EQ(sync.topology_revision, revision);
    TEST_CHECK_EQ(sync.node_count, host_id == 0U ? 0U : 1U);

    if (host_id != 0U)
    {
        TEST_CHECK_EQ(sync.nodes[0].node_id, 2U);
        TEST_CHECK_EQ(sync.nodes[0].host_id, host_id);
    }
}

/**
 * @brief 检查清理失败后退出、重复失败和主机号相同的恢复。
 */
static void test_session_cleanup_retry(void)
{
    linkg_discovery_report_t report;
    linkg_discovery_leave_t  leave;

    test_topology_setup(&report);
    test_check_topology(2U, 2U);

    report.session_id++;
    g_reset_error = -EIO;
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, &report, 101U), -EIO);
    TEST_CHECK(g_discovery.peers[0].online && g_discovery.peers[0].session_closed);
    test_check_topology(3U, 0U);

    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, &report, 102U), -EIO);
    test_check_topology(3U, 0U);

    g_reset_error = 0;
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, &report, 103U), 0);
    test_check_topology(4U, 2U);

    leave.session_id = report.session_id;
    leave.revision   = report.revision;
    leave.node_id    = report.node.node_id;
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_leave_locked(&leave, 104U), 0);
    test_check_topology(5U, 0U);
    TEST_CHECK_EQ(linkg_node_deinit(), 0);
}

/**
 * @brief 检查非法主机号、同会话变更和新会话Node更新。
 */
static void test_session_host_id_update(void)
{
    linkg_discovery_report_t   report;
    linkg_node_peer_snapshot_t peer;

    test_topology_setup(&report);
    report.node.host_id = 0U;
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, &report, 101U), -EINVAL);
    report.node.host_id = 255U;
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, &report, 102U), -EINVAL);
    report.node.host_id = 100U;
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, &report, 103U), -EINVAL);
    report.revision++;
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, &report, 104U), -EINVAL);
    test_check_topology(2U, 2U);

    report.session_id++;
    g_node_update_error = -EBUSY;
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, &report, 105U), -EBUSY);
    TEST_CHECK_EQ(linkg_node_get_peer_snapshot(2U, &peer), 0);
    TEST_CHECK_EQ(peer.info.host_id, 2U);
    test_check_topology(3U, 0U);

    g_node_update_error = 0;
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, &report, 106U), 0);
    TEST_CHECK_EQ(linkg_node_get_peer_snapshot(2U, &peer), 0);
    TEST_CHECK_EQ(peer.info.host_id, 100U);
    test_check_topology(4U, 100U);

    report.session_id++;
    report.node.host_id = 254U;
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, &report, 107U), 0);
    test_check_topology(5U, 254U);
    report.session_id++;
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, &report, 108U), 0);
    test_check_topology(5U, 254U);

    TEST_CHECK_EQ(_linkg_discovery_unregister_peer_locked(&g_discovery.peers[0], 109U), 0);
    TEST_CHECK_EQ(linkg_node_deinit(), 0);
}

/**
 * @brief 检查后台回收已撤下的成员不会重复推进拓扑版本。
 */
static void test_closed_session_cleanup(void)
{
    linkg_discovery_report_t report;

    test_topology_setup(&report);
    report.session_id++;
    g_reset_error = -EIO;
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, &report, 101U), -EIO);
    test_check_topology(3U, 0U);

    TEST_CHECK_EQ(_linkg_discovery_unregister_peer_locked(&g_discovery.peers[0], 102U), 0);
    test_check_topology(3U, 0U);
    TEST_CHECK_EQ(_linkg_discovery_handle_peer_report_locked(LINKG_LINK_ACCESS_WIFI, &report, 103U), 0);
    test_check_topology(4U, 2U);
    TEST_CHECK_EQ(_linkg_discovery_unregister_peer_locked(&g_discovery.peers[0], 104U), 0);
    TEST_CHECK_EQ(linkg_node_deinit(), 0);
}

int main(void)
{
    TEST_RUN(test_session_cleanup_retry);
    TEST_RUN(test_session_host_id_update);
    TEST_RUN(test_closed_session_cleanup);
    return linkg_test_finish("discovery_topology");
}
