/**
 * @file test_link_reference.c
 * @brief Link Manager引用与退役测试
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-04
 */

#include "test_assert.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "linkg_link_manager.h"

#include "link_internal.h"

/****************************** 测试状态 ******************************/

static atomic_bool g_test_timeout;
static uint32_t    g_test_cleanup_reference_count;

/****************************** 测试替身 ******************************/

/**
 * @brief 返回Link实例ID。
 */
uint32_t linkg_link_get_id(const linkg_link_t *link)
{
    return link->id;
}

/**
 * @brief 返回Link名称。
 */
const char *linkg_link_get_name(const linkg_link_t *link)
{
    return link->name;
}

/**
 * @brief 返回Link接入类型。
 */
linkg_link_access_t linkg_link_get_access(const linkg_link_t *link)
{
    return link->access;
}

/**
 * @brief 返回Link运行状态。
 */
linkg_link_state_t linkg_link_get_state(const linkg_link_t *link)
{
    return atomic_load(&link->state);
}

/**
 * @brief 判断Link运行状态。
 */
bool linkg_link_is_running(const linkg_link_t *link)
{
    return linkg_link_get_state(link) == LINKG_LINK_STATE_RUNNING;
}

/**
 * @brief 判断Path运行状态。
 */
bool linkg_path_is_active(const linkg_path_t *path)
{
    return atomic_load(&path->state) == LINKG_PATH_STATE_ACTIVE;
}

/**
 * @brief 模拟队列清理失败，验证清理引用仍然释放。
 */
int linkg_link_purge_tx_path(linkg_link_t *link, linkg_path_t *path, uint32_t *purged_count)
{
    (void)path;
    *purged_count = 0U;
    g_test_cleanup_reference_count = link->runtime->reference_count;

    return -EIO;
}

int __real_pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex, const struct timespec *deadline);

/**
 * @brief 注入等待超时，正常情况下仍使用真实条件变量。
 */
int __wrap_pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex, const struct timespec *deadline)
{
    if (atomic_load(&g_test_timeout))
    {
        return ETIMEDOUT;
    }

    return __real_pthread_cond_timedwait(cond, mutex, deadline);
}

/****************************** 测试辅助 ******************************/

typedef struct
{
    linkg_link_t *link; // Owner持有对象
    atomic_bool   done; // 引用排空是否完成
    int           ret;  // 等待结果
} drain_context_t;

/**
 * @brief 在独立线程等待引用排空。
 */
static void *drain_worker(void *user_data)
{
    drain_context_t *context = user_data;

    context->ret = linkg_link_manager_wait_idle(context->link);
    atomic_store(&context->done, true);

    return NULL;
}

/**
 * @brief 等待线程获得运行机会。
 */
static void test_sleep(void)
{
    const struct timespec delay = { .tv_sec = 0, .tv_nsec = 20000000L };

    nanosleep(&delay, NULL);
}

/**
 * @brief 验证两个外部引用、STOPPING准入关闭及最终注销。
 */
static void test_reference_drain(void)
{
    static const linkg_link_ops_t ops = { .instance_size = sizeof(linkg_link_t) };
    linkg_link_runtime_t          runtime = {0};
    linkg_link_t                  link = {0};
    linkg_link_t                 *first = NULL;
    linkg_link_t                 *second = NULL;
    linkg_link_t                 *rejected = NULL;
    drain_context_t               drain;
    pthread_t                     worker;
    uint32_t                      id;
    int                           ret;

    link.runtime = &runtime;
    link.ops     = &ops;
    link.access  = LINKG_LINK_ACCESS_WIFI;
    atomic_init(&link.state, LINKG_LINK_STATE_STOPPED);

    TEST_CHECK_EQ(linkg_link_manager_init(), 0);
    TEST_CHECK_EQ(linkg_link_manager_register(&link), 0);
    id = link.id;
    TEST_CHECK_EQ(linkg_link_manager_acquire(id, &rejected), -ENETDOWN);
    TEST_CHECK(rejected == NULL);

    atomic_store(&link.state, LINKG_LINK_STATE_RUNNING);
    TEST_CHECK_EQ(linkg_link_manager_get_running_id(link.access), id);
    TEST_CHECK_EQ(linkg_link_manager_check_running(id), 0);
    TEST_CHECK_EQ(linkg_link_manager_acquire(id, &first), 0);
    TEST_CHECK_EQ(linkg_link_manager_acquire(id, &second), 0);
    TEST_CHECK(first == &link && second == &link);

    atomic_store(&link.state, LINKG_LINK_STATE_STOPPING);
    TEST_CHECK_EQ(linkg_link_manager_acquire(id, &rejected), -ENETDOWN);
    TEST_CHECK(rejected == NULL);
    TEST_CHECK_EQ(linkg_link_manager_get_running_id(link.access), LINKG_LINK_ID_INVALID);
    TEST_CHECK_EQ(linkg_link_manager_check_running(id), -ENETDOWN);

    drain.link = &link;
    drain.ret  = -EINPROGRESS;
    atomic_init(&drain.done, false);

    ret = pthread_create(&worker, NULL, drain_worker, &drain);
    TEST_CHECK_EQ(ret, 0);
    if (ret == 0)
    {
        test_sleep();
        TEST_CHECK(!atomic_load(&drain.done));
        linkg_link_manager_release(first);
        test_sleep();
        TEST_CHECK(!atomic_load(&drain.done));
        linkg_link_manager_release(second);
        TEST_CHECK_EQ(pthread_join(worker, NULL), 0);
        TEST_CHECK_EQ(drain.ret, 0);
        TEST_CHECK(atomic_load(&drain.done));
    }
    else
    {
        linkg_link_manager_release(first);
        linkg_link_manager_release(second);
    }

    atomic_store(&link.state, LINKG_LINK_STATE_STOPPED);
    TEST_CHECK_EQ(linkg_link_manager_unregister(&link), 0);
    TEST_CHECK_EQ(link.id, LINKG_LINK_ID_INVALID);
    TEST_CHECK_EQ(linkg_link_manager_acquire(id, &rejected), -ENOENT);
    TEST_CHECK_EQ(linkg_link_manager_deinit(), 0);
}

