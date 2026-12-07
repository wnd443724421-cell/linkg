/**
 * @file web_handler_wifi.c
 * @brief LinkG Web Wi-Fi配置与状态处理实现
 * @author Dawn
 * @version 1.0.0
 * @date 2026-09-25
 */

#include "web_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <net/if_arp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "linkg_config.h"
#include "linkg_json.h"
#include "linkg_network.h"
#include "linkg_link_manager.h"
#include "linkg_system_resources.h"
#include "linkg_time.h"
#include "linkg_wifi.h"
#include "linkg_wifi_config.h"
#include "linkg_wifi_ops.h"

/****************************** 模块常量 ******************************/

#define LINKG_WEB_WIFI_STATUS_MAX_AGE_MS 2400U // 允许三个Wi-Fi状态采集周期

/****************************** 配置辅助 ******************************/

/**
 * @brief 将设备角色转换为Web协议字符串。
 */
static const char *_linkg_web_wifi_role_string(linkg_device_role_t role)
{
    if (role == LINKG_DEVICE_ROLE_AP)
    {
        return "ap";
    }
    if (role == LINKG_DEVICE_ROLE_STA)
    {
        return "sta";
    }
    return NULL;
}

/**
 * @brief 将JSON模块错误转换为Web Handler错误。
 */
static int _linkg_web_wifi_json_error(int error)
{
    if (error == LINKG_JSON_ERR_MEMORY)
    {
        return -ENOMEM;
    }
    return -EINVAL;
}

/**
 * @brief 判断Web管理的Wi-Fi配置是否完全相同。
 */
static bool _linkg_web_wifi_config_equal(const linkg_config_t *left, const linkg_config_t *right)
{
    const linkg_wifi_config_t *left_wifi;
    const linkg_wifi_config_t *right_wifi;
    if (left == NULL || right == NULL)
    {
        return false;
    }
    if (left->paths.wifi.enabled != right->paths.wifi.enabled)
    {
        return false;
    }
    left_wifi  = &left->links.wifi;
    right_wifi = &right->links.wifi;
    return left_wifi->enabled == right_wifi->enabled &&
           strcmp(left_wifi->ap.ssid, right_wifi->ap.ssid) == 0 &&
           strcmp(left_wifi->ap.password, right_wifi->ap.password) == 0 &&
           left_wifi->ap.channel == right_wifi->ap.channel &&
           left_wifi->ap.security == right_wifi->ap.security &&
           strcmp(left_wifi->sta.ssid, right_wifi->sta.ssid) == 0 &&
           strcmp(left_wifi->sta.password, right_wifi->sta.password) == 0 &&
           left_wifi->sta.security == right_wifi->sta.security &&
           left_wifi->wideband.work_mode == right_wifi->wideband.work_mode &&
           left_wifi->wideband.narrow_params.mode == right_wifi->wideband.narrow_params.mode &&
           left_wifi->wideband.narrow_params.bandwidth == right_wifi->wideband.narrow_params.bandwidth &&
           left_wifi->wideband.narrow_params.manual_rate == right_wifi->wideband.narrow_params.manual_rate &&
           left_wifi->wideband.wide_params.ap_bandwidth == right_wifi->wideband.wide_params.ap_bandwidth &&
           left_wifi->wideband.wide_params.protocol_mode == right_wifi->wideband.wide_params.protocol_mode;
}

/**
 * @brief 判断本次修改是否仅涉及窄带速率模式和速率。
 */
static bool _linkg_web_wifi_narrow_only_changed(const linkg_config_t *old_config, const linkg_config_t *new_config)
{
    linkg_config_t temp;
    if (old_config == NULL || new_config == NULL)
    {
        return false;
    }
    if (old_config->links.wifi.wideband.work_mode != LINKG_WIFI_WORK_MODE_NARROW ||
        new_config->links.wifi.wideband.work_mode != LINKG_WIFI_WORK_MODE_NARROW)
    {
        return false;
    }
    temp = *old_config;
    temp.links.wifi.wideband.narrow_params.mode        = new_config->links.wifi.wideband.narrow_params.mode;
    temp.links.wifi.wideband.narrow_params.manual_rate = new_config->links.wifi.wideband.narrow_params.manual_rate;
    return _linkg_web_wifi_config_equal(&temp, new_config);
}

