/**
 * @file linkg_path.c
 * @brief LinkG对端链路路径实现
 * @author Dawn
 * @version 1.2.0
 * @date 2026-08-25
 */

#include "linkg_path.h"

#include <errno.h>
#include <string.h>

/****************************** 模块常量 ******************************/

#define LINKG_PATH_LINK_ID_INVALID 0U // 无效链路ID

/****************************** 内部辅助 ******************************/

/**
 * @brief 在同一临界区减少引用并取得唯一回收通知权。
 *
 * @note 回调在生命周期锁外执行，返回后不再访问Path；Node可能已经回收或复用槽位。
 */
static void _linkg_path_release_reference(linkg_path_t *path)
{
    linkg_path_released_func_t released = NULL;
    void                     *user_data = NULL;
    uint32_t                  references;

    if (path == NULL || !path->initialized)
    {
        return;
    }

    pthread_mutex_lock(&path->lifecycle_lock);
    references = atomic_load(&path->reference_count);
    if (references != 0U)
    {
        atomic_store(&path->reference_count, references - 1U);
        if (references == 1U && atomic_load(&path->state) == LINKG_PATH_STATE_RETIRED)
        {
            atomic_store(&path->state, LINKG_PATH_STATE_RELEASED);
            released = path->released;
            user_data = path->released_user_data;
        }
    }
    pthread_mutex_unlock(&path->lifecycle_lock);

    if (released != NULL)
    {
        released(path, user_data);
    }
}

/**
 * @brief 在路径统计锁保护下清空累计统计。
 */
static int _linkg_path_reset_stats(linkg_path_t *path)
{
    int ret;

    if (path == NULL || !path->initialized)
    {
        return -EINVAL;
    }

    ret = pthread_mutex_lock(&path->stats_lock);
    if (ret != 0)
    {
        return -ret;
    }

    linkg_path_stats_reset(&path->stats);

    ret = pthread_mutex_unlock(&path->stats_lock);
    if (ret != 0)
    {
        return -ret;
    }

    return 0;
}

/****************************** 生命周期 ******************************/

/**
 * @brief 初始化路径对象。
 *
 * @note Path对象首次初始化前必须清零，成功后由Node统一管理其生命周期。
 */
int linkg_path_init(linkg_path_t *path)
{
    int ret;

    if (path == NULL)
    {
        return -EINVAL;
    }

    if (path->initialized)
    {
        return -EALREADY;
    }

    memset(path, 0, sizeof(*path));

    ret = pthread_mutex_init(&path->lifecycle_lock, NULL);
    if (ret != 0)
    {
        memset(path, 0, sizeof(*path));
        return -ret;
    }

    ret = pthread_mutex_init(&path->stats_lock, NULL);
    if (ret != 0)
    {
        pthread_mutex_destroy(&path->lifecycle_lock);
        memset(path, 0, sizeof(*path));
        return -ret;
    }

    atomic_init(&path->reference_count, 0U);
    atomic_init(&path->state, LINKG_PATH_STATE_EMPTY);

    path->initialized = true;

    return 0;
}

/**
 * @brief 反初始化路径对象。
 *
 * @note 只有EMPTY且不存在异步引用的Path才能反初始化，调用后对象恢复为全零状态。
 */
int linkg_path_deinit(linkg_path_t *path)
{
    int ret;

    if (path == NULL)
    {
        return -EINVAL;
    }
    if (!path->initialized)
    {
        return 0;
    }

    // Owner保证没有并发访问；锁内检查当前实例是否已经完成回收。
    pthread_mutex_lock(&path->lifecycle_lock);
    if (atomic_load(&path->state) != LINKG_PATH_STATE_EMPTY || atomic_load(&path->reference_count) != 0U)
    {
        pthread_mutex_unlock(&path->lifecycle_lock);
        return -EBUSY;
    }
    pthread_mutex_unlock(&path->lifecycle_lock);

    ret = pthread_mutex_destroy(&path->stats_lock);
    if (ret != 0)
    {
        return -ret;
    }
    ret = pthread_mutex_destroy(&path->lifecycle_lock);
    if (ret != 0)
    {
        return -ret;
    }
    memset(path, 0, sizeof(*path));
    return 0;
}

