/**
 * @file linkg_network.h
 * @brief LinkG网络服务接口
 */

#ifndef LINKG_NETWORK_H
#define LINKG_NETWORK_H

#include <stdint.h>

#include "linkg_cellular_config.h"
#include "linkg_device_config.h"
#include "linkg_network_config.h"
#include "linkg_packet_pool.h"
#include "linkg_wifi_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/****************************** 类型定义 ******************************/

typedef enum
{
    LINKG_NETWORK_STATE_UNINITIALIZED = 0, // 网络模块未初始化
    LINKG_NETWORK_STATE_STOPPED,           // 网络模块已停止
    LINKG_NETWORK_STATE_STARTING,          // 网络模块正在启动
    LINKG_NETWORK_STATE_RUNNING,           // 网络模块正在运行
    LINKG_NETWORK_STATE_STOPPING,          // 网络模块正在停止
    LINKG_NETWORK_STATE_FAILED             // 网络模块运行失败
} linkg_network_state_t;

/****************************** 整体生命周期 ******************************/

int linkg_network_init(linkg_packet_pool_t *packet_pool);
int linkg_network_start(void);
int linkg_network_stop(void);
int linkg_network_deinit(void);

/****************************** WiFi配置 ******************************/

int linkg_network_set_wifi_config(const linkg_wifi_config_t *config);
int linkg_network_set_wifi_narrow_config(linkg_wifi_narrow_mode_t mode, uint16_t rate);

/****************************** WiFi生命周期 ******************************/

int linkg_network_restart_wifi(void);
int linkg_network_restart_wifi_with_mode_change(linkg_wifi_work_mode_t mode);

/****************************** WiFi工作模式通知 ******************************/

int linkg_network_handle_wifi_mode_change(uint8_t peer_node_id, uint32_t peer_generation, uint32_t message_id, linkg_wifi_work_mode_t mode);

/****************************** Cellular配置 ******************************/

int linkg_network_set_cellular_config(const linkg_cellular_config_t *config);

/****************************** Cellular生命周期 ******************************/

int linkg_network_restart_cellular(void);

/****************************** 状态查询 ******************************/

linkg_network_state_t linkg_network_get_state(void);
int                   linkg_network_get_running_config(linkg_network_config_t *out);
int                   linkg_network_get_running_role(linkg_device_role_t *out);

#ifdef __cplusplus
}
#endif

#endif
