/**
 * @file linkg_link_manager.c
 * @brief LinkG本地链路管理实现
 * @author Dawn
 * @version 1.3.0
 * @date 2026-09-21
 */

#include "linkg_link_manager.h"

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "linkg_log.h"

#include "link_internal.h"

/****************************** 模块常量 ******************************/

#define LINKG_LINK_MANAGER_MAX_LINKS       2U  // 最大同时注册业务链路数量
#define LINKG_LINK_MANAGER_DRAIN_TIMEOUT_S 10U // 单次引用排空等待上限，单位秒

/****************************** 内部类型 ******************************/

typedef struct
{
    linkg_link_t                    *links[LINKG_LINK_MANAGER_MAX_LINKS]; // 已注册本地业务链路，仅借用对象引用
    linkg_link_receive_batch_func_t  receive;                             // 上层统一接收处理函数
    void                            *receive_user_data;                   // 接收处理私有数据
    uint32_t                         count;                               // 当前已注册业务链路数量
    uint32_t                         next_id;                             // 下一运行实例标识
    bool                             initialized;                         // 模块是否已经初始化
} linkg_link_manager_context_t;

/****************************** 全局上下文 ******************************/

/**
 * @brief Link Manager全局运行上下文。
 *
 * Manager仅借用已注册Link对象，不负责具体Link的创建、启动、停止和销毁。
 * 注册表和外部引用由同一把锁保护；Owner负责停止和最终销毁。
 */
static linkg_link_manager_context_t g_link_manager;
static pthread_mutex_t g_link_manager_lock = PTHREAD_MUTEX_INITIALIZER; // 保护注册表、外部引用和接收回调
static pthread_cond_t  g_link_manager_cond;                             // 引用归零通知，使用单调时钟

/****************************** 内部辅助 ******************************/

/**
 * @brief 根据运行实例标识查找业务链路，调用方必须持有Manager锁。
 */
static linkg_link_t *_linkg_link_manager_find_locked(uint32_t link_id)
{
    uint32_t index;

    if (link_id == LINKG_LINK_ID_INVALID)
    {
        return NULL;
    }

    for (index = 0U; index < LINKG_LINK_MANAGER_MAX_LINKS; index++)
    {
        if (g_link_manager.links[index] != NULL &&
            linkg_link_get_id(g_link_manager.links[index]) == link_id)
        {
            return g_link_manager.links[index];
        }
    }

    return NULL;
}

/**
 * @brief 根据接入类型查找业务链路，调用方必须持有Manager锁。
 */
static linkg_link_t *_linkg_link_manager_find_access_locked(linkg_link_access_t access)
{
    uint32_t index;

    if (access == LINKG_LINK_ACCESS_NONE)
    {
        return NULL;
    }

    for (index = 0U; index < LINKG_LINK_MANAGER_MAX_LINKS; index++)
    {
        if (g_link_manager.links[index] != NULL &&
            linkg_link_get_access(g_link_manager.links[index]) == access)
        {
            return g_link_manager.links[index];
        }
    }

    return NULL;
}

/**
 * @brief 查找业务链路当前注册槽位，调用方必须持有Manager锁。
 */
static int _linkg_link_manager_find_slot_locked(const linkg_link_t *link, uint32_t *slot)
{
    uint32_t index;

    if (link == NULL || slot == NULL)
    {
        return -EINVAL;
    }

    for (index = 0U; index < LINKG_LINK_MANAGER_MAX_LINKS; index++)
    {
        if (g_link_manager.links[index] == link)
        {
            *slot = index;
            return 0;
        }
    }

    return -ENOENT;
}

/**
 * @brief 查找空闲业务链路注册槽位，调用方必须持有Manager锁。
 */
static int _linkg_link_manager_find_free_slot_locked(uint32_t *slot)
{
    uint32_t index;

    if (slot == NULL)
    {
        return -EINVAL;
    }

    for (index = 0U; index < LINKG_LINK_MANAGER_MAX_LINKS; index++)
    {
        if (g_link_manager.links[index] == NULL)
        {
            *slot = index;
            return 0;
        }
    }

    return -ENOSPC;
}

