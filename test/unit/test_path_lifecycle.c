/**
 * @file test_path_lifecycle.c
 * @brief Path最后引用、退役及Node回收交接的确定性并发测试
 */

#include "test_assert.h"

#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#include "linkg_link_manager.h"
#include "linkg_node.h"
#include "linkg_path.h"

/****************************** 可控线程交错 ******************************/

static pthread_mutex_t                g_pause_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t                 g_pause_cond = PTHREAD_COND_INITIALIZER;
static _Atomic(pthread_mutex_t *)      g_pause_mutex;
static atomic_bool                    g_pause_armed;
static atomic_bool                    g_pause_before_lock;
static uint32_t                       g_phase;
static bool                           g_purge_resume;
static linkg_path_state_t             g_purge_state;
static uint32_t                       g_purge_references;
static atomic_uint                    g_callbacks;

int __real_pthread_mutex_lock(pthread_mutex_t *mutex);
int __real_pthread_mutex_unlock(pthread_mutex_t *mutex);

static void pause_current_thread(void)
{
    __real_pthread_mutex_lock(&g_pause_lock);
    g_phase = 1U;
    pthread_cond_broadcast(&g_pause_cond);
    while (g_phase < 2U)
    {
        pthread_cond_wait(&g_pause_cond, &g_pause_lock);
    }
    __real_pthread_mutex_unlock(&g_pause_lock);
}

/**
 * @brief 在获取目标生命周期锁之前暂停一次，验证退役先完成时拒绝新引用。
 */
int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex)
{
    if (atomic_load(&g_pause_before_lock) && mutex == atomic_load(&g_pause_mutex) && atomic_exchange(&g_pause_armed, false))
    {
        pause_current_thread();
    }
    return __real_pthread_mutex_lock(mutex);
}

/**
 * @brief 在目标生命周期锁释放后暂停一次，不改变锁内任何生产逻辑。
 */
int __wrap_pthread_mutex_unlock(pthread_mutex_t *mutex)
{
    int ret = __real_pthread_mutex_unlock(mutex);

    if (ret == 0 && !atomic_load(&g_pause_before_lock) && mutex == atomic_load(&g_pause_mutex) && atomic_exchange(&g_pause_armed, false))
    {
        pause_current_thread();
    }
    return ret;
}

/**
 * @brief 空队列清理时让旧release线程先执行完，再释放Node临时清理引用。
 */
int linkg_link_manager_purge_tx_path(linkg_path_t *path, uint32_t *purged_count)
{
    *purged_count = 0U;
    if (g_purge_resume)
    {
        pthread_mutex_lock(&g_pause_lock);
        g_phase = 2U;
        pthread_cond_broadcast(&g_pause_cond);
        while (g_phase < 3U)
        {
            pthread_cond_wait(&g_pause_cond, &g_pause_lock);
        }
        pthread_mutex_unlock(&g_pause_lock);
        g_purge_state = linkg_path_get_state(path);
        g_purge_references = linkg_path_get_reference_count(path);
    }
    return 0;
}

static void *release_worker(void *data)
{
    linkg_path_release(data);
    pthread_mutex_lock(&g_pause_lock);
    g_phase = 3U;
    pthread_cond_broadcast(&g_pause_cond);
    pthread_mutex_unlock(&g_pause_lock);
    return NULL;
}

static void wait_paused(void)
{
    pthread_mutex_lock(&g_pause_lock);
    while (g_phase < 1U)
    {
        pthread_cond_wait(&g_pause_cond, &g_pause_lock);
    }
    pthread_mutex_unlock(&g_pause_lock);
}

static void resume_release(void)
{
    pthread_mutex_lock(&g_pause_lock);
    g_phase = 2U;
    pthread_cond_broadcast(&g_pause_cond);
    pthread_mutex_unlock(&g_pause_lock);
}

static void arm_pause(linkg_path_t *path)
{
    g_phase = 0U;
    atomic_store(&g_pause_before_lock, false);
    atomic_store(&g_pause_mutex, &path->lifecycle_lock);
    atomic_store(&g_pause_armed, true);
}

static linkg_path_endpoint_t test_endpoint(void)
{
    linkg_path_endpoint_t endpoint = {0};
    struct sockaddr_in  *address = (struct sockaddr_in *)&endpoint.address;

    address->sin_family = AF_INET;
    address->sin_port = htons(1234U);
    (void)inet_pton(AF_INET, "192.0.2.2", &address->sin_addr);
    endpoint.length = sizeof(*address);
    return endpoint;
}

/****************************** Node正常调用链回归 ******************************/