/**
 * @brief 在Wi-Fi配置提交失败后恢复旧配置。
 *
 * Network配置可能已先行更新，必须在恢复持久配置和全局配置前回退。
 * 所有恢复步骤均继续执行，并返回首个恢复错误。
 */
static int _linkg_web_wifi_restore_config(const linkg_config_t *config, bool restore_network, bool dynamic_only)
{
    int first_error;
    int ret;
    if (config == NULL)
    {
        return -EINVAL;
    }
    first_error = 0;
    if (restore_network)
    {
        if (dynamic_only)
        {
            ret = linkg_network_set_wifi_narrow_config(config->links.wifi.wideband.narrow_params.mode,
                                                       config->links.wifi.wideband.narrow_params.manual_rate);
        }
        else
        {
            ret = linkg_network_set_wifi_config(&config->links.wifi);
        }
        if (ret != 0)
        {
            first_error = ret;
        }
    }
    ret = linkg_config_save(config);
    if (ret != 0 && first_error == 0)
    {
        first_error = ret;
    }
    ret = linkg_config_replace(config);
    if (ret != 0 && first_error == 0)
    {
        first_error = ret;
    }
    return first_error;
}

/****************************** 配置请求处理 ******************************/

/**
 * @brief 处理Wi-Fi配置查询。
 */
int _linkg_web_handler_wifi_config_get(const cJSON *param, char **response)
{
    linkg_config_t      config;
    linkg_device_role_t running_role;
    const char         *role;
    cJSON              *data;
    int                 ret;
    (void)param;
    if (response == NULL)
    {
        return -EINVAL;
    }
    *response = NULL;
    ret = linkg_config_create_snapshot(&config);
    if (ret != 0)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_GET, "获取全局配置失败", response);
    }
    ret = linkg_network_get_running_role(&running_role);
    if (ret != 0)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_GET, "获取运行角色失败", response);
    }
    role = _linkg_web_wifi_role_string(running_role);
    if (role == NULL)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_GET, "设备角色无效", response);
    }
    data = cJSON_CreateObject();
    if (data == NULL)
    {
        return -ENOMEM;
    }
    ret = linkg_json_add_string(data, "role", role);
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    ret = linkg_json_add_bool(data, "path_enabled", config.paths.wifi.enabled);
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    ret = linkg_json_add_bool(data, "extended_channels",
                              linkg_wifi_channel_valid(LINKG_WIFI_WORK_MODE_NARROW, 36U));
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    ret = linkg_wifi_config_to_json(data, "wifi", &config.links.wifi);
    if (ret != 0)
    {
        cJSON_Delete(data);
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_GET, "构造WiFi配置失败", response);
    }
    return _linkg_web_response_success(LINKG_WEB_CMD_WIFI_CONFIG_GET, data, NULL, response);
error:
    cJSON_Delete(data);
    return _linkg_web_wifi_json_error(ret);
}

/**
 * @brief 处理Wi-Fi配置更新。
 */
