/**
 * @file web_address.h
 * @brief LinkG Web节点地址内部查询接口
 */

#ifndef LINKG_WEB_ADDRESS_H
#define LINKG_WEB_ADDRESS_H

#include "linkg_network_config.h"
#include "linkg_node.h"

/****************************** 状态查询 ******************************/

int _linkg_web_get_online_peer(uint8_t node_id, linkg_node_peer_snapshot_t *peer);
int _linkg_web_get_peer_virtual_address(const linkg_network_config_t *network, uint8_t node_id, struct in_addr *address);

#endif
