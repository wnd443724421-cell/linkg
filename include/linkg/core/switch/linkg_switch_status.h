/**
 * @file linkg_switch_status.h
 * @brief LinkG链路切换运行状态公共接口
 * @author Dawn
 * @version 1.0.0
 * @date 2026-09-19
 */

#ifndef LINKG_SWITCH_STATUS_H
#define LINKG_SWITCH_STATUS_H

#include <stdbool.h>
#include <stdint.h>

#include "linkg_device_config.h"
#include "linkg_switch.h"
#include "linkg_system_resources.h"
#include "linkg_transport_types.h"

#ifdef __cplusplus
extern "C"
{
#endif

/****************************** 业务探测快照 ******************************/

typedef struct
{
    bool     valid;      // 当前Probe结果是否有效
    bool     reachable;  // 最近一次Probe是否可达
    uint32_t rtt_us;     // 最近一次有效往返时延，单位微秒
    uint64_t updated_us; // 最近一次Probe状态更新时间
} linkg_switch_status_probe_t;

/****************************** 成员展示快照 ******************************/

typedef enum
{
    LINKG_SWITCH_MEMBER_LOSS_PENDING = 0, // 等待当前实例的统计基线
    LINKG_SWITCH_MEMBER_LOSS_SAMPLED,     // 当前窗口具有真实样本
    LINKG_SWITCH_MEMBER_LOSS_IDLE,        // 统计正常，当前窗口没有新包
    LINKG_SWITCH_MEMBER_LOSS_STALE,       // 接收统计已经过期
    LINKG_SWITCH_MEMBER_LOSS_UNAVAILABLE  // 当前Path不可用
} linkg_switch_member_loss_state_t;

typedef struct
{
    linkg_switch_member_loss_state_t state;         // 当前窗口状态
    uint32_t                         loss_permille; // 当前接收端确认的千分比丢包
    uint64_t                         updated_us;    // 本机形成窗口的时间
} linkg_switch_member_loss_t;

typedef struct
{
    bool                          enabled;                            // 当前配置允许使用该接入
    bool                          observed;                           // 已完成本机Path状态读取
    bool                          available;                          // 当前Path具有使用条件
    bool                          signal_valid;                       // 接收信号或对端RSRP有效
    int32_t                       signal_dbm;                         // Wi-Fi本机接收信号或5G对端信号
    uint64_t                      signal_age_ms;                      // 形成本快照时的源样本年龄
    bool                          traffic_valid;                      // 当前Path速率差分有效
    uint64_t                      tx_bps;                             // 本机向该Peer发送的比特率
    uint64_t                      rx_bps;                             // 本机从该Peer接收的比特率
    uint64_t                      updated_us;                         // 本机最近采样时间
    linkg_switch_member_loss_t    uplink_loss;                        // STA到AP的接收端真实丢包
    linkg_switch_member_loss_t    downlink_loss;                      // AP到STA的接收端真实丢包
    linkg_switch_status_probe_t   probe[LINKG_TRANSPORT_CLASS_COUNT]; // 三类业务周期探测
} linkg_switch_member_link_t;

typedef struct
{
    uint8_t                    node_id;  // 当前直接Peer节点编号
    linkg_send_plan_t           plan;    // 本机向该Peer发送的最新计划
    linkg_switch_member_link_t links[2]; // Wi-Fi和Cellular展示状态
} linkg_switch_member_status_t;

/****************************** Switch状态 ******************************/

typedef struct
{
    linkg_device_role_t          role;                                    // 当前本机设备角色
    uint8_t                      local_node_id;                           // 本机运行节点编号
    uint32_t                     member_count;                            // 当前直接成员数量
    uint64_t                     collected_us;                            // 本次只读快照形成时间
    linkg_switch_member_status_t members[LINKG_RESOURCE_NETWORK_STA_MAX]; // 当前成员展示快照
} linkg_switch_status_t;

/****************************** 状态查询 ******************************/

/**
 * @brief 获取AP或STA本机Switch只读状态快照，不触发采样或计划修改。
 */
int linkg_switch_get_status(linkg_switch_status_t *status);
void linkg_switch_status_reset_peer(uint8_t peer_node_id);

#ifdef __cplusplus
}
#endif

#endif
