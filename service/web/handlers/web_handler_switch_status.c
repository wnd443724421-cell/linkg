/**
 * @file web_handler_switch_status.c
 * @brief LinkG统一成员链路展示接口
 */

#include "web_internal.h"

#include <errno.h>
#include <stdlib.h>

#include "linkg_link_manager.h"
#include "linkg_switch_status.h"
#include "linkg_time.h"

/****************************** JSON状态编码 ******************************/

static uint64_t _linkg_web_member_age(uint64_t now_us, uint64_t updated_us)
{
    return updated_us != 0U && updated_us <= now_us ? (now_us - updated_us) / 1000ULL : 0U;
}

static const char *_linkg_web_member_access(uint32_t link_id)
{
    if (link_id != LINKG_LINK_ID_INVALID && link_id == linkg_link_manager_get_id(LINKG_LINK_ACCESS_WIFI))
    {
        return "wifi";
    }
    if (link_id != LINKG_LINK_ID_INVALID && link_id == linkg_link_manager_get_id(LINKG_LINK_ACCESS_CELLULAR))
    {
        return "cellular";
    }
    return "none";
}

static const char *_linkg_web_member_loss_state(linkg_switch_member_loss_state_t state)
{
    switch (state)
    {
        case LINKG_SWITCH_MEMBER_LOSS_SAMPLED: return "sampled";
        case LINKG_SWITCH_MEMBER_LOSS_IDLE: return "idle";
        case LINKG_SWITCH_MEMBER_LOSS_STALE: return "stale";
        case LINKG_SWITCH_MEMBER_LOSS_UNAVAILABLE: return "unavailable";
        default: return "pending";
    }
}

static bool _linkg_web_member_number(cJSON *object, const char *key, bool valid, double value)
{
    return valid ? cJSON_AddNumberToObject(object, key, value) != NULL : cJSON_AddNullToObject(object, key) != NULL;
}

/**
 * @brief 窗口无业务显示零；未取得、过期或不可用数据保持未知。
 */
static cJSON *_linkg_web_member_loss(const linkg_switch_member_loss_t *source, uint64_t now_us)
{
    cJSON *object = cJSON_CreateObject();
    bool   valid = source->state == LINKG_SWITCH_MEMBER_LOSS_SAMPLED || source->state == LINKG_SWITCH_MEMBER_LOSS_IDLE;

    if (object == NULL)
    {
        return NULL;
    }
    if (cJSON_AddStringToObject(object, "state", _linkg_web_member_loss_state(source->state)) == NULL || !_linkg_web_member_number(object, "loss_permille", valid, source->loss_permille) || !_linkg_web_member_number(object, "age_ms", source->updated_us != 0U, (double)_linkg_web_member_age(now_us, source->updated_us)))
    {
        cJSON_Delete(object);
        return NULL;
    }
    return object;
}

static cJSON *_linkg_web_member_probes(const linkg_switch_status_probe_t *source, uint64_t now_us)
{
    static const char *const names[] = {"realtime", "video", "data"};
    cJSON                    *object = cJSON_CreateObject();

    if (object == NULL)
    {
        return NULL;
    }
    for (uint32_t index = 0U; index < LINKG_TRANSPORT_CLASS_COUNT; index++)
    {
        cJSON *probe = cJSON_AddObjectToObject(object, names[index]);
        const char *state = source[index].valid ? (source[index].reachable ? "reachable" : "unreachable") : "pending";

        if (probe == NULL || cJSON_AddStringToObject(probe, "state", state) == NULL || !_linkg_web_member_number(probe, "rtt_us", source[index].valid && source[index].reachable, source[index].rtt_us) || !_linkg_web_member_number(probe, "age_ms", source[index].updated_us != 0U, (double)_linkg_web_member_age(now_us, source[index].updated_us)))
        {
            cJSON_Delete(object);
            return NULL;
        }
    }
    return object;
}

static bool _linkg_web_member_attach(cJSON *parent, const char *key, cJSON *child)
{
    if (child == NULL)
    {
        return false;
    }
    if (!cJSON_AddItemToObject(parent, key, child))
    {
        cJSON_Delete(child);
        return false;
    }
    return true;
}

/**
 * @brief 两种角色使用同一双链路结构，5G只输出对端模组信号。
 */
static cJSON *_linkg_web_member_link(const linkg_switch_member_link_t *source, bool cellular, uint64_t now_us)
{
    cJSON      *object = cJSON_CreateObject();
    cJSON      *signal;
    cJSON      *traffic;
    cJSON      *loss;
    const char *state = !source->observed ? "pending" : !source->enabled ? "disabled" : source->available ? "available" : "unavailable";

    if (object == NULL || cJSON_AddStringToObject(object, "state", state) == NULL)
    {
        goto error;
    }
    signal = cJSON_AddObjectToObject(object, "signal");
    traffic = cJSON_AddObjectToObject(object, "traffic");
    loss = cJSON_AddObjectToObject(object, "loss");
    if (signal == NULL || traffic == NULL || loss == NULL)
    {
        goto error;
    }
    if (cJSON_AddBoolToObject(signal, "valid", source->signal_valid) == NULL || cJSON_AddStringToObject(signal, "source", cellular ? "peer_modem" : "local_rx") == NULL || !_linkg_web_member_number(signal, "dbm", source->signal_valid, source->signal_dbm) || !_linkg_web_member_number(signal, "age_ms", source->signal_valid, (double)source->signal_age_ms))
    {
        goto error;
    }
    if (cJSON_AddBoolToObject(traffic, "valid", source->traffic_valid) == NULL || !_linkg_web_member_number(traffic, "tx_bps", source->traffic_valid, (double)source->tx_bps) || !_linkg_web_member_number(traffic, "rx_bps", source->traffic_valid, (double)source->rx_bps) || !_linkg_web_member_number(traffic, "age_ms", source->updated_us != 0U, (double)_linkg_web_member_age(now_us, source->updated_us)))
    {
        goto error;
    }
    if (!_linkg_web_member_attach(loss, "uplink", _linkg_web_member_loss(&source->uplink_loss, now_us)) || !_linkg_web_member_attach(loss, "downlink", _linkg_web_member_loss(&source->downlink_loss, now_us)) || !_linkg_web_member_attach(object, "probes", _linkg_web_member_probes(source->probe, now_us)))
    {
        goto error;
    }
    return object;

error:
    cJSON_Delete(object);
    return NULL;
}