/**
 * @brief 激活路径并配置承载链路和下一跳端点。
 *
 * @note 调用方必须由Node保证Path生命周期和endpoint更新已经串行化。
 */
int linkg_path_activate(linkg_path_t *path, uint32_t link_id, const linkg_path_endpoint_t *next_hop, linkg_path_released_func_t released, void *user_data)
{
    int ret;

    if (path == NULL || !path->initialized || next_hop == NULL || link_id == LINKG_PATH_LINK_ID_INVALID)
    {
        return -EINVAL;
    }

    pthread_mutex_lock(&path->lifecycle_lock);
    if (atomic_load(&path->state) != LINKG_PATH_STATE_EMPTY || atomic_load(&path->reference_count) != 0U)
    {
        pthread_mutex_unlock(&path->lifecycle_lock);
        return -EBUSY;
    }

    ret = _linkg_path_reset_stats(path);
    if (ret == 0)
    {
        path->link_id = link_id;
        path->next_hop = *next_hop;
        path->released = released;
        path->released_user_data = user_data;
        atomic_store(&path->state, LINKG_PATH_STATE_ACTIVE);
    }
    pthread_mutex_unlock(&path->lifecycle_lock);
    return ret;
}

/**
 * @brief 批量获取路径异步发送引用。
 *
 * @note 状态检查与引用递增由内部生命周期锁共同保护；调用方仍需持有有效使用权。
 */
int linkg_path_acquire_batch(linkg_path_t *path, uint32_t count)
{
    uint32_t references;
    int      ret = 0;

    if (path == NULL || !path->initialized || count == 0U)
    {
        return -EINVAL;
    }

    pthread_mutex_lock(&path->lifecycle_lock);
    references = atomic_load(&path->reference_count);
    if (atomic_load(&path->state) != LINKG_PATH_STATE_ACTIVE)
    {
        ret = -ENODEV;
    }
    else if (count > UINT32_MAX - references)
    {
        ret = -EOVERFLOW;
    }
    else
    {
        atomic_store(&path->reference_count, references + count);
    }
    pthread_mutex_unlock(&path->lifecycle_lock);
    return ret;
}

/**
 * @brief 获取一个路径异步发送引用。
 */
int linkg_path_acquire(linkg_path_t *path)
{
    return linkg_path_acquire_batch(path, 1U);
}

/**
 * @brief 退役路径并停止接收新的异步引用。
 *
 * @note released返回当前调用方是否同步完成RETIRED到RELEASED转换；
 *       false表示仍存在异步引用，或者最后一个release线程已经接管异步释放通知。
 */
int linkg_path_retire(linkg_path_t *path, bool *released)
{
    linkg_path_state_t state;
    int                ret = 0;

    if (path == NULL || !path->initialized || released == NULL)
    {
        return -EINVAL;
    }

    *released = false;
    pthread_mutex_lock(&path->lifecycle_lock);
    state = atomic_load(&path->state);
    if (state == LINKG_PATH_STATE_ACTIVE)
    {
        atomic_store(&path->state, LINKG_PATH_STATE_RETIRED);
        if (atomic_load(&path->reference_count) == 0U)
        {
            atomic_store(&path->state, LINKG_PATH_STATE_RELEASED);
            *released = true;
        }
    }
    else if (state != LINKG_PATH_STATE_RETIRED && state != LINKG_PATH_STATE_RELEASED)
    {
        ret = -ENODEV;
    }
    pthread_mutex_unlock(&path->lifecycle_lock);
    return ret;
}

/**
 * @brief 释放一个路径异步发送引用。
 *
 * @note 每次调用消费调用方持有的一个Path引用，释放后调用方不得继续使用该引用。
 */
void linkg_path_release(linkg_path_t *path)
{
    _linkg_path_release_reference(path);
}