/**
 * @brief 分配当前Manager内唯一的运行实例标识，调用方必须持有Manager锁。
 */
static int _linkg_link_manager_allocate_id_locked(uint32_t *link_id)
{
    uint32_t candidate;
    uint32_t attempt;

    if (link_id == NULL)
    {
        return -EINVAL;
    }

    candidate = g_link_manager.next_id;

    for (attempt = 0U; attempt <= LINKG_LINK_MANAGER_MAX_LINKS; attempt++)
    {
        if (candidate == LINKG_LINK_ID_INVALID)
        {
            candidate = 1U;
        }

        if (_linkg_link_manager_find_locked(candidate) == NULL)
        {
            *link_id = candidate;

            g_link_manager.next_id = candidate + 1U;
            if (g_link_manager.next_id == LINKG_LINK_ID_INVALID)
            {
                g_link_manager.next_id = 1U;
            }

            return 0;
        }

        candidate++;
    }

    return -ENOSPC;
}

/**
 * @brief 判断全部已注册业务链路是否已经停止，调用方必须持有Manager锁。
 */
static bool _linkg_link_manager_all_stopped_locked(void)
{
    uint32_t index;

    for (index = 0U; index < LINKG_LINK_MANAGER_MAX_LINKS; index++)
    {
        if (g_link_manager.links[index] == NULL)
        {
            continue;
        }

        if (linkg_link_get_state(g_link_manager.links[index]) != LINKG_LINK_STATE_STOPPED)
        {
            return false;
        }
    }

    return true;
}

/**
 * @brief 将具体链路接收数据转发给上层统一处理函数。
 *
 * items中的Packet仅在当前回调期间借用，基础引用由Link RX在回调返回后统一释放。
 */
static void _linkg_link_manager_receive(linkg_link_t *link, linkg_link_rx_item_t *items, uint32_t count, void *user_data)
{
    linkg_link_receive_batch_func_t receive;
    void                           *receive_user_data;

    (void)user_data;

    if (link == NULL || items == NULL || count == 0U)
    {
        return;
    }

    // 锁内取得一致的回调快照，锁外执行上层接收逻辑。
    pthread_mutex_lock(&g_link_manager_lock);
    receive           = g_link_manager.receive;
    receive_user_data = g_link_manager.receive_user_data;
    pthread_mutex_unlock(&g_link_manager_lock);

    if (receive == NULL)
    {
        LINKG_LOG_ERROR("link receive handler unavailable, link=%s", linkg_link_get_name(link));
        return;
    }

    receive(link, items, count, receive_user_data);
}

/**
 * @brief 等待外部Link引用归零，调用方持有Manager锁。
 *
 * 等待期间释放Manager锁；Owner不得持有外部使用者退出所依赖的其他锁。
 * 超时保留对象和注册关系，绝不强制回收。
 */
static int _linkg_link_manager_wait_idle_locked(linkg_link_t *link)
{
    struct timespec deadline;
    int             ret;

    if (link->runtime->reference_count == 0U)
    {
        return 0;
    }

    if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0)
    {
        return -errno;
    }

    deadline.tv_sec += LINKG_LINK_MANAGER_DRAIN_TIMEOUT_S;

    while (link->runtime->reference_count != 0U)
    {
        ret = pthread_cond_timedwait(&g_link_manager_cond, &g_link_manager_lock, &deadline);
        if (ret != 0)
        {
            if (ret == ETIMEDOUT && link->runtime->reference_count == 0U)
            {
                return 0;
            }

            LINKG_LOG_ERROR("link reference drain failed, link=%s, id=%u, references=%u, error=%d",
                            link->name, link->id, link->runtime->reference_count, ret);
            return -ret;
        }
    }

    return 0;
}

/**
 * @brief 获取Manager锁保护的一个Link引用。
 *
 * 普通访问仅允许RUNNING；队列清理允许访问尚未注销的Link，
 * 其运行资源由Link io_lock保护。
 */