int _linkg_web_handler_wifi_config_set(const cJSON *param, char **response)
{
    linkg_config_t      old_config;
    linkg_config_t      new_config;
    linkg_device_role_t running_role;
    const cJSON        *wifi;
    const char         *error_message;
    cJSON              *data;
    bool                dynamic_only;
    bool                restore_network;
    int                 restore_ret;
    int                 ret;
    if (param == NULL || response == NULL)
    {
        return -EINVAL;
    }
    *response = NULL;
    ret = linkg_config_create_snapshot(&old_config);
    if (ret != 0)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_SET, "获取当前配置失败", response);
    }
    new_config = old_config;
    ret = linkg_json_get_bool(param, "path_enabled", &new_config.paths.wifi.enabled);
    if (ret != LINKG_JSON_OK)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_SET, "WiFi路径配置无效", response);
    }
    ret = linkg_json_get_object(param, "wifi", &wifi);
    if (ret != LINKG_JSON_OK)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_SET, "WiFi配置无效", response);
    }
    ret = linkg_network_get_running_role(&running_role);
    if (ret != 0)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_SET, "获取运行角色失败", response);
    }
    // 解析当前运行角色的无线参数，不覆盖已经保存的设备角色。
    ret = linkg_wifi_config_parse(running_role, wifi, &new_config.links.wifi);
    if (ret != 0)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_SET, "WiFi配置校验失败", response);
    }
    // 非当前角色的配置未提交时，保留已保存值而不是使用解析默认值。
    if (running_role == LINKG_DEVICE_ROLE_AP && cJSON_GetObjectItemCaseSensitive(wifi, "sta") == NULL)
    {
        new_config.links.wifi.sta = old_config.links.wifi.sta;
    }
    else if (running_role == LINKG_DEVICE_ROLE_STA && cJSON_GetObjectItemCaseSensitive(wifi, "ap") == NULL)
    {
        new_config.links.wifi.ap = old_config.links.wifi.ap;
    }
    ret = linkg_wifi_config_validate(&new_config.links.wifi);
    if (ret != 0)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_SET, "WiFi配置校验失败", response);
    }
    if (!new_config.links.wifi.enabled)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_SET, "WiFi模块必须保持启用", response);
    }
    if (_linkg_web_wifi_config_equal(&old_config, &new_config))
    {
        data = cJSON_CreateObject();
        if (data == NULL)
        {
            return -ENOMEM;
        }
        ret = linkg_json_add_string(data, "apply", "none");
        if (ret != LINKG_JSON_OK)
        {
            cJSON_Delete(data);
            return _linkg_web_wifi_json_error(ret);
        }
        return _linkg_web_response_success(LINKG_WEB_CMD_WIFI_CONFIG_SET, data, NULL, response);
    }
    dynamic_only    = _linkg_web_wifi_narrow_only_changed(&old_config, &new_config);
    restore_network = false;
    error_message   = NULL;
    ret = linkg_config_save(&new_config);
    if (ret != 0)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_SET, "保存WiFi配置失败", response);
    }
    ret = linkg_config_replace(&new_config);
    if (ret != 0)
    {
        error_message = "更新全局配置失败";
        goto rollback;
    }
    if (dynamic_only)
    {
        restore_network = true;
        ret = linkg_network_set_wifi_narrow_config(new_config.links.wifi.wideband.narrow_params.mode, new_config.links.wifi.wideband.narrow_params.manual_rate);
        if (ret != 0)
        {
            // 恢复或维护拒绝本次运行态更新时，只恢复配置文件及全局快照。
            if (ret == -EBUSY)
            {
                restore_network = false;
                error_message = "WiFi正在恢复或维护，请稍后重试";
            }
            else
            {
                error_message = "动态更新WiFi配置失败";
            }
            goto rollback;
        }
    }
    else
    {
        ret = linkg_network_set_wifi_config(&new_config.links.wifi);
        if (ret != 0)
        {
            error_message = "更新Network WiFi配置失败";
            goto rollback;
        }

        restore_network = true;

        // AP宽窄带工作模式变化时，通知组网成员后再重启Wi-Fi。
        if (running_role == LINKG_DEVICE_ROLE_AP &&
            old_config.links.wifi.wideband.work_mode != new_config.links.wifi.wideband.work_mode)
        {
            ret = linkg_network_restart_wifi_with_mode_change(new_config.links.wifi.wideband.work_mode);
        }
        else
        {
            ret = linkg_network_restart_wifi();
        }

        if (ret != 0)
        {
            error_message = "请求WiFi重启失败";
            goto rollback;
        }
    }
    data = cJSON_CreateObject();
    if (data == NULL)
    {
        return -ENOMEM;
    }
    ret = linkg_json_add_string(data, "apply", dynamic_only ? "dynamic" : "restart");
    if (ret != LINKG_JSON_OK)
    {
        cJSON_Delete(data);
        return _linkg_web_wifi_json_error(ret);
    }
    return _linkg_web_response_success(LINKG_WEB_CMD_WIFI_CONFIG_SET, data, NULL, response);
rollback:
    restore_ret = _linkg_web_wifi_restore_config(&old_config, restore_network, dynamic_only);
    if (restore_ret != 0)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_SET,
                                         "WiFi配置更新失败，恢复原配置也失败", response);
    }
    return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_CONFIG_SET, error_message, response);
}