/**
 * @brief 将已经释放的路径恢复为空闲状态。
 *
 * @note 仅取得同步回收权的Owner或异步回收回调可调用；不能凭状态快照抢占回收。
 */
int linkg_path_reset(linkg_path_t *path)
{
    linkg_path_state_t state;
    int                ret;

    if (path == NULL || !path->initialized)
    {
        return -EINVAL;
    }

    pthread_mutex_lock(&path->lifecycle_lock);
    state = atomic_load(&path->state);
    if (state == LINKG_PATH_STATE_EMPTY)
    {
        pthread_mutex_unlock(&path->lifecycle_lock);
        return 0;
    }
    if (state != LINKG_PATH_STATE_RELEASED || atomic_load(&path->reference_count) != 0U)
    {
        pthread_mutex_unlock(&path->lifecycle_lock);
        return -EBUSY;
    }

    ret = _linkg_path_reset_stats(path);
    if (ret == 0)
    {
        path->link_id = LINKG_PATH_LINK_ID_INVALID;
        memset(&path->next_hop, 0, sizeof(path->next_hop));
        path->released = NULL;
        path->released_user_data = NULL;
        atomic_store(&path->state, LINKG_PATH_STATE_EMPTY);
    }
    pthread_mutex_unlock(&path->lifecycle_lock);
    return ret;
}

/**
 * @brief 更新活动路径的下一跳端点。
 *
 * @note 调用方必须由Node保证Path生命周期和endpoint更新已经串行化。
 */
int linkg_path_update_endpoint(linkg_path_t *path, const linkg_path_endpoint_t *next_hop)
{
    int ret = 0;

    if (path == NULL || !path->initialized || next_hop == NULL)
    {
        return -EINVAL;
    }

    pthread_mutex_lock(&path->lifecycle_lock);
    if (atomic_load(&path->state) != LINKG_PATH_STATE_ACTIVE)
    {
        ret = -ENODEV;
    }
    else
    {
        path->next_hop = *next_hop;
    }
    pthread_mutex_unlock(&path->lifecycle_lock);
    return ret;
}

/****************************** 统计操作 ******************************/

/**
 * @brief 记录路径底层发送成功。
 *
 * @note 调用方必须持有有效Path引用，统计锁由Path内部管理。
 */
void linkg_path_record_tx_success(linkg_path_t *path, uint64_t bytes, uint64_t packets)
{
    if (path == NULL || !path->initialized)
    {
        return;
    }

    pthread_mutex_lock(&path->stats_lock);
    linkg_path_stats_record_tx_success(&path->stats, bytes, packets);
    pthread_mutex_unlock(&path->stats_lock);
}

/**
 * @brief 记录路径底层最终发送失败。
 *
 * @note failed只记录真正进入底层发送流程后最终失败的数据，不包含本地主动丢弃和超时失效。
 */
void linkg_path_record_tx_failed(linkg_path_t *path, uint64_t bytes, uint64_t packets)
{
    if (path == NULL || !path->initialized)
    {
        return;
    }

    pthread_mutex_lock(&path->stats_lock);
    linkg_path_stats_record_tx_failed(&path->stats, bytes, packets);
    pthread_mutex_unlock(&path->stats_lock);
}

/**
 * @brief 记录路径本地主动丢弃。
 *
 * @note dropped与failed、expired互斥，不重复累计到其它失败原因字段。
 */
void linkg_path_record_tx_dropped(linkg_path_t *path, uint64_t bytes, uint64_t packets)
{
    if (path == NULL || !path->initialized)
    {
        return;
    }

    pthread_mutex_lock(&path->stats_lock);
    linkg_path_stats_record_tx_dropped(&path->stats, bytes, packets);
    pthread_mutex_unlock(&path->stats_lock);
}

/**
 * @brief 记录路径本地等待超时失效。
 *
 * @note expired与failed、dropped互斥，不重复累计到其它失败原因字段。
 */