static int _linkg_link_manager_acquire_locked(linkg_link_t *link, bool cleanup)
{
    if (link == NULL)
    {
        return -ENOENT;
    }

    if (link->runtime->retiring || (!cleanup && !linkg_link_is_running(link)))
    {
        return -ENETDOWN;
    }

    if (link->runtime->reference_count == UINT32_MAX)
    {
        return -EOVERFLOW;
    }

    link->runtime->reference_count++;

    return 0;
}

/****************************** 生命周期 ******************************/

/**
 * @brief 初始化本地业务链路管理模块。
 */
int linkg_link_manager_init(void)
{
    pthread_condattr_t attr;
    int                ret;

    pthread_mutex_lock(&g_link_manager_lock);

    if (g_link_manager.initialized)
    {
        pthread_mutex_unlock(&g_link_manager_lock);
        return -EALREADY;
    }

    ret = pthread_condattr_init(&attr);
    if (ret != 0)
    {
        pthread_mutex_unlock(&g_link_manager_lock);
        return -ret;
    }

    ret = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (ret == 0)
    {
        ret = pthread_cond_init(&g_link_manager_cond, &attr);
    }

    pthread_condattr_destroy(&attr);
    if (ret != 0)
    {
        pthread_mutex_unlock(&g_link_manager_lock);
        return -ret;
    }

    memset(&g_link_manager, 0, sizeof(g_link_manager));

    g_link_manager.next_id     = 1U;
    g_link_manager.initialized = true;

    pthread_mutex_unlock(&g_link_manager_lock);

    LINKG_LOG_INFO("link manager initialized");

    return 0;
}

/**
 * @brief 反初始化本地业务链路管理模块。
 *
 * 调用前所有具体业务Link和统一接收处理函数必须已经注销。
 */
int linkg_link_manager_deinit(void)
{
    int ret;

    pthread_mutex_lock(&g_link_manager_lock);

    if (!g_link_manager.initialized)
    {
        pthread_mutex_unlock(&g_link_manager_lock);
        return 0;
    }

    if (g_link_manager.count != 0U || g_link_manager.receive != NULL)
    {
        pthread_mutex_unlock(&g_link_manager_lock);
        return -EBUSY;
    }

    ret = pthread_cond_destroy(&g_link_manager_cond);
    if (ret != 0)
    {
        pthread_mutex_unlock(&g_link_manager_lock);
        return -ret;
    }

    memset(&g_link_manager, 0, sizeof(g_link_manager));

    pthread_mutex_unlock(&g_link_manager_lock);

    LINKG_LOG_INFO("link manager deinitialized");

    return 0;
}

/****************************** 链路注册 ******************************/

/**
 * @brief 注册已经创建完成的业务链路。
 *
 * Link Manager仅借用Link对象，不获取对象所有权。注册时Link必须处于STOPPED状态，
 * 且基类接收出口尚未绑定。成功后Manager分配运行实例ID并绑定统一接收转发入口。
 */