/****************************** 状态协议转换 ******************************/

/**
 * @brief 将无线接口状态转换为Web协议字符串。
 */
static const char *_linkg_web_wifi_interface_state_string(linkg_wifi_interface_state_t state)
{
    if (state == LINKG_WIFI_INTERFACE_STATE_DOWN)
    {
        return "down";
    }
    if (state == LINKG_WIFI_INTERFACE_STATE_READY)
    {
        return "ready";
    }
    if (state == LINKG_WIFI_INTERFACE_STATE_CONNECTED)
    {
        return "connected";
    }
    return "unknown";
}

/**
 * @brief 将无线工作模式转换为Web协议字符串。
 */
static const char *_linkg_web_wifi_work_mode_string(linkg_wifi_work_mode_t mode)
{
    if (mode == LINKG_WIFI_WORK_MODE_NARROW)
    {
        return "narrow";
    }
    if (mode == LINKG_WIFI_WORK_MODE_WIDE)
    {
        return "wide";
    }
    return "unknown";
}

/**
 * @brief 将宽带协议模式转换为Web协议字符串。
 */
static const char *_linkg_web_wifi_protocol_string(linkg_wifi_protocol_t protocol)
{
    switch (protocol)
    {
        case LINKG_WIFI_PROTOCOL_N:
            return "n";

        case LINKG_WIFI_PROTOCOL_AC:
            return "ac";

        case LINKG_WIFI_PROTOCOL_AX:
            return "ax";

        default:
            return "unknown";
    }
}

/**
 * @brief 将窄带速率模式转换为Web协议字符串。
 */
static const char *_linkg_web_wifi_narrow_mode_string(linkg_wifi_narrow_mode_t mode)
{
    if (mode == LINKG_WIFI_NARROW_MODE_FIXED)
    {
        return "fixed";
    }
    if (mode == LINKG_WIFI_NARROW_MODE_ADAPTIVE)
    {
        return "adaptive";
    }
    return "unknown";
}

/****************************** 状态通用辅助 ******************************/

/**
 * @brief 判断采集数据是否仍在允许的显示时间内。
 */
static bool _linkg_web_wifi_status_is_fresh(uint64_t updated_ms, uint64_t now_ms)
{
    return updated_ms != 0U &&
           updated_ms <= now_ms &&
           now_ms - updated_ms <= LINKG_WEB_WIFI_STATUS_MAX_AGE_MS;
}

/**
 * @brief 向JSON对象写入无符号64位整数。
 */
static int _linkg_web_wifi_status_add_uint64(cJSON *object, const char *key, uint64_t value)
{
    if (object == NULL || key == NULL)
    {
        return LINKG_JSON_ERR_PARAM;
    }
    if (cJSON_AddNumberToObject(object, key, (double)value) == NULL)
    {
        return LINKG_JSON_ERR_MEMORY;
    }
    return LINKG_JSON_OK;
}

/**
 * @brief 将MAC地址写入JSON对象。
 */
static int _linkg_web_wifi_status_add_mac(cJSON *object, const char *key, const uint8_t mac[LINKG_WIFI_MAC_LENGTH])
{
    char text[18];
    (void)snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X",
                   mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return linkg_json_add_string(object, key, text);
}

/****************************** Probe状态辅助 ******************************/

/****************************** 状态JSON构造 ******************************/

/**
 * @brief 构造本机无线参数JSON。
 */