void linkg_path_record_tx_expired(linkg_path_t *path, uint64_t bytes, uint64_t packets)
{
    if (path == NULL || !path->initialized)
    {
        return;
    }

    pthread_mutex_lock(&path->stats_lock);
    linkg_path_stats_record_tx_expired(&path->stats, bytes, packets);
    pthread_mutex_unlock(&path->stats_lock);
}

/**
 * @brief 记录本地TX队列溢出丢弃，队列溢出属于tx_dropped子集。
 */
void linkg_path_record_tx_queue_overflow(linkg_path_t *path, uint64_t bytes, uint64_t packets)
{
    if (path == NULL || !path->initialized)
    {
        return;
    }

    pthread_mutex_lock(&path->stats_lock);
    linkg_path_stats_record_tx_queue_overflow(&path->stats, bytes, packets);
    pthread_mutex_unlock(&path->stats_lock);
}

/**
 * @brief 记录从该路径实际接收成功的数据。
 *
 * @note rx是本机累计事实统计，不表示端到端丢包率。
 */
void linkg_path_record_rx(linkg_path_t *path, uint64_t bytes, uint64_t packets)
{
    if (path == NULL || !path->initialized)
    {
        return;
    }

    pthread_mutex_lock(&path->stats_lock);
    linkg_path_stats_record_rx(&path->stats, bytes, packets);
    pthread_mutex_unlock(&path->stats_lock);
}

/**
 * @brief 获取路径累计统计一致快照。
 */
int linkg_path_get_stats(linkg_path_t *path, linkg_path_stats_t *stats)
{
    int ret;

    if (path == NULL || stats == NULL)
    {
        return -EINVAL;
    }

    if (!path->initialized)
    {
        return -ENODEV;
    }

    ret = pthread_mutex_lock(&path->stats_lock);
    if (ret != 0)
    {
        return -ret;
    }

    *stats = path->stats;

    ret = pthread_mutex_unlock(&path->stats_lock);
    if (ret != 0)
    {
        return -ret;
    }

    return 0;
}

/**
 * @brief 记录指定业务成功提交Socket的数据，同时维护全局统计。
 */
void linkg_path_record_tx_success_class(linkg_path_t *path, uint32_t class_index, uint64_t bytes, uint64_t packets)
{
    if (path == NULL || !path->initialized || class_index >= LINKG_PATH_STATS_CLASS_COUNT)
    {
        return;
    }

    pthread_mutex_lock(&path->stats_lock);
    linkg_path_stats_record_tx_success_class(&path->stats, class_index, bytes, packets);
    pthread_mutex_unlock(&path->stats_lock);
}

/**
 * @brief 记录指定业务TX队列溢出，同时维护全局丢弃和OVF统计。
 */
void linkg_path_record_tx_queue_overflow_class(linkg_path_t *path, uint32_t class_index, uint64_t bytes, uint64_t packets)
{
    if (path == NULL || !path->initialized || class_index >= LINKG_PATH_STATS_CLASS_COUNT)
    {
        return;
    }

    pthread_mutex_lock(&path->stats_lock);
    linkg_path_stats_record_tx_queue_overflow_class(&path->stats, class_index, bytes, packets);
    pthread_mutex_unlock(&path->stats_lock);
}

/****************************** 状态查询 ******************************/

/**
 * @brief 获取路径当前生命周期状态。
 */
linkg_path_state_t linkg_path_get_state(const linkg_path_t *path)
{
    if (path == NULL || !path->initialized)
    {
        return LINKG_PATH_STATE_EMPTY;
    }

    return atomic_load(&path->state);
}

/**
 * @brief 获取路径当前异步引用数量。
 */
uint32_t linkg_path_get_reference_count(const linkg_path_t *path)
{
    if (path == NULL || !path->initialized)
    {
        return 0U;
    }

    return atomic_load(&path->reference_count);
}

/**
 * @brief 判断路径当前是否处于活动状态。
 */
bool linkg_path_is_active(const linkg_path_t *path)
{
    return linkg_path_get_state(path) == LINKG_PATH_STATE_ACTIVE;
}
