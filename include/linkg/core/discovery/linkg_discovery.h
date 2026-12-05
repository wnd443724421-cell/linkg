/**
 * @file linkg_discovery.h
 * @brief LinkG设备发现接口
 */

#ifndef LINKG_DISCOVERY_H
#define LINKG_DISCOVERY_H

#include <stdbool.h>
#include <stdint.h>

#include "linkg_system_resources.h"
#include "linkg_network_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

/****************************** 拓扑快照 ******************************/

typedef struct
{
    uint8_t node_id; // STA节点编号
    uint8_t host_id; // STA Ethernet IPv4主机编号
} linkg_discovery_topology_node_t;

typedef struct
{
    uint64_t                        revision;                             // 当前应用的AP拓扑版本
    uint32_t                        node_count;                           // 当前远端在线STA数量
    linkg_discovery_topology_node_t nodes[LINKG_RESOURCE_NETWORK_STA_MAX]; // 当前远端在线STA
} linkg_discovery_topology_snapshot_t;

/****************************** 生命周期 ******************************/

int linkg_discovery_init(void);
int linkg_discovery_start(void);
int linkg_discovery_stop(void);
int linkg_discovery_deinit(void);

/****************************** 状态查询 ******************************/

typedef struct
{
    uint64_t local_session_id; // 本机当前Discovery会话
    uint64_t peer_session_id;  // 直接Peer当前Discovery会话
} linkg_discovery_session_snapshot_t;

int linkg_discovery_get_session_snapshot(uint8_t peer_node_id, linkg_discovery_session_snapshot_t *snapshot);
int linkg_discovery_get_network_node_count(uint32_t *count);
int linkg_discovery_get_topology_snapshot(linkg_discovery_topology_snapshot_t *snapshot);
int linkg_discovery_node_online(uint8_t node_id, bool *online);
int linkg_discovery_wifi_rx_get_authorized_mac(uint8_t node_id, uint8_t mac[LINKG_NETWORK_MAC_ADDRESS_LENGTH], bool *require_mac);

/****************************** 动态配置 ******************************/

int linkg_discovery_set_cellular_enabled(bool enabled);

/****************************** 网络状态通知 ******************************/

int linkg_discovery_notify_wifi_network_changed(void);
int linkg_discovery_notify_cellular_network_changed(void);

#ifdef __cplusplus
}
#endif

#endif
