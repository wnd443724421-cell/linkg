/**
 * @file linkg_cellular_config.h
 * @brief LinkG蜂窝链路配置定义及处理接口
 * @author Dawn
 * @version 1.1.0
 * @date 2026-08-24
 */

#ifndef LINKG_CELLULAR_CONFIG_H
#define LINKG_CELLULAR_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/****************************** 配置常量 ******************************/

#define LINKG_CELLULAR_APN_MAX              100U   // APN最大长度
#define LINKG_CELLULAR_PIN_MIN                4U   // SIM PIN最小长度
#define LINKG_CELLULAR_PIN_MAX                8U   // SIM PIN最大长度
#define LINKG_CELLULAR_CUSTOM_APN_COUNT_MAX   8U   // 每家运营商最多支持8个自定义APN

/****************************** 类型定义 ******************************/

typedef enum
{
    LINKG_CELLULAR_NETWORK_MODE_UNKNOWN = 0, // 未知网络模式
    LINKG_CELLULAR_NETWORK_MODE_AUTO,        // 4G/5G自动选择
    LINKG_CELLULAR_NETWORK_MODE_4G,          // 仅4G LTE
    LINKG_CELLULAR_NETWORK_MODE_5G           // 仅5G NR SA
} linkg_cellular_network_mode_t;

typedef enum
{
    LINKG_CELLULAR_OPERATOR_MOBILE = 0, // 中国移动
    LINKG_CELLULAR_OPERATOR_UNICOM,     // 中国联通
    LINKG_CELLULAR_OPERATOR_TELECOM,    // 中国电信
    LINKG_CELLULAR_OPERATOR_BROADNET,   // 中国广电
    LINKG_CELLULAR_OPERATOR_COUNT       // 运营商数量
} linkg_cellular_operator_t;

typedef struct
{
    char    apns[LINKG_CELLULAR_CUSTOM_APN_COUNT_MAX][LINKG_CELLULAR_APN_MAX + 1U]; // 用户自定义APN列表
    uint8_t apn_count;                                                              // 当前APN数量
} linkg_cellular_custom_apn_list_t;

typedef struct
{
    bool                             enabled;                          // 是否初始化蜂窝接入模块
    linkg_cellular_network_mode_t    network_mode;                     // 蜂窝网络工作模式
    char                             apn[LINKG_CELLULAR_APN_MAX + 1U]; // 用户指定APN，空字符串表示自动选择
    linkg_cellular_custom_apn_list_t custom_apns[LINKG_CELLULAR_OPERATOR_COUNT]; // 各运营商自定义APN
    char                             pin[LINKG_CELLULAR_PIN_MAX + 1U]; // SIM PIN，空字符串表示未配置
} linkg_cellular_config_t;

/****************************** 配置处理 ******************************/

void linkg_cellular_config_set_default(linkg_cellular_config_t *out);
int  linkg_cellular_config_parse(const cJSON *node, linkg_cellular_config_t *out);
int  linkg_cellular_config_validate(const linkg_cellular_config_t *config);
int  linkg_cellular_config_to_json(cJSON *parent, const char *key, const linkg_cellular_config_t *config);

#ifdef __cplusplus
}
#endif

#endif
