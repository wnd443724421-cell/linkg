/**
 * @file switch_status.c
 * @brief LinkG链路切换运行状态快照实现
 * @author Dawn
 * @version 1.1.0
 * @date 2026-09-19
 */

#include "linkg_switch_status.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include "linkg_time.h"

#include "switch_internal.h"

/****************************** 状态查询 ******************************/

/**
 * @brief 复制成员展示缓存；不采样、不消耗差分基线，也不修改发送计划。
 */
int linkg_switch_get_status(linkg_switch_status_t *status)
{
    uint64_t now_us;
    uint32_t index;

    if (status == NULL)
    {
        return -EINVAL;
    }

    memset(status, 0, sizeof(*status));
    pthread_mutex_lock(&g_switch.lock);

    if (!g_switch.initialized)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return -ENODEV;
    }

    if (g_switch.role != LINKG_DEVICE_ROLE_AP && g_switch.role != LINKG_DEVICE_ROLE_STA)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return -EINVAL;
    }

    now_us = linkg_time_monotonic_us();
    status->role          = g_switch.role;
    status->local_node_id = g_switch.local_node_id;
    status->collected_us  = now_us;

    for (index = 0U; index < LINKG_SWITCH_PEER_MAX; index++)
    {
        const linkg_switch_peer_runtime_t *peer = &g_switch.peers[index];
        linkg_switch_member_status_t      *member;

        if (!peer->used)
        {
            continue;
        }

        member = &status->members[status->member_count++];
        linkg_switch_member_status_copy_locked(member, &peer->member, g_switch.role, now_us);
        member->node_id = peer->peer_node_id;
        member->plan    = peer->plan;
    }

    pthread_mutex_unlock(&g_switch.lock);
    return 0;
}