/**
 * @brief 验证队列清理引用、超时保留注册关系以及后续重试。
 */
static void test_reference_timeout(void)
{
    static const linkg_link_ops_t ops = { .instance_size = sizeof(linkg_link_t) };
    linkg_link_runtime_t          runtime = {0};
    linkg_link_t                  link = {0};
    linkg_link_t                 *held = NULL;
    linkg_link_t                 *rejected = NULL;
    linkg_path_t                  path = {0};
    uint32_t                      id;
    uint32_t                      purged_count = 0U;

    link.runtime = &runtime;
    link.ops     = &ops;
    link.access  = LINKG_LINK_ACCESS_CELLULAR;
    atomic_init(&link.state, LINKG_LINK_STATE_STOPPED);

    TEST_CHECK_EQ(linkg_link_manager_init(), 0);
    TEST_CHECK_EQ(linkg_link_manager_register(&link), 0);
    id = link.id;

    path.link_id = id;
    atomic_init(&path.state, LINKG_PATH_STATE_RETIRED);
    TEST_CHECK_EQ(linkg_link_manager_purge_tx_path(&path, &purged_count), -EIO);
    TEST_CHECK_EQ(g_test_cleanup_reference_count, 1U);
    TEST_CHECK_EQ(runtime.reference_count, 0U);

    atomic_store(&link.state, LINKG_LINK_STATE_RUNNING);
    TEST_CHECK_EQ(linkg_link_manager_acquire(id, &held), 0);
    atomic_store(&link.state, LINKG_LINK_STATE_STOPPING);

    atomic_store(&g_test_timeout, true);
    TEST_CHECK_EQ(linkg_link_manager_wait_idle(&link), -ETIMEDOUT);
    TEST_CHECK_EQ(runtime.reference_count, 1U);

    // 模拟注销阶段仍存在一个未退出的清理引用。
    atomic_store(&link.state, LINKG_LINK_STATE_STOPPED);
    TEST_CHECK_EQ(linkg_link_manager_unregister(&link), -ETIMEDOUT);
    TEST_CHECK_EQ(linkg_link_manager_check_start(&link), -EBUSY);
    TEST_CHECK_EQ(linkg_link_manager_count(), 1U);
    TEST_CHECK_EQ(link.id, id);
    TEST_CHECK_EQ(linkg_link_manager_acquire(id, &rejected), -ENETDOWN);
    TEST_CHECK_EQ(linkg_link_manager_purge_tx_path(&path, &purged_count), 0);
    TEST_CHECK_EQ(runtime.reference_count, 1U);
    TEST_CHECK_EQ(linkg_link_manager_deinit(), -EBUSY);
    atomic_store(&g_test_timeout, false);

    linkg_link_manager_release(held);
    TEST_CHECK_EQ(linkg_link_manager_unregister(&link), 0);
    TEST_CHECK_EQ(linkg_link_manager_count(), 0U);
    TEST_CHECK_EQ(linkg_link_manager_deinit(), 0);
}

/**
 * @brief 执行Link引用管理测试。
 */
int main(void)
{
    TEST_RUN(test_reference_drain);
    TEST_RUN(test_reference_timeout);

    return linkg_test_finish("link_reference");
}