/**
 * @brief 旧release在ACTIVE归零后暂停；退役取得新清理引用，不得提前RELEASED。
 */
static void test_last_active_release_then_peer_retire(void)
{
    linkg_node_info_t local = {.node_id = 1U, .host_id = 1U, .role = LINKG_DEVICE_ROLE_AP};
    linkg_node_info_t peer = {.node_id = 2U, .host_id = 100U, .role = LINKG_DEVICE_ROLE_STA};
    linkg_path_endpoint_t endpoint = test_endpoint();
    linkg_path_endpoint_t next_hop;
    linkg_path_t *path = NULL;
    pthread_t worker;

    TEST_CHECK_EQ(linkg_node_init(&local), 0);
    TEST_CHECK_EQ(linkg_node_register_peer(&peer), 0);
    TEST_CHECK_EQ(linkg_node_register_path(2U, 7U, &endpoint), 0);
    TEST_CHECK_EQ(linkg_node_acquire_path(2U, 7U, &path, &next_hop), 0);
    arm_pause(path);
    g_purge_resume = true;
    TEST_CHECK_EQ(pthread_create(&worker, NULL, release_worker, path), 0);
    wait_paused();
    TEST_CHECK_EQ(linkg_node_unregister_peer(2U), 0);
    TEST_CHECK_EQ(pthread_join(worker, NULL), 0);
    g_purge_resume = false;
    atomic_store(&g_pause_mutex, NULL);

    TEST_CHECK_EQ(g_purge_state, LINKG_PATH_STATE_RETIRED);
    TEST_CHECK_EQ(g_purge_references, 1U);
    TEST_CHECK_EQ(linkg_path_get_state(path), LINKG_PATH_STATE_EMPTY);
    TEST_CHECK_EQ(linkg_path_get_reference_count(path), 0U);
    TEST_CHECK_EQ(linkg_node_register_peer(&peer), 0);
    TEST_CHECK_EQ(linkg_node_unregister_peer(2U), 0);
    TEST_CHECK_EQ(linkg_node_deinit(), 0);
}

/**
 * @brief 最后一个回调尚未进入Node时，注册和重复注销都不能抢占reset。
 */
static void test_node_waits_for_release_callback(void)
{
    linkg_node_info_t local = {.node_id = 1U, .host_id = 1U, .role = LINKG_DEVICE_ROLE_AP};
    linkg_node_info_t peer = {.node_id = 2U, .host_id = 100U, .role = LINKG_DEVICE_ROLE_STA};
    linkg_path_endpoint_t endpoint = test_endpoint();
    linkg_path_endpoint_t next_hop;
    linkg_path_t *path = NULL;
    pthread_t worker;
    int register_result;
    int unregister_result;
    linkg_path_state_t pending_state;

    TEST_CHECK_EQ(linkg_node_init(&local), 0);
    TEST_CHECK_EQ(linkg_node_register_peer(&peer), 0);
    TEST_CHECK_EQ(linkg_node_register_path(2U, 7U, &endpoint), 0);
    TEST_CHECK_EQ(linkg_node_acquire_path(2U, 7U, &path, &next_hop), 0);
    TEST_CHECK_EQ(linkg_node_unregister_path(2U, 7U), 0);
    TEST_CHECK_EQ(linkg_path_get_state(path), LINKG_PATH_STATE_RETIRED);
    arm_pause(path);
    TEST_CHECK_EQ(pthread_create(&worker, NULL, release_worker, path), 0);
    wait_paused();
    register_result = linkg_node_register_path(2U, 7U, &endpoint);
    unregister_result = linkg_node_unregister_path(2U, 7U);
    pending_state = linkg_path_get_state(path);
    resume_release();
    TEST_CHECK_EQ(pthread_join(worker, NULL), 0);
    atomic_store(&g_pause_mutex, NULL);

    TEST_CHECK_EQ(register_result, -EBUSY);
    TEST_CHECK_EQ(unregister_result, 0);
    TEST_CHECK_EQ(pending_state, LINKG_PATH_STATE_RELEASED);
    TEST_CHECK_EQ(linkg_path_get_state(path), LINKG_PATH_STATE_EMPTY);
    TEST_CHECK_EQ(linkg_node_register_path(2U, 7U, &endpoint), 0);
    TEST_CHECK_EQ(linkg_node_unregister_peer(2U), 0);
    TEST_CHECK_EQ(linkg_node_deinit(), 0);
}

/****************************** 引用及同步回收 ******************************/