static cJSON *_linkg_web_member_plan(const linkg_send_plan_t *source)
{
    static const char *const names[] = {"realtime", "video", "data"};
    cJSON                    *object = cJSON_CreateObject();
    cJSON                    *services;

    if (object == NULL || cJSON_AddBoolToObject(object, "valid", true) == NULL)
    {
        goto error;
    }
    services = cJSON_AddObjectToObject(object, "services");
    if (services == NULL)
    {
        goto error;
    }
    for (uint32_t index = 0U; index < LINKG_TRANSPORT_CLASS_COUNT; index++)
    {
        const linkg_class_send_plan_t *plan = &source->classes[index];
        cJSON                        *item = cJSON_AddObjectToObject(services, names[index]);
        const char                   *mode = plan->mode == LINKG_SEND_MODE_REDUNDANT ? "redundant" : plan->mode == LINKG_SEND_MODE_SINGLE ? "single" : "none";

        if (item == NULL || cJSON_AddStringToObject(item, "mode", mode) == NULL || cJSON_AddStringToObject(item, "primary", _linkg_web_member_access(plan->primary_link_id)) == NULL || cJSON_AddStringToObject(item, "secondary", _linkg_web_member_access(plan->secondary_link_id)) == NULL)
        {
            goto error;
        }
    }
    return object;

error:
    cJSON_Delete(object);
    return NULL;
}

/****************************** 请求处理 ******************************/

/**
 * @brief 一次返回全部直接成员，只序列化缓存，不触发采样或AT查询。
 */
int _linkg_web_handler_switch_status_get(const cJSON *param, char **response)
{
    linkg_switch_status_t *status;
    cJSON                *data = NULL;
    cJSON                *members;
    int                                      ret;

    (void)param;
    if (response == NULL)
    {
        return -EINVAL;
    }
    *response = NULL;
    status = calloc(1U, sizeof(*status));
    if (status == NULL)
    {
        return -ENOMEM;
    }
    ret = linkg_switch_get_status(status);
    if (ret != 0)
    {
        free(status);
        return _linkg_web_response_error(LINKG_WEB_CMD_SWITCH_STATUS_GET, "获取成员链路状态失败", response);
    }
    data = cJSON_CreateObject();
    if (data == NULL || cJSON_AddNumberToObject(data, "schema_version", 2) == NULL || cJSON_AddStringToObject(data, "role", status->role == LINKG_DEVICE_ROLE_AP ? "ap" : "sta") == NULL || cJSON_AddNumberToObject(data, "local_node_id", status->local_node_id) == NULL || cJSON_AddNumberToObject(data, "member_count", status->member_count) == NULL)
    {
        goto error;
    }
    members = cJSON_AddArrayToObject(data, "members");
    if (members == NULL)
    {
        goto error;
    }
    for (uint32_t node_id = LINKG_RESOURCE_NODE_ID_MAX; node_id >= LINKG_RESOURCE_NODE_ID_MIN; node_id--)
    {
        for (uint32_t index = 0U; index < status->member_count; index++)
        {
            const linkg_switch_member_status_t *source = &status->members[index];
            cJSON                             *member;

            if (source->node_id != node_id)
            {
                continue;
            }
            member = cJSON_CreateObject();
            if (member == NULL)
            {
                goto error;
            }
            if (cJSON_AddNumberToObject(member, "node_id", source->node_id) == NULL || cJSON_AddStringToObject(member, "role", status->role == LINKG_DEVICE_ROLE_AP ? "sta" : "ap") == NULL || !_linkg_web_member_attach(member, "plan", _linkg_web_member_plan(&source->plan)) || !_linkg_web_member_attach(member, "wifi", _linkg_web_member_link(&source->links[0], false, status->collected_us)) || !_linkg_web_member_attach(member, "cellular", _linkg_web_member_link(&source->links[1], true, status->collected_us)))
            {
                cJSON_Delete(member);
                goto error;
            }
            if (!cJSON_AddItemToArray(members, member))
            {
                cJSON_Delete(member);
                goto error;
            }
        }
    }
    free(status);
    return _linkg_web_response_success(LINKG_WEB_CMD_SWITCH_STATUS_GET, data, NULL, response);

error:
    free(status);
    cJSON_Delete(data);
    return -ENOMEM;
}
