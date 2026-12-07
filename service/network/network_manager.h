/**
 * @file network_manager.h
 * @brief LinkG网络服务管理线程接口
 */

#ifndef NETWORK_MANAGER_H
#define NETWORK_MANAGER_H

#include "linkg_wifi_config.h"

/****************************** 生命周期 ******************************/

int _linkg_network_manager_init(void);
int _linkg_network_manager_start(void);
int _linkg_network_manager_stop(void);
int _linkg_network_manager_deinit(void);

/****************************** 独立重启 ******************************/

int _linkg_network_manager_request_wifi_restart(void);
int _linkg_network_manager_request_wifi_mode_restart(linkg_wifi_work_mode_t mode);
int _linkg_network_manager_request_cellular_restart(void);

/****************************** WiFi工作模式通知 ******************************/

int _linkg_network_manager_request_sta_wifi_mode(uint8_t peer_node_id, uint32_t peer_generation, uint32_t message_id, linkg_wifi_work_mode_t mode);


#endif