int linkg_link_manager_register(linkg_link_t *link)
{
    linkg_link_runtime_t *runtime;
    uint32_t              link_id;
    uint32_t              slot;
    int                   ret;

    // 查找槽位、分配ID及发布注册关系必须在同一个临界区完成。
    pthread_mutex_lock(&g_link_manager_lock);

    if (!g_link_manager.initialized)
    {
        ret = -ENODEV;
        goto out;
    }

    if (link == NULL || link->runtime == NULL || link->ops == NULL)
    {
        ret = -EINVAL;
        goto out;
    }

    if (linkg_link_get_access(link) == LINKG_LINK_ACCESS_NONE)
    {
        ret = -EINVAL;
        goto out;
    }

    if (linkg_link_get_state(link) != LINKG_LINK_STATE_STOPPED)
    {
        ret = -EBUSY;
        goto out;
    }

    if (linkg_link_get_id(link) != LINKG_LINK_ID_INVALID)
    {
        ret = -EALREADY;
        goto out;
    }

    ret = _linkg_link_manager_find_slot_locked(link, &slot);
    if (ret == 0)
    {
        ret = -EALREADY;
        goto out;
    }

    if (ret != -ENOENT)
    {
        goto out;
    }

    if (_linkg_link_manager_find_access_locked(linkg_link_get_access(link)) != NULL)
    {
        ret = -EEXIST;
        goto out;
    }

    if (g_link_manager.count >= LINKG_LINK_MANAGER_MAX_LINKS)
    {
        ret = -ENOSPC;
        goto out;
    }

    runtime = link->runtime;

    if (runtime->receive != NULL || runtime->receive_user_data != NULL)
    {
        ret = -EBUSY;
        goto out;
    }

    ret = _linkg_link_manager_find_free_slot_locked(&slot);
    if (ret != 0)
    {
        goto out;
    }

    ret = _linkg_link_manager_allocate_id_locked(&link_id);
    if (ret != 0)
    {
        goto out;
    }

    link->id = link_id;

    runtime->reference_count = 0U;
    runtime->retiring        = false;

    runtime->receive           = _linkg_link_manager_receive;
    runtime->receive_user_data = NULL;

    g_link_manager.links[slot] = link;
    g_link_manager.count++;

    ret = 0;

out:
    pthread_mutex_unlock(&g_link_manager_lock);

    if (ret == 0)
    {
        LINKG_LOG_INFO("link registered, link=%s, id=%u, access=%d",
                       linkg_link_get_name(link),
                       link_id,
                       (int)linkg_link_get_access(link));
    }

    return ret;
}

/**
 * @brief 注销已经停止的业务链路。
 *
 * 先关闭全部引用入口，再排空已有引用。超时保留注册关系及退役标志，允许Owner重试。
 * 调用方负责Path退役，成功注销后由具体链路模块负责销毁对象。
 */
int linkg_link_manager_unregister(linkg_link_t *link)
{
    linkg_link_runtime_t *runtime;
    uint32_t              link_id;
    uint32_t              slot;
    int                   ret;

    pthread_mutex_lock(&g_link_manager_lock);

    if (!g_link_manager.initialized)
    {
        ret = -ENODEV;
        goto out;
    }

    if (link == NULL || link->runtime == NULL)
    {
        ret = -EINVAL;
        goto out;
    }

    if (linkg_link_get_state(link) != LINKG_LINK_STATE_STOPPED)
    {
        ret = -EBUSY;
        goto out;
    }

    ret = _linkg_link_manager_find_slot_locked(link, &slot);
    if (ret != 0)
    {
        goto out;
    }

    runtime = link->runtime;
    runtime->retiring = true;

    ret = _linkg_link_manager_wait_idle_locked(link);
    if (ret != 0)
    {
        goto out;
    }

    link_id = linkg_link_get_id(link);

    g_link_manager.links[slot] = NULL;
    g_link_manager.count--;

    runtime->receive           = NULL;
    runtime->receive_user_data = NULL;

    link->id = LINKG_LINK_ID_INVALID;

    ret = 0;

out:
    pthread_mutex_unlock(&g_link_manager_lock);

    if (ret == 0)
    {
        LINKG_LOG_INFO("link unregistered, link=%s, id=%u",
                       linkg_link_get_name(link),
                       link_id);
    }

    return ret;
}

/****************************** 接收处理 ******************************/

/**
 * @brief 注册业务链路统一接收处理函数。
 *
 * 必须在全部已注册业务Link停止时修改，避免与Link RX线程并发更新回调。
 */
int linkg_link_manager_register_receive_handler(linkg_link_receive_batch_func_t receive, void *user_data)
{
    int ret;

    pthread_mutex_lock(&g_link_manager_lock);

    if (!g_link_manager.initialized)
    {
        ret = -ENODEV;
        goto out;
    }

    if (receive == NULL)
    {
        ret = -EINVAL;
        goto out;
    }

    if (!_linkg_link_manager_all_stopped_locked())
    {
        ret = -EBUSY;
        goto out;
    }

    if (g_link_manager.receive != NULL)
    {
        ret = -EALREADY;
        goto out;
    }

    g_link_manager.receive           = receive;
    g_link_manager.receive_user_data = user_data;

    ret = 0;

out:
    pthread_mutex_unlock(&g_link_manager_lock);

    return ret;
}