static int _linkg_web_wifi_status_build_radio(const linkg_wifi_radio_status_t *radio, cJSON **out)
{
    cJSON *object;
    cJSON *mode_params;
    int    ret;
    if (radio == NULL || out == NULL)
    {
        return -EINVAL;
    }
    *out = NULL;
    object = cJSON_CreateObject();
    if (object == NULL)
    {
        return -ENOMEM;
    }
    ret = linkg_json_add_string(object, "work_mode", _linkg_web_wifi_work_mode_string(radio->work_mode));
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    ret = linkg_json_add_uint32(object, "frequency_mhz", radio->frequency_mhz);
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    ret = linkg_json_add_uint16(object, "channel", radio->channel);
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    ret = linkg_json_add_bool(object, "noise_valid", radio->noise_valid);
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    if (radio->noise_valid)
    {
        ret = linkg_json_add_int(object, "noise_dbm", radio->noise_dbm);
        if (ret != LINKG_JSON_OK)
        {
            goto error;
        }
    }
    mode_params = cJSON_CreateObject();
    if (mode_params == NULL)
    {
        ret = LINKG_JSON_ERR_MEMORY;
        goto error;
    }
    if (radio->work_mode == LINKG_WIFI_WORK_MODE_NARROW)
    {
        ret = linkg_json_add_string(mode_params, "mode", _linkg_web_wifi_narrow_mode_string(radio->params.narrow.mode));
        if (ret == LINKG_JSON_OK)
        {
            ret = linkg_json_add_uint16(mode_params, "configured_rate_level", radio->params.narrow.configured_rate_level);
        }
        if (ret == LINKG_JSON_OK)
        {
            ret = linkg_json_add_bool(mode_params, "current_rate_valid", radio->params.narrow.current_rate_valid);
        }
        if (ret == LINKG_JSON_OK && radio->params.narrow.current_rate_valid)
        {
            ret = linkg_json_add_uint16(mode_params, "current_rate_level", radio->params.narrow.current_rate_level);
        }
        if (ret == LINKG_JSON_OK)
        {
            ret = linkg_json_add_object(object, "narrow", mode_params);
        }
    }
    else if (radio->work_mode == LINKG_WIFI_WORK_MODE_WIDE)
    {
        ret = linkg_json_add_uint16(mode_params, "bandwidth_mhz", (uint16_t)radio->params.wide.bandwidth);
        if (ret == LINKG_JSON_OK)
        {
            ret = linkg_json_add_string(mode_params, "protocol_mode", _linkg_web_wifi_protocol_string(radio->params.wide.protocol_mode));
        }
        if (ret == LINKG_JSON_OK)
        {
            ret = linkg_json_add_object(object, "wide", mode_params);
        }
    }
    else
    {
        ret = LINKG_JSON_ERR_PARAM;
    }
    if (ret != LINKG_JSON_OK)
    {
        cJSON_Delete(mode_params);
        goto error;
    }
    *out = object;
    return 0;
error:
    cJSON_Delete(object);
    return _linkg_web_wifi_json_error(ret);
}

/**
 * @brief 构造本机Wi-Fi运行状态JSON。
 */
static int _linkg_web_wifi_status_build_local(const linkg_wifi_local_status_t *local, cJSON **out)
{
    cJSON *object;
    cJSON *radio;
    int    ret;
    if (local == NULL || out == NULL)
    {
        return -EINVAL;
    }
    *out = NULL;
    object = cJSON_CreateObject();
    if (object == NULL)
    {
        return -ENOMEM;
    }
    ret = linkg_json_add_string(object, "interface_state", _linkg_web_wifi_interface_state_string(local->interface_state));
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    ret = _linkg_web_wifi_status_add_mac(object, "mac", local->mac);
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    ret = _linkg_web_wifi_status_add_uint64(object, "updated_ms", local->updated_ms);
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    ret = linkg_json_add_bool(object, "chip_temperature_valid", local->chip_temperature_valid);
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    if (local->chip_temperature_valid)
    {
        ret = linkg_json_add_int(object, "chip_temperature_c", local->chip_temperature_c);
        if (ret != LINKG_JSON_OK)
        {
            goto error;
        }
    }
    radio = NULL;
    ret = _linkg_web_wifi_status_build_radio(&local->radio, &radio);
    if (ret != 0)
    {
        cJSON_Delete(object);
        return ret;
    }
    ret = linkg_json_add_object(object, "radio", radio);
    if (ret != LINKG_JSON_OK)
    {
        cJSON_Delete(radio);
        goto error;
    }
    *out = object;
    return 0;
error:
    cJSON_Delete(object);
    return _linkg_web_wifi_json_error(ret);
}

/****************************** 状态请求处理 ******************************/

/**
 * @brief 处理Wi-Fi运行状态查询。
 *
 * Wi-Fi链路关闭时仅返回链路启用标志，不读取无线模块状态。
 */
