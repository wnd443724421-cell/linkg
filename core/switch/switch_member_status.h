/**
 * @file switch_member_status.h
 * @brief LinkG成员展示统计和双向状态回报
 */
#ifndef SWITCH_MEMBER_STATUS_H
#define SWITCH_MEMBER_STATUS_H

#include "linkg_switch_status.h"
#include "switch_wire.h"

#define LINKG_SWITCH_MEMBER_INTERVAL_US 1000000ULL // 展示采样及回报周期
#define LINKG_SWITCH_MEMBER_MAX_AGE_US  3000000ULL // 展示计数与回报最长有效期
#define LINKG_SWITCH_MEMBER_SIGNAL_MS   15000ULL   // 原始5G信号最长有效期

typedef struct
{
    linkg_switch_wire_member_rx_t previous;    // 上次同实例接收累计计数
    uint64_t                      updated_us;  // 上次计数到达本机的时间
    bool                          initialized; // 是否已经建立差分基线
} linkg_switch_member_rx_base_t;

typedef struct
{
    uint32_t                      link_id;       // 最近采样的本机Link实例
    uint32_t                      counter_epoch; // 接收统计实例
    uint64_t                      received;      // 最近本机累计接收数
    uint64_t                      lost;          // 最近本机累计确认丢失数
    uint64_t                      tx_bytes;      // 上次Path发送累计字节
    uint64_t                      rx_bytes;      // 上次Path接收累计字节
    uint64_t                      updated_us;    // 上次本机Path采样时间
    bool                          raw_valid;     // 本机接收统计有效
    bool                          traffic_valid; // 已有Path差分基线
    linkg_switch_member_rx_base_t local_base;    // 本机接收计数的独立差分基线
    linkg_switch_member_rx_base_t remote_base;   // 对端接收计数的独立差分基线
    linkg_switch_member_loss_t    local_loss;    // 本机接收端丢包结果
    linkg_switch_member_loss_t    remote_loss;   // 对端接收端丢包结果
    uint32_t                      remote_age_ms; // 对端计数上报时的样本年龄
    linkg_switch_member_link_t    view;          // 本机已经形成的展示数据
} linkg_switch_member_path_runtime_t;

typedef struct
{
    linkg_switch_member_path_runtime_t paths[2];       // Wi-Fi和Cellular展示缓存
    uint64_t                           remote_us;      // 最近回报接收时间
    uint64_t                           local_session;  // 最近回报对应的本机会话
    uint64_t                           remote_session; // 最近回报对应的对端会话
    uint32_t                           remote_id;      // 最近接收的成员回报序号
    uint32_t                           signal_flags;   // 对端5G信号有效标志
    int32_t                            rsrp_dbm;       // 对端模组RSRP
    uint32_t                           signal_age_ms;  // 信号上报时的原始年龄
    uint32_t                           revision;       // Path变化期间过滤迟到采样
} linkg_switch_member_runtime_t;

int linkg_switch_member_status_process(uint64_t now_us);
int linkg_switch_member_status_receive(uint8_t peer_node_id, uint32_t message_id, const linkg_switch_wire_member_status_t *report);
void linkg_switch_member_status_copy_locked(linkg_switch_member_status_t *out, const linkg_switch_member_runtime_t *runtime, linkg_device_role_t role, uint64_t now_us);

#endif