/**
 * @brief 注销业务链路统一接收处理函数。
 *
 * 必须在全部已注册业务Link停止后调用。
 */
int linkg_link_manager_unregister_receive_handler(void)
{
    int ret;

    pthread_mutex_lock(&g_link_manager_lock);

    if (!g_link_manager.initialized)
    {
        ret = -ENODEV;
        goto out;
    }

    if (!_linkg_link_manager_all_stopped_locked())
    {
        ret = -EBUSY;
        goto out;
    }

    g_link_manager.receive           = NULL;
    g_link_manager.receive_user_data = NULL;

    ret = 0;

out:
    pthread_mutex_unlock(&g_link_manager_lock);

    return ret;
}

/****************************** 发送清理 ******************************/

/**
 * @brief 清理目标Path所属链路发送队列中引用该Path的待发送Packet。
 *
 * 目标Path必须已经退出ACTIVE状态。调用前缓存其link_id，只查找并清理唯一归属Link；
 * 下层返回后不得再次读取Path字段。Manager为清理操作持有一个独立Link引用。
 */
int linkg_link_manager_purge_tx_path(linkg_path_t *path, uint32_t *purged_count)
{
    linkg_link_t *link;
    uint32_t      link_id;
    int           ret;

    if (path == NULL || purged_count == NULL)
    {
        return -EINVAL;
    }

    *purged_count = 0U;

    pthread_mutex_lock(&g_link_manager_lock);

    if (!g_link_manager.initialized)
    {
        pthread_mutex_unlock(&g_link_manager_lock);
        return -ENODEV;
    }

    if (linkg_path_is_active(path))
    {
        pthread_mutex_unlock(&g_link_manager_lock);
        return -EBUSY;
    }

    link_id = path->link_id;
    if (link_id == LINKG_LINK_ID_INVALID)
    {
        pthread_mutex_unlock(&g_link_manager_lock);
        return -ENODEV;
    }

    link = _linkg_link_manager_find_locked(link_id);

    // 已停止且正在注销的Link已清空运行队列，不再获取清理引用。
    if (link != NULL && link->runtime->retiring)
    {
        pthread_mutex_unlock(&g_link_manager_lock);
        return 0;
    }

    ret = _linkg_link_manager_acquire_locked(link, true);

    pthread_mutex_unlock(&g_link_manager_lock);

    if (ret != 0)
    {
        return ret;
    }

    // 不跨越下层发送队列清理持有Manager锁。
    ret = linkg_link_purge_tx_path(link, path, purged_count);
    linkg_link_manager_release(link);

    return ret;
}

/****************************** 链路查询 ******************************/

/**
 * @brief 查询指定Link是否正在运行，不向调用方暴露对象地址。
 */
int linkg_link_manager_check_running(uint32_t link_id)
{
    linkg_link_t *link;
    int           ret;

    pthread_mutex_lock(&g_link_manager_lock);

    link = g_link_manager.initialized ? _linkg_link_manager_find_locked(link_id) : NULL;
    if (link == NULL)
    {
        ret = -ENOENT;
    }
    else
    {
        ret = !link->runtime->retiring && linkg_link_is_running(link) ? 0 : -ENETDOWN;
    }

    pthread_mutex_unlock(&g_link_manager_lock);

    return ret;
}

/**
 * @brief 获取指定接入类型正在运行的Link ID快照。
 */