int _linkg_web_handler_wifi_status_get(const cJSON *param, char **response)
{
    linkg_wifi_status_snapshot_t snapshot;
    linkg_config_t               config;
    linkg_device_role_t          running_role;
    const char                  *role;
    cJSON                       *data;
    cJSON                       *local;
    cJSON                       *association;
    uint8_t                      connected_count;
    uint8_t                      index;
    uint64_t                     now_ms;
    bool                         available;
    int                          ret;
    (void)param;
    if (response == NULL)
    {
        return -EINVAL;
    }
    *response = NULL;
    ret = linkg_config_create_snapshot(&config);
    if (ret != 0)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_STATUS_GET, "获取全局配置失败", response);
    }
    data = cJSON_CreateObject();
    if (data == NULL)
    {
        return -ENOMEM;
    }
    ret = linkg_json_add_bool(data, "path_enabled", config.paths.wifi.enabled);
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    if (!config.paths.wifi.enabled)
    {
        return _linkg_web_response_success(LINKG_WEB_CMD_WIFI_STATUS_GET, data, NULL, response);
    }
    ret = linkg_network_get_running_role(&running_role);
    if (ret != 0)
    {
        cJSON_Delete(data);
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_STATUS_GET, "获取运行角色失败", response);
    }
    role = _linkg_web_wifi_role_string(running_role);
    if (role == NULL)
    {
        cJSON_Delete(data);
        return _linkg_web_response_error(LINKG_WEB_CMD_WIFI_STATUS_GET, "设备角色无效", response);
    }
    ret = linkg_json_add_string(data, "role", role);
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    ret = linkg_wifi_get_status(&snapshot);
    now_ms = linkg_time_elapsed_ms();
    available = ret == 0 && snapshot.local.role == running_role &&
                _linkg_web_wifi_status_is_fresh(snapshot.local.updated_ms, now_ms);
    ret = linkg_json_add_bool(data, "available", available);
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    if (!available)
    {
        return _linkg_web_response_success(LINKG_WEB_CMD_WIFI_STATUS_GET, data, NULL, response);
    }
    ret = linkg_json_add_bool(data, "partial", snapshot.partial);
    if (ret != LINKG_JSON_OK)
    {
        goto error;
    }
    local = NULL;
    ret = _linkg_web_wifi_status_build_local(&snapshot.local, &local);
    if (ret != 0)
    {
        cJSON_Delete(data);
        return ret;
    }
    ret = linkg_json_add_object(data, "local", local);
    if (ret != LINKG_JSON_OK)
    {
        cJSON_Delete(local);
        goto error;
    }
    connected_count = 0U;
    if (snapshot.local.role == LINKG_DEVICE_ROLE_AP)
    {
        for (index = 0U; index < snapshot.role.ap.peer_count && index < LINKG_WIFI_AP_PEER_MAX; index++)
        {
            if (snapshot.role.ap.peers[index].valid && snapshot.role.ap.peers[index].state == LINKG_WIFI_PEER_STATE_CONNECTED)
            {
                connected_count++;
            }
        }
    }
    else if (snapshot.local.role == LINKG_DEVICE_ROLE_STA)
    {
        connected_count = snapshot.role.sta.peer.valid && snapshot.role.sta.peer.state == LINKG_WIFI_PEER_STATE_CONNECTED ? 1U : 0U;
    }
    association = cJSON_CreateObject();
    if (association == NULL)
    {
        cJSON_Delete(data);
        return -ENOMEM;
    }
    ret = linkg_json_add_uint16(association, "peer_count", connected_count);
    if (ret == LINKG_JSON_OK)
    {
        ret = linkg_json_add_bool(association, "connected", connected_count > 0U);
    }
    if (ret == LINKG_JSON_OK)
    {
        ret = linkg_json_add_bool(association, "truncated", snapshot.local.role == LINKG_DEVICE_ROLE_AP && snapshot.role.ap.peers_truncated);
    }
    if (ret == LINKG_JSON_OK)
    {
        ret = linkg_json_add_object(data, "association", association);
    }
    if (ret != LINKG_JSON_OK)
    {
        cJSON_Delete(association);
        goto error;
    }
    return _linkg_web_response_success(LINKG_WEB_CMD_WIFI_STATUS_GET, data, NULL, response);
error:
    cJSON_Delete(data);
    return _linkg_web_wifi_json_error(ret);
}