static void counted_release(linkg_path_t *path, void *data)
{
    (void)path;
    (void)data;
    atomic_fetch_add(&g_callbacks, 1U);
}

static void test_many_releases_notify_once(void)
{
    linkg_path_t path = {0};
    linkg_path_endpoint_t endpoint = test_endpoint();
    pthread_t workers[8];
    bool released;

    atomic_store(&g_callbacks, 0U);
    TEST_CHECK_EQ(linkg_path_init(&path), 0);
    TEST_CHECK_EQ(linkg_path_activate(&path, 7U, &endpoint, counted_release, NULL), 0);
    TEST_CHECK_EQ(linkg_path_acquire_batch(&path, 8U), 0);
    TEST_CHECK_EQ(linkg_path_retire(&path, &released), 0);
    TEST_CHECK(!released);
    TEST_CHECK_EQ(linkg_path_acquire(&path), -ENODEV);
    TEST_CHECK_EQ(linkg_path_reset(&path), -EBUSY);
    for (uint32_t index = 0U; index < 8U; index++)
    {
        TEST_CHECK_EQ(pthread_create(&workers[index], NULL, release_worker, &path), 0);
    }
    for (uint32_t index = 0U; index < 8U; index++)
    {
        TEST_CHECK_EQ(pthread_join(workers[index], NULL), 0);
    }
    TEST_CHECK_EQ(atomic_load(&g_callbacks), 1U);
    TEST_CHECK_EQ(linkg_path_get_reference_count(&path), 0U);
    TEST_CHECK_EQ(linkg_path_get_state(&path), LINKG_PATH_STATE_RELEASED);
    TEST_CHECK_EQ(linkg_path_reset(&path), 0);
    TEST_CHECK_EQ(linkg_path_activate(&path, 8U, &endpoint, counted_release, NULL), 0);
    TEST_CHECK_EQ(linkg_path_retire(&path, &released), 0);
    TEST_CHECK(released);
    TEST_CHECK_EQ(atomic_load(&g_callbacks), 1U);
    TEST_CHECK_EQ(linkg_path_retire(&path, &released), 0);
    TEST_CHECK(!released);
    TEST_CHECK_EQ(linkg_path_reset(&path), 0);
    TEST_CHECK_EQ(linkg_path_deinit(&path), 0);
}

typedef struct
{
    linkg_path_t *path;   // 调用方已有引用保证测试期间对象存活
    int           result; // 并发获取的返回结果
} acquire_context_t;

static void *acquire_worker(void *data)
{
    acquire_context_t *context = data;

    context->result = linkg_path_acquire(context->path);
    return NULL;
}

/**
 * @brief 获取线程等待生命周期锁期间Owner完成退役，获取必须失败且不增加引用。
 */
static void test_retire_closes_waiting_acquire(void)
{
    linkg_path_t path = {0};
    linkg_path_endpoint_t endpoint = test_endpoint();
    acquire_context_t context = {.path = &path, .result = -EINPROGRESS};
    pthread_t worker;
    bool released;

    atomic_store(&g_callbacks, 0U);
    TEST_CHECK_EQ(linkg_path_init(&path), 0);
    TEST_CHECK_EQ(linkg_path_activate(&path, 7U, &endpoint, counted_release, NULL), 0);
    TEST_CHECK_EQ(linkg_path_acquire(&path), 0);
    arm_pause(&path);
    atomic_store(&g_pause_before_lock, true);
    TEST_CHECK_EQ(pthread_create(&worker, NULL, acquire_worker, &context), 0);
    wait_paused();
    TEST_CHECK_EQ(linkg_path_retire(&path, &released), 0);
    TEST_CHECK(!released);
    resume_release();
    TEST_CHECK_EQ(pthread_join(worker, NULL), 0);
    atomic_store(&g_pause_mutex, NULL);
    atomic_store(&g_pause_before_lock, false);

    TEST_CHECK_EQ(context.result, -ENODEV);
    TEST_CHECK_EQ(linkg_path_get_reference_count(&path), 1U);
    linkg_path_release(&path);
    TEST_CHECK_EQ(atomic_load(&g_callbacks), 1U);
    TEST_CHECK_EQ(linkg_path_reset(&path), 0);
    TEST_CHECK_EQ(linkg_path_deinit(&path), 0);
}

int main(void)
{
    TEST_RUN(test_last_active_release_then_peer_retire);
    TEST_RUN(test_node_waits_for_release_callback);
    TEST_RUN(test_many_releases_notify_once);
    TEST_RUN(test_retire_closes_waiting_acquire);
    return linkg_test_finish("path_lifecycle");
}