uint32_t linkg_link_manager_get_running_id(linkg_link_access_t access)
{
    linkg_link_t *link;
    uint32_t      link_id;

    pthread_mutex_lock(&g_link_manager_lock);

    link = g_link_manager.initialized ? _linkg_link_manager_find_access_locked(access) : NULL;
    link_id = link != NULL && !link->runtime->retiring && linkg_link_is_running(link)
        ? linkg_link_get_id(link) : LINKG_LINK_ID_INVALID;

    pthread_mutex_unlock(&g_link_manager_lock);

    return link_id;
}

/**
 * @brief 获取指定接入类型对应的业务链路实例标识。
 */
uint32_t linkg_link_manager_get_id(linkg_link_access_t access)
{
    linkg_link_t *link;
    uint32_t      link_id;

    pthread_mutex_lock(&g_link_manager_lock);

    link    = g_link_manager.initialized ? _linkg_link_manager_find_access_locked(access) : NULL;
    link_id = link != NULL ? linkg_link_get_id(link) : LINKG_LINK_ID_INVALID;

    pthread_mutex_unlock(&g_link_manager_lock);

    return link_id;
}

/**
 * @brief 获取当前已注册业务链路数量。
 */
uint32_t linkg_link_manager_count(void)
{
    uint32_t count;

    pthread_mutex_lock(&g_link_manager_lock);

    count = g_link_manager.initialized ? g_link_manager.count : 0U;

    pthread_mutex_unlock(&g_link_manager_lock);

    return count;
}

/****************************** 引用管理 ******************************/

/**
 * @brief 获取正在运行的Link引用，成功后必须调用release。
 *
 * 查找、运行状态检查和增加引用均在Manager锁内完成。
 */
int linkg_link_manager_acquire(uint32_t link_id, linkg_link_t **out)
{
    linkg_link_t *link;
    int           ret;

    if (out == NULL)
    {
        return -EINVAL;
    }

    *out = NULL;

    pthread_mutex_lock(&g_link_manager_lock);

    link = g_link_manager.initialized ? _linkg_link_manager_find_locked(link_id) : NULL;
    ret = _linkg_link_manager_acquire_locked(link, false);
    if (ret == 0)
    {
        *out = link;
    }

    pthread_mutex_unlock(&g_link_manager_lock);

    return ret;
}

/**
 * @brief 释放一个Link引用，最后一个引用退出时通知Owner。
 *
 * 调用方必须持有有效引用，返回后不得再访问Link。
 */
void linkg_link_manager_release(linkg_link_t *link)
{
    if (link == NULL)
    {
        return;
    }

    pthread_mutex_lock(&g_link_manager_lock);

    if (link->runtime->reference_count == 0U)
    {
        LINKG_LOG_ERROR("link reference underflow, link=%s", link->name);
        pthread_mutex_unlock(&g_link_manager_lock);
        return;
    }

    link->runtime->reference_count--;
    if (link->runtime->reference_count == 0U)
    {
        pthread_cond_broadcast(&g_link_manager_cond);
    }

    pthread_mutex_unlock(&g_link_manager_lock);
}

/**
 * @brief 禁止已进入注销流程的Link重新启动。
 *
 * Owner串行执行start、stop及unregister；注销超时只能继续回收。
 */
int linkg_link_manager_check_start(linkg_link_t *link)
{
    int ret;

    if (link == NULL || link->runtime == NULL)
    {
        return -EINVAL;
    }

    pthread_mutex_lock(&g_link_manager_lock);
    ret = link->runtime->retiring ? -EBUSY : 0;
    pthread_mutex_unlock(&g_link_manager_lock);

    return ret;
}

/**
 * @brief Owner在STOPPING后等待已有外部访问退出。
 *
 * STOPPING阻止普通引用；队列清理仍可通过独立引用与io_lock安全协调，
 * 最终注销再次关闭清理入口并排空全部引用。
 */
int linkg_link_manager_wait_idle(linkg_link_t *link)
{
    int ret;

    if (link == NULL || link->runtime == NULL)
    {
        return -EINVAL;
    }

    pthread_mutex_lock(&g_link_manager_lock);

    ret = _linkg_link_manager_wait_idle_locked(link);

    pthread_mutex_unlock(&g_link_manager_lock);

    return ret;
}
