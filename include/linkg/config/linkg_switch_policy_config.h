/**
 * @file linkg_switch_policy_config.h
 * @brief LinkG链路切换策略配置定义及处理接口
 */

#ifndef LINKG_SWITCH_POLICY_CONFIG_H
#define LINKG_SWITCH_POLICY_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/****************************** 配置参数 ******************************/

#define LINKG_REALTIME_PROTECTION_DEFAULT_ENABLED false // 默认关闭实时业务主动保护
#define LINKG_REALTIME_PROTECTION_DEFAULT_RTT_MS  50U   // 默认RTT保护阈值
#define LINKG_REALTIME_PROTECTION_MIN_RTT_MS      10U   // 最小RTT保护阈值
#define LINKG_REALTIME_PROTECTION_MAX_RTT_MS      200U  // 最大RTT保护阈值

/****************************** 类型定义 ******************************/

typedef struct
{
    bool     enabled;          // 实时业务主动保护开关
    uint32_t rtt_threshold_ms; // 实时业务RTT保护阈值
} linkg_realtime_protection_config_t;

typedef struct
{
    linkg_realtime_protection_config_t realtime_protection; // 实时业务保护配置
} linkg_switch_policy_config_t;

/****************************** 配置处理 ******************************/

void linkg_switch_policy_config_set_default(linkg_switch_policy_config_t *out);
int  linkg_switch_policy_config_parse(const cJSON *node, linkg_switch_policy_config_t *out);
int  linkg_switch_policy_config_validate(const linkg_switch_policy_config_t *config);
int  linkg_switch_policy_config_to_json(cJSON *parent, const char *key, const linkg_switch_policy_config_t *config);

#ifdef __cplusplus
}
#endif

#endif
