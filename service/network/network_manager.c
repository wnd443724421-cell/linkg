
/**
 * @file network_manager.c
 * @brief LinkG网络服务管理线程实现
 */

#include "network_manager.h"

#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <string.h>

#include "linkg_config.h"
#include "linkg_log.h"
#include "linkg_thread.h"
#include "linkg_time.h"
#include "linkg_wifi.h"
#include "linkg_wifi_ops.h"

#include "network_cellular.h"
#include "network_internal.h"
#include "network_wifi.h"
#include "linkg_switch.h"
#include "linkg_discovery.h"
#include "linkg_network_task.h"
#include "linkg_rf_test.h"
#include "rg255_at_device.h"

/****************************** 模块常量 ******************************/

#define LINKG_NETWORK_MANAGER_THREAD_NAME        "network-mgr"  // Network管理线程名称
#define LINKG_NETWORK_WIFI_THREAD_NAME           "network-wifi" // Wi-Fi Owner线程名称
#define LINKG_NETWORK_CELLULAR_THREAD_NAME       "network-cell" // Cellular Owner线程名称

#define LINKG_NETWORK_MANAGER_POLL_MS            1000           // Manager最长等待时间
#define LINKG_NETWORK_WIFI_MODE_GRACE_MS         200U           // Wi-Fi模式通知发送宽限时间
#define LINKG_NETWORK_WIFI_MODE_POLL_MS          50             // Wi-Fi模式切换等待检查周期

/****************************** 管理上下文 ******************************/

typedef enum
{
    LINKG_NETWORK_TASK_IDLE = 0, // 未持有Wi-Fi维护资源
    LINKG_NETWORK_TASK_PENDING,  // 等待停止并回收原Owner
    LINKG_NETWORK_TASK_RUNNING,  // 独占任务正在执行
    LINKG_NETWORK_TASK_RESTORING // 等待原配置的Owner重新启动
} linkg_network_task_phase_t;

typedef struct
{
    linkg_wifi_work_mode_t mode;            // AP通知的目标工作模式，UNKNOWN表示无请求
    uint8_t                peer_node_id;    // 通知来源AP节点编号
    uint32_t               peer_generation; // 通知来源Peer运行代际
    uint32_t               message_id;      // AP工作模式通知编号
} linkg_network_sta_mode_request_t;

typedef struct
{
    linkg_thread_t                       task_thread;                  // 独占任务线程，不阻塞蜂窝管理
    linkg_network_wifi_task_run_t        task_run;                     // 调用方提供的任务函数
    linkg_network_wifi_task_finish_t     task_finish;                  // 恢复结束后通知调用方
    void                                *task_context;                 // 调用方上下文，完成前必须有效
    linkg_network_task_phase_t           task_phase;                   // Wi-Fi独占任务阶段
    uint64_t                             task_ready_at;                // 提交响应的发送宽限时间
    int                                  task_error;                   // 独占操作结果
    bool                                 task_released;                // 任务是否已经释放无线资源
    bool                                 task_fault;                   // 资源未释放时禁止再次启动无线Owner
    bool                                 task_cancel;                  // 任务取消请求

    linkg_thread_t                       cell_task_thread;             // 独占任务线程，不阻塞Wi-Fi管理
    linkg_network_cellular_task_run_t    cell_task_run;                // 调用方提供的任务函数
    linkg_network_cellular_task_finish_t cell_task_finish;             // 恢复结束后通知调用方
    linkg_network_cellular_task_ready_t  cell_task_ready_check;        // 可选业务恢复检查
    bool                                 cell_task_rf_recovery;        // 仅RF任务允许遗留FTM恢复
    void                                *cell_task_context;            // 调用方上下文，完成前必须有效
    linkg_network_task_phase_t           cell_task_phase;              // Cellular独占任务阶段
    uint64_t                             cell_task_ready_at;           // 提交响应的发送宽限时间
    int                                  cell_task_error;              // 独占操作结果
    bool                                 cell_task_released;           // 任务是否已经释放无线资源
    bool                                 cell_task_fault;              // 资源未释放时禁止再次启动无线Owner
    bool                                 cell_task_cancel;             // 任务取消请求

    bool                                 cell_task_restore;            // 任务前蜂窝配置是否启用
    bool                                 cell_task_preparing;          // 已进入停止原Owner阶段
    bool                                 cell_recovery_requested;      // 待完成的启动检查或显式请求的安全恢复
    bool                                 cell_recovery_retryable;      // RF任务资源未释放，允许单独重试安全恢复
    bool                                 cell_task_ready;              // 启动遗留FTM检查已完成

    int                                  shutdown_result;              // Manager最近一次退出清理结果

    bool                                 wifi_restart_requested;       // Wi-Fi独立重启请求
    bool                                 cellular_restart_requested;   // Cellular独立重启请求

    // AP工作模式通知
    linkg_wifi_work_mode_t               wifi_mode_restart_target;     // 待通知的目标Wi-Fi工作模式
    uint64_t                             wifi_mode_restart_ready_at;   // 模式通知后的重启时间

    // STA工作模式切换请求
    linkg_network_sta_mode_request_t     sta_wifi_mode_request;        // 待处理的AP工作模式通知
} linkg_network_manager_context_t;

/****************************** 全局上下文 ******************************/

static linkg_network_manager_context_t g_network_manager;

/****************************** 内部辅助 ******************************/

/**
 * @brief 一轮AT等待超时后不保留串口资源，设备重新出现时才重新给予启动机会。
 */
static bool _linkg_network_cellular_device_returned(void)
{
    linkg_network_worker_t *worker = &g_network.cellular_worker;
    char                   device[64];
    int                    start_error;

    if (!worker->start_attempted || linkg_thread_is_started(&worker->thread))
    {
        return false;
    }

    pthread_mutex_lock(&g_network.lock);
    start_error = worker->start_result;
    pthread_mutex_unlock(&g_network.lock);
    if (start_error != -ENODEV && start_error != -ENOENT &&
        start_error != -ENODATA && start_error != -ENOTUNIQ && start_error != -ETIMEDOUT)
    {
        return false;
    }

    if (rg255_at_device_find(device, sizeof(device)) != 0)
    {
        return false;
    }

    LINKG_LOG_INFO("CELLULAR: AT interface returned, device=%s", device);
    return true;
}

/**
 * @brief 将Cellular Discovery同步到links.cellular.enabled目标状态。
 *
 * Discovery属于Cellular的从属控制通道，但其错误不得阻止
 * Cellular Owner的启动、停止或重启。
 *
 * 本函数仅由Network Manager线程调用。
 */
static void _linkg_network_manager_sync_cellular_discovery(bool enabled)
{
    int ret;

    ret = linkg_discovery_set_cellular_enabled(enabled);
    if (ret != 0)
    {
        LINKG_LOG_WARN(
            "sync Cellular Discovery failed, enabled=%d error=%d",
            enabled ? 1 : 0,
            ret);
    }
}

/**
 * @brief 尝试为指定Owner开始本地Maintenance。
 *
 * BEGIN失败不得阻止用户请求的模块重启。
 * 仅成功建立的事务由Manager负责结束。
 */
static void _linkg_network_manager_maintenance_begin(linkg_network_worker_t *worker, linkg_link_access_t access)
{
    int ret;

    if (worker == NULL || worker->maintenance_owned)
    {
        return;
    }

    ret = linkg_switch_begin_maintenance(access);
    if (ret == 0)
    {
        worker->maintenance_owned = true;
        return;
    }

    LINKG_LOG_WARN("NETWORK-MAINT: BEGIN skipped, access=%d error=%d", (int)access, ret);
}

/**
 * @brief 结束Manager持有的本地Maintenance。
 *
 * 仅Network Manager线程调用。
 * END失败时保留ownership，允许后续管理周期重试。
 */
static void _linkg_network_manager_maintenance_end(linkg_network_worker_t *worker, linkg_link_access_t access, const char *reason)
{
    int ret;

    if (worker == NULL || !worker->maintenance_owned)
    {
        return;
    }

    ret = linkg_switch_end_maintenance(access);
    if (ret != 0)
    {
        LINKG_LOG_WARN("NETWORK-MAINT: END failed, access=%d reason=%s error=%d", (int)access, reason, ret);
        return;
    }

    worker->maintenance_owned = false;

    LINKG_LOG_INFO("NETWORK-MAINT: END complete, access=%d reason=%s", (int)access, reason);
}

/**
 * @brief 检查指定Owner是否已经达到Maintenance结束条件。
 *
 * 仅Network Manager线程调用。
 * 不持有g_network.lock调用Switch接口。
 */
static void _linkg_network_manager_maintenance_finish(linkg_network_worker_t *worker, linkg_link_access_t access, bool enabled)
{
    bool restart_queued;
    bool start_succeeded;

    if (worker == NULL || !worker->maintenance_owned)
    {
        return;
    }

    pthread_mutex_lock(&g_network.lock);

    start_succeeded = worker->start_succeeded;

    if (access == LINKG_LINK_ACCESS_WIFI)
    {
        restart_queued = g_network_manager.wifi_restart_requested;
    }
    else
    {
        restart_queued = g_network_manager.cellular_restart_requested;
    }

    pthread_mutex_unlock(&g_network.lock);

    /**
     * 有新的重启请求等待处理时，保留当前Maintenance，
     * 避免上一次Owner启动成功后过早解除约束。
     */
    if (restart_queued)
    {
        return;
    }

    if (!enabled)
    {
        _linkg_network_manager_maintenance_end(worker, access, "disabled");
        return;
    }

    if (start_succeeded)
    {
        _linkg_network_manager_maintenance_end(worker, access, "started");
        return;
    }

    if (!linkg_thread_is_started(&worker->thread) && worker->start_attempted)
    {
        _linkg_network_manager_maintenance_end(worker, access, "start_failed");
    }
}

/**
 * @brief 记录首个错误。
 */
static void _linkg_network_manager_record_error(int *first_error, int error)
{
    if (first_error != NULL && *first_error == 0 && error != 0)
    {
        *first_error = error;
    }
}

/**
 * @brief 清理Worker当前模块资源。
 *
 * Stop成功后才执行Deinit，清理失败时保留模块初始化状态。
 */
static int _linkg_network_worker_cleanup(linkg_network_worker_t *worker)
{
    int ret;

    if (!worker->module_initialized)
    {
        return 0;
    }

    ret = worker->stop();
    if (ret != 0)
    {
        return ret;
    }

    return worker->deinit();
}

/****************************** Worker线程 ******************************/

/**
 * @brief Worker Owner线程入口。
 *
 * 每轮Owner执行模块Init、Start、Run、Stop及Deinit。
 * 模块失败后退出，不在Owner内部自动重试。
 */
static void _linkg_network_worker_thread(linkg_thread_t *thread, void *user_data)
{
    linkg_network_worker_t *worker;
    int                     start_error;
    int                     run_error;
    int                     cleanup_error;
    int                     ret;

    worker = user_data;

    if (thread == NULL || worker == NULL)
    {
        return;
    }

    start_error   = 0;
    run_error     = 0;
    cleanup_error = 0;

    /**
     * 上一轮存在未释放资源时，先尝试完成清理。
     * 不允许在旧模块仍已初始化时重复Init。
     */
    if (worker->module_initialized)
    {
        cleanup_error = _linkg_network_worker_cleanup(worker);
        if (cleanup_error != 0)
        {
            goto finish;
        }
    }

    if (!linkg_thread_is_running(thread))
    {
        goto finish;
    }

    start_error = worker->init();
    if (start_error != 0)
    {
        goto cleanup;
    }

    if (!linkg_thread_is_running(thread))
    {
        goto cleanup;
    }

    start_error = worker->start();
    if (start_error != 0)
    {
        goto cleanup;
    }

   /**
    * Owner已完成Init和Start。
    * 仅报告事实，由Network Manager统一结束Maintenance。
    */
    pthread_mutex_lock(&g_network.lock);

    worker->start_succeeded = true;

    pthread_mutex_unlock(&g_network.lock);

    /* 唤醒Manager，避免等待下一次周期轮询。 */
    if (linkg_thread_is_started(&g_network.manager_thread))
    {
        ret = linkg_thread_wakeup(&g_network.manager_thread);
        if (ret != 0)
        {
            LINKG_LOG_WARN("network manager wakeup after Owner Start failed, error=%d", ret);
        }
    }

    /**
     * 当前Owner直接运行模块状态机。
     * Wi-Fi及Cellular内部负责各自的运行维护。
     */
    if (linkg_thread_is_running(thread))
    {
        run_error = worker->run(thread);

        if (linkg_thread_is_running(thread) && run_error == 0)
        {
            run_error = -EIO;
        }
    }

cleanup:
    cleanup_error = _linkg_network_worker_cleanup(worker);

finish:
    if (start_error != 0 && linkg_thread_is_running(thread))
    {
        LINKG_LOG_WARN("network worker startup failed, thread=%s, error=%d", thread->name, start_error);
    }

    if (run_error != 0 && linkg_thread_is_running(thread))
    {
        LINKG_LOG_WARN("network worker runtime failed, thread=%s, error=%d", thread->name, run_error);
    }

    if (cleanup_error != 0)
    {
        LINKG_LOG_WARN("network worker cleanup failed, thread=%s, error=%d", thread->name, cleanup_error);
    }

    /**
     * 保存本轮模块清理结果，供Manager完成join后读取。
     */
    pthread_mutex_lock(&g_network.lock);

    worker->start_result = start_error;
    worker->stop_result = cleanup_error;
    // 旧蜂窝资源已回收后，由Manager重建Owner并重新识别AT节点。
    if (worker == &g_network.cellular_worker && run_error == -ENODEV &&
        cleanup_error == 0 && linkg_thread_is_running(thread))
    {
        g_network_manager.cellular_restart_requested = true;
    }

    pthread_mutex_unlock(&g_network.lock);

    /**
     * 通知Manager回收本轮Owner。
     * Owner不负责join自身，也不创建下一轮线程。
     */
    if (linkg_thread_is_started(&g_network.manager_thread))
    {
        ret = linkg_thread_wakeup(&g_network.manager_thread);
        if (ret != 0)
        {
            LINKG_LOG_WARN("network manager wakeup failed, error=%d", ret);
        }
    }
}

/****************************** Worker生命周期 ******************************/

/**
 * @brief 初始化Worker线程对象及生命周期回调。
 *
 * 不执行模块Init或Start。
 */
static int _linkg_network_worker_init(linkg_network_worker_t *worker, const char *name,
                                      linkg_network_worker_init_func_t init,
                                      linkg_network_worker_start_func_t start,
                                      linkg_network_worker_run_func_t run,
                                      linkg_network_worker_stop_func_t stop,
                                      linkg_network_worker_deinit_func_t deinit)
{
    int ret;

    if (worker == NULL || name == NULL || init == NULL || start == NULL || run == NULL || stop == NULL || deinit == NULL)
    {
        return -EINVAL;
    }

    if (worker->initialized)
    {
        return -EALREADY;
    }

    memset(worker, 0, sizeof(*worker));

    worker->init   = init;
    worker->start  = start;
    worker->run    = run;
    worker->stop   = stop;
    worker->deinit = deinit;

    ret = linkg_thread_init(&worker->thread, name, _linkg_network_worker_thread, worker);
    if (ret != 0)
    {
        memset(worker, 0, sizeof(*worker));
        return ret;
    }

    worker->initialized = true;

    return 0;
}

/**
 * @brief 启动Worker Owner线程。
 *
 * 只创建线程，不等待模块初始化或启动结果。
 */
static int _linkg_network_worker_start(linkg_network_worker_t *worker)
{
    if (worker == NULL || !worker->initialized)
    {
        return -ENODEV;
    }

    if (linkg_thread_is_started(&worker->thread))
    {
        return -EALREADY;
    }

    return linkg_thread_start(&worker->thread);
}

/**
 * @brief 停止并join指定Owner线程。
 *
 * 线程成功回收后返回本轮模块清理结果。
 */
static int _linkg_network_worker_stop(linkg_network_worker_t *worker)
{
    int stop_result;
    int ret;

    if (worker == NULL || !worker->initialized)
    {
        return 0;
    }

    if (!linkg_thread_is_started(&worker->thread))
    {
        return worker->module_initialized ? -EBUSY : 0;
    }

    ret = linkg_thread_stop(&worker->thread);
    if (ret != 0)
    {
        return ret;
    }

    pthread_mutex_lock(&g_network.lock);

    stop_result = worker->stop_result;

    pthread_mutex_unlock(&g_network.lock);

    if (stop_result == 0 && worker->module_initialized)
    {
        return -EBUSY;
    }

    return stop_result;
}

/**
 * @brief 销毁已经停止的Worker线程对象。
 */
static int _linkg_network_worker_deinit(linkg_network_worker_t *worker)
{
    if (worker == NULL || !worker->initialized)
    {
        return 0;
    }

    if (linkg_thread_is_started(&worker->thread) || worker->module_initialized)
    {
        return -EBUSY;
    }

    linkg_thread_deinit(&worker->thread);

    memset(worker, 0, sizeof(*worker));

    return 0;
}

/****************************** Worker调度 ******************************/

/**
 * @brief 处理单个Owner的启动、停止及主动重启。
 *
 * Maintenance由Network Manager统一发起和结束，BEGIN失败不阻止重启。
 * 返回false表示旧Owner尚未回收，需要保留当前重启请求。
 */
static bool _linkg_network_manager_process_worker(linkg_network_worker_t *worker, bool enabled, bool restart, linkg_link_access_t access)
{
    int ret;

    if (worker == NULL || !worker->initialized)
    {
        return true;
    }

    // 主动重启前尽力协调备用Path，并重新给予Owner一次启动机会。
    if (restart)
    {
        _linkg_network_manager_maintenance_begin(worker, access);
        worker->start_attempted = false;
    }

    // 禁用、主动重启或Owner退出时，停止并回收旧线程。
    if (linkg_thread_is_started(&worker->thread))
    {
        if (!enabled || restart || !linkg_thread_is_running(&worker->thread))
        {
            ret = _linkg_network_worker_stop(worker);
            if (ret != 0)
            {
                LINKG_LOG_WARN("network worker stop failed, thread=%s, error=%d", worker->thread.name, ret);
            }

            // 旧Owner尚未完成join，保留重启请求，后续继续尝试回收。
            if (linkg_thread_is_started(&worker->thread))
            {
                return false;
            }

            // 线程已回收但模块清理失败，本轮重启终止，不自动重复初始化。
            if (ret != 0)
            {
                worker->start_attempted = true;
                _linkg_network_manager_maintenance_end(worker, access, "stop_failed");

                return true;
            }
        }
    }

    // 禁用、已经尝试启动或仍存在Owner时，不创建新线程。
    if (!enabled || worker->start_attempted || linkg_thread_is_started(&worker->thread))
    {
        return true;
    }

    // 记录本轮启动尝试，并清除上一轮Owner的启动成功状态。
    worker->start_attempted = true;

    pthread_mutex_lock(&g_network.lock);
    worker->start_succeeded = false;
    pthread_mutex_unlock(&g_network.lock);

    ret = _linkg_network_worker_start(worker);
    if (ret != 0)
    {
        LINKG_LOG_WARN("network worker start failed, thread=%s, error=%d", worker->thread.name, ret);

        _linkg_network_manager_maintenance_end(worker, access, "thread_start_failed");
    }

    return true;
}

/****************************** 独占任务 ******************************/

/**
 * @brief 独占任务线程入口，原Wi-Fi Owner此时已停止并反初始化。
 */
static void _linkg_network_task_thread(linkg_thread_t *thread, void *user_data)
{
    linkg_network_wifi_task_run_t run;
    void                        *context;
    bool                         cancelled;
    bool                         released;
    int                          ret;

    (void)user_data;
    pthread_mutex_lock(&g_network.lock);
    run       = g_network_manager.task_run;
    context   = g_network_manager.task_context;
    cancelled = g_network_manager.task_cancel;
    pthread_mutex_unlock(&g_network.lock);

    released = true;
    ret = -ECANCELED;
    if (!cancelled && linkg_thread_is_running(thread))
    {
        released = false;
        ret = run(thread, context, &released);
    }

    pthread_mutex_lock(&g_network.lock);
    g_network_manager.task_error    = ret;
    g_network_manager.task_released = released;
    pthread_mutex_unlock(&g_network.lock);
    (void)linkg_thread_wakeup(&g_network.manager_thread);
}

/**
 * @brief 结束独占任务，完成通知不得持有Network状态锁。
 */
static void _linkg_network_task_finish(int task_error, int restore_error)
{
    linkg_network_wifi_task_finish_t finish;
    void                            *context;

    if (g_network_manager.task_thread.initialized)
    {
        linkg_thread_deinit(&g_network_manager.task_thread);
    }
    _linkg_network_manager_maintenance_end(&g_network.wifi_worker, LINKG_LINK_ACCESS_WIFI, "exclusive_task_finished");

    pthread_mutex_lock(&g_network.lock);
    finish = g_network_manager.task_finish;
    context = g_network_manager.task_context;
    g_network_manager.task_fault = g_network_manager.task_fault || !g_network_manager.task_released;
    g_network_manager.task_phase = LINKG_NETWORK_TASK_IDLE;
    g_network_manager.task_run = NULL;
    g_network_manager.task_finish = NULL;
    g_network_manager.task_context = NULL;
    pthread_mutex_unlock(&g_network.lock);

    if (finish != NULL)
    {
        finish(context, task_error, restore_error);
    }
}

/**
 * @brief 推进停止、独占操作和恢复；耗时操作仅由独立任务线程执行。
 */
static void _linkg_network_manager_process_task(void)
{
    linkg_network_worker_t     *worker;
    linkg_network_task_phase_t  phase;
    bool                        cancelled;
    bool                        released;
    bool                        restored;
    int                         task_error;
    int                         ret;

    worker = &g_network.wifi_worker;
    pthread_mutex_lock(&g_network.lock);
    phase      = g_network_manager.task_phase;
    cancelled  = g_network_manager.task_cancel;
    task_error = g_network_manager.task_error;
    released   = g_network_manager.task_released;
    pthread_mutex_unlock(&g_network.lock);

    if (phase == LINKG_NETWORK_TASK_PENDING)
    {
        if (linkg_time_elapsed_ms() < g_network_manager.task_ready_at && !cancelled)
        {
            return;
        }
        if (cancelled)
        {
            _linkg_network_task_finish(-ECANCELED, 0);
            return;
        }
        _linkg_network_manager_maintenance_begin(worker, LINKG_LINK_ACCESS_WIFI);
        if (!worker->maintenance_owned)
        {
            _linkg_network_task_finish(-EBUSY, 0);
            return;
        }
        ret = _linkg_network_worker_stop(worker);
        if (linkg_thread_is_started(&worker->thread))
        {
            return;
        }
        if (ret != 0 || worker->module_initialized)
        {
            worker->start_attempted = true;
            _linkg_network_task_finish(ret != 0 ? ret : -EBUSY, ret != 0 ? ret : -EBUSY);
            return;
        }

        ret = linkg_thread_init(&g_network_manager.task_thread, "network-task", _linkg_network_task_thread, NULL);
        if (ret == 0)
        {
            ret = linkg_thread_start(&g_network_manager.task_thread);
        }
        pthread_mutex_lock(&g_network.lock);
        if (ret == 0)
        {
            g_network_manager.task_phase = LINKG_NETWORK_TASK_RUNNING;
        }
        else
        {
            g_network_manager.task_error = ret;
            g_network_manager.task_released = true;
            g_network_manager.task_phase = LINKG_NETWORK_TASK_RESTORING;
            worker->start_attempted = false;
        }
        pthread_mutex_unlock(&g_network.lock);
        return;
    }

    if (phase == LINKG_NETWORK_TASK_RUNNING)
    {
        if (linkg_thread_is_running(&g_network_manager.task_thread))
        {
            return;
        }
        ret = linkg_thread_stop(&g_network_manager.task_thread);
        if (ret != 0)
        {
            return;
        }
        // join后再读取完成结果；资源未释放时禁止启动第二个无线控制服务。
        pthread_mutex_lock(&g_network.lock);
        task_error = g_network_manager.task_error;
        released = g_network_manager.task_released;
        if (released)
        {
            g_network_manager.task_phase = LINKG_NETWORK_TASK_RESTORING;
            worker->start_attempted = false;
        }
        pthread_mutex_unlock(&g_network.lock);
        if (!released)
        {
            worker->start_attempted = true;
            _linkg_network_task_finish(task_error != 0 ? task_error : -EBUSY, -EBUSY);
        }
        return;
    }

    if (phase == LINKG_NETWORK_TASK_RESTORING)
    {
        (void)_linkg_network_manager_process_worker(worker, true, false, LINKG_LINK_ACCESS_WIFI);
        pthread_mutex_lock(&g_network.lock);
        restored = worker->start_succeeded;
        pthread_mutex_unlock(&g_network.lock);
        if (restored && linkg_thread_is_running(&worker->thread))
        {
            _linkg_network_task_finish(task_error, 0);
        }
        else if (worker->start_attempted && !linkg_thread_is_started(&worker->thread))
        {
            _linkg_network_task_finish(task_error, worker->stop_result != 0 ? worker->stop_result : -EIO);
        }
    }
}

/**
 * @brief 在正常Cellular Owner释放AT通道后执行独占任务。
 */
static void _linkg_network_cell_task_thread(linkg_thread_t *thread, void *user_data)
{
    linkg_network_cellular_task_run_t run;
    void                        *context;
    bool                         cancelled;
    bool                         released;
    int                          ret;

    (void)user_data;
    pthread_mutex_lock(&g_network.lock);
    run       = g_network_manager.cell_task_run;
    context   = g_network_manager.cell_task_context;
    cancelled = g_network_manager.cell_task_cancel;
    pthread_mutex_unlock(&g_network.lock);

    released = true;
    ret = -ECANCELED;
    if (!cancelled && linkg_thread_is_running(thread))
    {
        released = false;
        ret = run(thread, context, &released);
    }

    pthread_mutex_lock(&g_network.lock);
    g_network_manager.cell_task_error    = ret;
    g_network_manager.cell_task_released = released;
    pthread_mutex_unlock(&g_network.lock);
    (void)linkg_thread_wakeup(&g_network.manager_thread);
}

/**
 * @brief 结束独占任务，完成通知不得持有Network状态锁。
 */
static void _linkg_network_cell_task_finish(int task_error, int restore_error)
{
    linkg_network_cellular_task_finish_t finish;
    void                            *context;
    bool                             released;

    if (g_network_manager.cell_task_thread.initialized)
    {
        linkg_thread_deinit(&g_network_manager.cell_task_thread);
    }
    _linkg_network_manager_maintenance_end(&g_network.cellular_worker, LINKG_LINK_ACCESS_CELLULAR, "exclusive_task_finished");

    pthread_mutex_lock(&g_network.lock);
    finish = g_network_manager.cell_task_finish;
    context = g_network_manager.cell_task_context;
    released = g_network_manager.cell_task_released;
    g_network_manager.cell_task_fault = g_network_manager.cell_task_fault || !released;
    g_network_manager.cell_task_phase = LINKG_NETWORK_TASK_IDLE;
    g_network_manager.cell_task_run = NULL;
    g_network_manager.cell_task_finish = NULL;
    g_network_manager.cell_task_ready_check = NULL;
    g_network_manager.cell_task_rf_recovery = false;
    g_network_manager.cell_task_context = NULL;
    pthread_mutex_unlock(&g_network.lock);

    if (finish != NULL)
    {
        finish(context, task_error, restore_error, released);
    }
}

/**
 * @brief 推进停止、独占操作和恢复；耗时操作仅由独立任务线程执行。
 */
static void _linkg_network_manager_process_cell_task(bool restart)
{
    linkg_network_worker_t     *worker;
    linkg_network_task_phase_t  phase;
    bool                        cancelled;
    bool                        released;
    bool                        restored;
    int                         task_error;
    int                         ret;

    worker = &g_network.cellular_worker;
    pthread_mutex_lock(&g_network.lock);
    phase      = g_network_manager.cell_task_phase;
    cancelled  = g_network_manager.cell_task_cancel;
    task_error = g_network_manager.cell_task_error;
    released   = g_network_manager.cell_task_released;
    pthread_mutex_unlock(&g_network.lock);

    if (phase == LINKG_NETWORK_TASK_PENDING)
    {
        if (linkg_time_elapsed_ms() < g_network_manager.cell_task_ready_at && !cancelled)
        {
            return;
        }
        if (cancelled && !g_network_manager.cell_task_preparing)
        {
            _linkg_network_cell_task_finish(-ECANCELED, 0);
            return;
        }
        if (g_network_manager.cell_task_restore)
        {
            _linkg_network_manager_maintenance_begin(worker, LINKG_LINK_ACCESS_CELLULAR);
        }
        if (g_network_manager.cell_task_restore && !worker->maintenance_owned)
        {
            _linkg_network_cell_task_finish(-EBUSY, 0);
            return;
        }
        g_network_manager.cell_task_preparing = true;
        _linkg_network_manager_sync_cellular_discovery(false);
        ret = _linkg_network_worker_stop(worker);
        if (linkg_thread_is_started(&worker->thread))
        {
            return;
        }
        if (ret != 0 || worker->module_initialized)
        {
            worker->start_attempted = true;
            pthread_mutex_lock(&g_network.lock);
            g_network_manager.cell_task_released = false;
            pthread_mutex_unlock(&g_network.lock);
            _linkg_network_cell_task_finish(ret != 0 ? ret : -EBUSY, 0);
            return;
        }

        LINKG_LOG_INFO("RF-TEST: Cellular Owner stopped and released");

        // 即使停止旧Owner期间收到取消，也必须先完成回收再按原配置恢复。
        pthread_mutex_lock(&g_network.lock);
        cancelled = g_network_manager.cell_task_cancel;
        if (cancelled)
        {
            g_network_manager.cell_task_error = -ECANCELED;
            g_network_manager.cell_task_phase = LINKG_NETWORK_TASK_RESTORING;
            worker->start_attempted = false;
        }
        pthread_mutex_unlock(&g_network.lock);
        if (cancelled)
        {
            return;
        }

        ret = linkg_thread_init(&g_network_manager.cell_task_thread, "cell-rf-task", _linkg_network_cell_task_thread, NULL);
        if (ret == 0)
        {
            ret = linkg_thread_start(&g_network_manager.cell_task_thread);
        }
        pthread_mutex_lock(&g_network.lock);
        if (ret == 0)
        {
            g_network_manager.cell_task_phase = LINKG_NETWORK_TASK_RUNNING;
        }
        else
        {
            g_network_manager.cell_task_error = ret;
            g_network_manager.cell_task_released = true;
            g_network_manager.cell_task_phase = LINKG_NETWORK_TASK_RESTORING;
            worker->start_attempted = false;
        }
        pthread_mutex_unlock(&g_network.lock);
        return;
    }

    if (phase == LINKG_NETWORK_TASK_RUNNING)
    {
        if (linkg_thread_is_running(&g_network_manager.cell_task_thread))
        {
            return;
        }
        ret = linkg_thread_stop(&g_network_manager.cell_task_thread);
        if (ret != 0)
        {
            return;
        }
        // join后再读取完成结果；资源未释放时禁止启动正常蜂窝Owner。
        pthread_mutex_lock(&g_network.lock);
        task_error = g_network_manager.cell_task_error;
        released = g_network_manager.cell_task_released;
        if (released)
        {
            g_network_manager.cell_task_phase = LINKG_NETWORK_TASK_RESTORING;
            worker->start_attempted = false;
        }
        else
        {
            g_network_manager.cell_recovery_retryable = g_network_manager.cell_task_rf_recovery;
        }
        pthread_mutex_unlock(&g_network.lock);
        if (!released)
        {
            worker->start_attempted = true;
            _linkg_network_cell_task_finish(task_error, 0);
        }
        return;
    }

    if (phase == LINKG_NETWORK_TASK_RESTORING)
    {
        if (!g_network_manager.cell_task_restore)
        {
            _linkg_network_cell_task_finish(task_error, 0);
            return;
        }
        if (!_linkg_network_manager_process_worker(worker, true, restart, LINKG_LINK_ACCESS_CELLULAR))
        {
            pthread_mutex_lock(&g_network.lock);
            g_network_manager.cellular_restart_requested = restart;
            pthread_mutex_unlock(&g_network.lock);
            return;
        }
        pthread_mutex_lock(&g_network.lock);
        restored = worker->start_succeeded;
        pthread_mutex_unlock(&g_network.lock);
        ret = g_network_manager.cell_task_ready_check != NULL ? g_network_manager.cell_task_ready_check() : 0;
        if (restored && linkg_thread_is_running(&worker->thread))
        {
            _linkg_network_manager_sync_cellular_discovery(true);
            if (ret == 0)
            {
                LINKG_LOG_INFO("NETWORK: Cellular maintenance recovery completed");
                _linkg_network_cell_task_finish(task_error, 0);
            }
            else if (ret != -EINPROGRESS)
            {
                _linkg_network_cell_task_finish(task_error, ret);
            }
        }
        else if (worker->start_attempted && !linkg_thread_is_started(&worker->thread))
        {
            ret = worker->start_result != 0 ? worker->start_result : worker->stop_result;
            _linkg_network_cell_task_finish(task_error, ret != 0 ? ret : -EIO);
        }
        else if (ret != -EINPROGRESS && ret != 0)
        {
            _linkg_network_cell_task_finish(task_error, ret);
        }
    }
}

/****************************** Manager等待 ******************************/

/**
 * @brief 等待Owner退出通知、重启请求或周期检查。
 */
static int _linkg_network_manager_wait(linkg_thread_t *thread)
{
    struct pollfd descriptor;
    int           wakeup_fd;
    int           timeout_ms;
    int           ret;

    wakeup_fd = linkg_thread_get_wakeup_fd(thread);
    if (wakeup_fd < 0)
    {
        return wakeup_fd;
    }

    memset(&descriptor, 0, sizeof(descriptor));

    descriptor.fd     = wakeup_fd;
    descriptor.events = POLLIN;

    pthread_mutex_lock(&g_network.lock);

    timeout_ms =
        g_network_manager.wifi_mode_restart_target != LINKG_WIFI_WORK_MODE_UNKNOWN ?
        LINKG_NETWORK_WIFI_MODE_POLL_MS :
        LINKG_NETWORK_MANAGER_POLL_MS;

    pthread_mutex_unlock(&g_network.lock);

    do
    {
        ret = poll(&descriptor, 1U, timeout_ms);
    }
    while (ret < 0 && errno == EINTR && linkg_thread_is_running(thread));

    if (!linkg_thread_is_running(thread))
    {
        return 0;
    }

    if (ret < 0)
    {
        return -errno;
    }

    if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
    {
        return -EIO;
    }

    if ((descriptor.revents & POLLIN) != 0)
    {
        return linkg_thread_clear_wakeup(thread);
    }

    return 0;
}

/**
 * @brief 处理AP模式通知及发送宽限，判断是否允许执行Wi-Fi重启。
 *
 * 返回true时持有配置事务，由Manager完成本轮重启处理后释放。
 * 返回false时不持有配置事务，保留请求等待下一轮处理。
 */
static bool _linkg_network_manager_prepare_wifi_mode_restart(void)
{
    linkg_wifi_config_t    config;
    linkg_wifi_work_mode_t mode;
    uint64_t               ready_at;
    int                    ret;

    ret = linkg_config_transaction_begin();
    if (ret != 0)
    {
        return false;
    }

    pthread_mutex_lock(&g_network.lock);

    mode     = g_network_manager.wifi_mode_restart_target;
    ready_at = g_network_manager.wifi_mode_restart_ready_at;

    pthread_mutex_unlock(&g_network.lock);

    if (mode == LINKG_WIFI_WORK_MODE_UNKNOWN)
    {
        linkg_config_transaction_end();
        return false;
    }

    // 避免向组网成员发送已经失效的目标模式。
    ret = linkg_config_get_wifi(&config);
    if (ret != 0 || config.wideband.work_mode != mode)
    {
        LINKG_LOG_WARN("NETWORK: Wi-Fi mode notification skipped, mode=%d, error=%d",
                       (int)mode,
                       ret);

        return true;
    }

    if (ready_at != 0U)
    {
        if (linkg_time_elapsed_ms() >= ready_at)
        {
            return true;
        }

        linkg_config_transaction_end();

        return false;
    }

    // 通知仅尝试一次，发送失败不影响本机重启。
    ret = linkg_switch_notify_wifi_mode_change(mode);
    if (ret != 0)
    {
        LINKG_LOG_WARN("NETWORK: Wi-Fi mode notification failed, mode=%d, error=%d",
                       (int)mode,
                       ret);
    }

    pthread_mutex_lock(&g_network.lock);

    g_network_manager.wifi_mode_restart_ready_at = linkg_time_elapsed_ms() + LINKG_NETWORK_WIFI_MODE_GRACE_MS;

    pthread_mutex_unlock(&g_network.lock);

    linkg_config_transaction_end();

    return false;
}

/**
 * @brief 修正STA未使用且与新工作模式不兼容的AP信道。
 */
static void _linkg_network_manager_normalize_sta_wifi_config(linkg_wifi_config_t *config)
{
    linkg_wifi_config_t defaults;

    if (!linkg_wifi_channel_valid(config->wideband.work_mode, config->ap.channel) ||
        (config->wideband.work_mode == LINKG_WIFI_WORK_MODE_WIDE &&
         !linkg_wifi_wide_channel_bandwidth_valid(config->ap.channel, config->wideband.wide_params.ap_bandwidth)))
    {
        linkg_wifi_config_set_default(&defaults);

        config->ap.channel = defaults.ap.channel;
    }
}

/**
 * @brief 应用AP通知的STA工作模式配置。
 *
 * 返回true时持有配置事务，由Manager完成本轮重启处理后释放。
 * 返回false时不持有配置事务，不新增重启请求。
 */
static bool _linkg_network_manager_prepare_sta_wifi_mode_restart(const linkg_network_sta_mode_request_t *request)
{
    linkg_config_t old_config;
    linkg_config_t new_config;
    int            restore_ret;
    int            ret;

    if (request == NULL ||
        (request->mode != LINKG_WIFI_WORK_MODE_NARROW &&
         request->mode != LINKG_WIFI_WORK_MODE_WIDE))
    {
        return false;
    }

    ret = linkg_config_transaction_begin();
    if (ret != 0)
    {
        LINKG_LOG_WARN("NETWORK: STA Wi-Fi mode transaction unavailable, error=%d", ret);

        return false;
    }

    // 确认异步请求仍然对应当前AP及最新通知。
    if (!linkg_switch_wifi_mode_request_current(request->peer_node_id, request->peer_generation, request->message_id))
    {
        ret = -ESTALE;
        goto out;
    }

    ret = linkg_config_create_snapshot(&old_config);
    if (ret != 0)
    {
        goto out;
    }

    // 已经处于目标工作模式，不重复保存及重启。
    if (old_config.links.wifi.wideband.work_mode == request->mode)
    {
        ret = 0;
        goto out;
    }

    new_config = old_config;

    new_config.links.wifi.wideband.work_mode = request->mode;

    _linkg_network_manager_normalize_sta_wifi_config(&new_config.links.wifi);

    ret = linkg_wifi_config_validate(&new_config.links.wifi);
    if (ret != 0)
    {
        goto out;
    }

    ret = linkg_config_save(&new_config);
    if (ret != 0)
    {
        goto out;
    }

    // 保存期间可能收到更新的模式通知，提交前再次检查。
    if (!linkg_switch_wifi_mode_request_current(request->peer_node_id, request->peer_generation, request->message_id))
    {
        ret = -ESTALE;
        goto rollback;
    }

    ret = linkg_config_replace(&new_config);
    if (ret != 0)
    {
        goto rollback;
    }

    ret = linkg_network_set_wifi_config(&new_config.links.wifi);
    if (ret != 0)
    {
        goto rollback;
    }

    LINKG_LOG_INFO("NETWORK: STA Wi-Fi mode changed, peer=%u, id=%u, old=%d, new=%d",
                   (unsigned int)request->peer_node_id,
                   (unsigned int)request->message_id,
                   (int)old_config.links.wifi.wideband.work_mode,
                   (int)request->mode);

    return true;

rollback:
    restore_ret = linkg_config_save(&old_config);
    if (restore_ret != 0)
    {
        LINKG_LOG_ERROR("NETWORK: restore STA Wi-Fi config file failed, error=%d",
                        restore_ret);
    }

    restore_ret = linkg_config_replace(&old_config);
    if (restore_ret != 0)
    {
        LINKG_LOG_ERROR("NETWORK: restore STA Wi-Fi global config failed, error=%d",
                        restore_ret);
    }

out:
    if (ret != 0)
    {
        LINKG_LOG_WARN("NETWORK: apply STA Wi-Fi mode failed, mode=%d, error=%d",
                       (int)request->mode,
                       ret);
    }

    linkg_config_transaction_end();

    return false;
}

/****************************** Manager线程 ******************************/

/**
 * @brief 在独立线程恢复遗留FTM，避免阻塞Wi-Fi Owner。
 */
static void _linkg_network_cell_recovery_thread(linkg_thread_t *thread, void *user_data)
{
    int ret;

    (void)thread;
    (void)user_data;
    ret = linkg_rf_test_recover_pending();
    pthread_mutex_lock(&g_network.lock);
    g_network_manager.cell_task_error = ret;
    pthread_mutex_unlock(&g_network.lock);
    (void)linkg_thread_wakeup(&g_network.manager_thread);
}

/**
 * @brief 推进仅恢复流程，成功并join后才允许蜂窝Owner启动。
 */
static void _linkg_network_manager_process_cell_recovery(void)
{
    linkg_thread_t *thread = &g_network_manager.cell_task_thread;
    int             ret;

    if (!thread->initialized)
    {
        ret = linkg_thread_init(thread, "cell-rf-recover", _linkg_network_cell_recovery_thread, NULL);
        if (ret == 0)
        {
            ret = linkg_thread_start(thread);
        }
        if (ret == 0)
        {
            return;
        }
    }
    else
    {
        if (linkg_thread_is_running(thread) || linkg_thread_stop(thread) != 0)
        {
            return;
        }
        ret = g_network_manager.cell_task_error;
    }

    if (thread->initialized)
    {
        linkg_thread_deinit(thread);
    }
    LINKG_LOG_INFO("RF-TEST: pending recovery finished error=%d", ret);
    pthread_mutex_lock(&g_network.lock);
    g_network_manager.cell_task_ready = true;
    g_network_manager.cell_task_fault = ret != 0;
    g_network_manager.cell_recovery_retryable = ret != 0;
    g_network_manager.cell_recovery_requested = false;
    g_network.cellular_worker.start_attempted = false;
    pthread_mutex_unlock(&g_network.lock);
}

/**
 * @brief Network长期管理线程。
 *
 * 管理两个Owner的启动、回收及独立重启，不执行模块耗时生命周期。
 */
static void _linkg_network_manager_thread(linkg_thread_t *thread, void *user_data)
{
    bool wifi_enabled;
    bool cellular_enabled;
    bool wifi_restart;
    bool cellular_restart;
    bool processed;
    bool task_active;
    bool cell_task_active;
    bool cell_recovering;
    bool cell_task_fault;
    bool health_restart;
    bool health_transaction;
    int  first_error;
    int  ret;
    bool wifi_mode_pending;
    bool wifi_mode_ready;
    bool wifi_deferred;
    linkg_network_sta_mode_request_t sta_mode_request;
    bool                             sta_mode_ready;

    (void)user_data;

    if (thread == NULL)
    {
        return;
    }

    first_error = 0;

    while (linkg_thread_is_running(thread))
    {
        /**
         * 读取并消费管理请求。
         * 生命周期操作不得持有Network状态锁。
         */
        pthread_mutex_lock(&g_network.lock);

        task_active       = g_network_manager.task_phase != LINKG_NETWORK_TASK_IDLE;
        cell_task_active  = g_network_manager.cell_task_phase != LINKG_NETWORK_TASK_IDLE;
        cell_recovering   = g_network_manager.cell_recovery_requested;
        cell_task_fault   = g_network_manager.cell_task_fault;
        wifi_enabled      = g_network.wifi_config.enabled;
        cellular_enabled  = g_network.cellular_config.enabled;

        wifi_restart      = g_network_manager.wifi_restart_requested;
        cellular_restart  = g_network_manager.cellular_restart_requested;
        wifi_mode_pending = g_network_manager.wifi_mode_restart_target != LINKG_WIFI_WORK_MODE_UNKNOWN;
        sta_mode_request  = g_network_manager.sta_wifi_mode_request;

        if (!wifi_mode_pending)
        {
            g_network_manager.wifi_restart_requested = false;
        }

        g_network_manager.cellular_restart_requested = false;

        pthread_mutex_unlock(&g_network.lock);

        wifi_mode_ready = false;
        wifi_deferred   = false;

        if (wifi_mode_pending)
        {
            wifi_mode_ready = _linkg_network_manager_prepare_wifi_mode_restart();
            wifi_deferred   = !wifi_mode_ready;
            wifi_restart    = wifi_mode_ready;

            if (wifi_mode_ready)
            {
                pthread_mutex_lock(&g_network.lock);

                g_network_manager.wifi_restart_requested = false;

                pthread_mutex_unlock(&g_network.lock);
            }
        }

        sta_mode_ready = false;

        if (sta_mode_request.mode != LINKG_WIFI_WORK_MODE_UNKNOWN &&
            !task_active &&
            !g_network_manager.task_fault)
        {
            sta_mode_ready = _linkg_network_manager_prepare_sta_wifi_mode_restart(&sta_mode_request);

            if (sta_mode_ready)
            {
                wifi_restart = true;
            }
        }

        health_restart = !wifi_deferred && !task_active && !wifi_restart &&
                 wifi_enabled && !g_network_manager.task_fault &&
                 linkg_wifi_ap_recovery_required();

        health_transaction = false;

        if (health_restart && linkg_config_transaction_begin() == 0)
        {
            health_transaction = true;

            pthread_mutex_lock(&g_network.lock);

            if (g_network_manager.wifi_mode_restart_target != LINKG_WIFI_WORK_MODE_UNKNOWN)
            {
                wifi_deferred = true;
            }
            else
            {
                wifi_restart = true;
            }

            pthread_mutex_unlock(&g_network.lock);

            if (wifi_restart)
            {
                LINKG_LOG_WARN("NETWORK: AP service unhealthy, requesting Wi-Fi maintenance restart");
            }
        }

        processed = true;
        if (task_active)
        {
            _linkg_network_manager_process_task();
        }
        else if (!wifi_deferred && !g_network_manager.task_fault)
        {
            processed = _linkg_network_manager_process_worker(&g_network.wifi_worker, wifi_enabled, wifi_restart, LINKG_LINK_ACCESS_WIFI);
            if (processed)
            {
                _linkg_network_manager_maintenance_finish(&g_network.wifi_worker, LINKG_LINK_ACCESS_WIFI, wifi_enabled);
            }
        }
        if (health_transaction)
        {
            linkg_config_transaction_end();
        }

        /**
         * 旧Owner尚未回收时，保留未完成的Wi-Fi重启请求。
         * 不覆盖处理期间新到达的请求。
         */
        if (wifi_mode_ready ||
            sta_mode_request.mode != LINKG_WIFI_WORK_MODE_UNKNOWN ||
            (!processed && wifi_restart))
        {
            pthread_mutex_lock(&g_network.lock);

            if (wifi_mode_ready)
            {
                // AP模式通知已消费，Owner回收重试不再重复通知。
                g_network_manager.wifi_mode_restart_target   = LINKG_WIFI_WORK_MODE_UNKNOWN;
                g_network_manager.wifi_mode_restart_ready_at = 0U;
            }

            if (sta_mode_request.mode != LINKG_WIFI_WORK_MODE_UNKNOWN &&
                g_network_manager.sta_wifi_mode_request.peer_node_id == sta_mode_request.peer_node_id &&
                g_network_manager.sta_wifi_mode_request.peer_generation == sta_mode_request.peer_generation &&
                g_network_manager.sta_wifi_mode_request.message_id == sta_mode_request.message_id)
            {
                // 仅清除本轮已经处理的STA请求，保留处理期间到达的新通知。
                memset(&g_network_manager.sta_wifi_mode_request,
                    0,
                    sizeof(g_network_manager.sta_wifi_mode_request));
            }

            if (!processed && wifi_restart)
            {
                g_network_manager.wifi_restart_requested = true;
            }

            pthread_mutex_unlock(&g_network.lock);
        }

        if (wifi_mode_ready || sta_mode_ready)
        {
            linkg_config_transaction_end();
        }
        if (!linkg_thread_is_running(thread))
        {
            break;
        }

        if (!cell_task_active && !cell_recovering && !cell_task_fault &&
            cellular_enabled && !cellular_restart)
        {
            cellular_restart = _linkg_network_cellular_device_returned();
        }

        processed = true;
        if (cell_task_active)
        {
            _linkg_network_manager_process_cell_task(cellular_restart);
        }
        else if (cell_recovering)
        {
            _linkg_network_manager_process_cell_recovery();
        }
        else if (!cell_task_fault)
        {
            processed = _linkg_network_manager_process_worker(&g_network.cellular_worker, cellular_enabled, cellular_restart, LINKG_LINK_ACCESS_CELLULAR);
            if (processed)
            {
                _linkg_network_manager_maintenance_finish(&g_network.cellular_worker, LINKG_LINK_ACCESS_CELLULAR, cellular_enabled);
            }
        }
        /**_linkg_network_worker_stop
         * 旧Owner尚未回收时，保留未完成的Cellular重启请求。
         */
        if (!processed && cellular_restart)
        {
            pthread_mutex_lock(&g_network.lock);

            g_network_manager.cellular_restart_requested = true;

            pthread_mutex_unlock(&g_network.lock);
        }

        if (!linkg_thread_is_running(thread))
        {
            break;
        }

        if (!cell_task_active && !cell_recovering)
        {
            _linkg_network_manager_sync_cellular_discovery(cellular_enabled && !cell_task_fault);
        }

        ret = _linkg_network_manager_wait(thread);
        if (ret != 0)
        {
            first_error = ret;

            LINKG_LOG_WARN("network manager wait failed, error=%d", ret);

            break;
        }
    }

    /**
     * Manager退出前必须回收两个Owner。
     * 不能在Owner仍访问Network上下文时释放公共资源。
     */
    if (g_network_manager.task_phase != LINKG_NETWORK_TASK_IDLE)
    {
        ret = g_network_manager.task_thread.initialized ? linkg_thread_stop(&g_network_manager.task_thread) : 0;
        _linkg_network_manager_record_error(&first_error, ret);
        if (ret == 0)
        {
            if (!g_network_manager.task_released && g_network_manager.task_phase == LINKG_NETWORK_TASK_RUNNING)
            {
                _linkg_network_manager_record_error(&first_error, -EBUSY);
            }
            _linkg_network_task_finish(-ECANCELED, -ESHUTDOWN);
        }
    }

    if (g_network_manager.cell_task_phase != LINKG_NETWORK_TASK_IDLE)
    {
        ret = g_network_manager.cell_task_thread.initialized ? linkg_thread_stop(&g_network_manager.cell_task_thread) : 0;
        _linkg_network_manager_record_error(&first_error, ret);
        if (ret == 0)
        {
            if (!g_network_manager.cell_task_released && g_network_manager.cell_task_phase == LINKG_NETWORK_TASK_RUNNING)
            {
                _linkg_network_manager_record_error(&first_error, -EBUSY);
            }
            _linkg_network_cell_task_finish(-ECANCELED, -ESHUTDOWN);
        }
    }

    if (g_network_manager.cell_recovery_requested && g_network_manager.cell_task_thread.initialized)
    {
        ret = linkg_thread_stop(&g_network_manager.cell_task_thread);
        _linkg_network_manager_record_error(&first_error, ret);
        if (ret == 0)
        {
            linkg_thread_deinit(&g_network_manager.cell_task_thread);
        }
    }

    ret = _linkg_network_worker_stop(&g_network.cellular_worker);
    _linkg_network_manager_record_error(&first_error, ret);

    ret = _linkg_network_worker_stop(&g_network.wifi_worker);
    _linkg_network_manager_record_error(&first_error, ret);

    _linkg_network_manager_maintenance_end(&g_network.cellular_worker, LINKG_LINK_ACCESS_CELLULAR, "manager_shutdown");

    _linkg_network_manager_maintenance_end(&g_network.wifi_worker, LINKG_LINK_ACCESS_WIFI, "manager_shutdown");

    pthread_mutex_lock(&g_network.lock);

    g_network_manager.shutdown_result = first_error;

    if (first_error != 0 &&
        (g_network.state == LINKG_NETWORK_STATE_RUNNING ||
         g_network.state == LINKG_NETWORK_STATE_STARTING))
    {
        g_network.state = LINKG_NETWORK_STATE_FAILED;
    }

    pthread_mutex_unlock(&g_network.lock);
}

/****************************** 生命周期 ******************************/

/**
 * @brief 初始化Network Manager及两个Owner线程对象。
 *
 * 不执行Wi-Fi或Cellular模块的耗时初始化。
 */
int _linkg_network_manager_init(void)
{
    int ret;

    if (g_network.manager_thread.initialized)
    {
        return -EALREADY;
    }

    memset(&g_network_manager, 0, sizeof(g_network_manager));

    ret = _linkg_network_worker_init(&g_network.wifi_worker,
                                     LINKG_NETWORK_WIFI_THREAD_NAME,
                                     _linkg_network_wifi_init,
                                     _linkg_network_wifi_start,
                                     _linkg_network_wifi_run,
                                     _linkg_network_wifi_stop,
                                     _linkg_network_wifi_deinit);
    if (ret != 0)
    {
        return ret;
    }

    ret = _linkg_network_worker_init(&g_network.cellular_worker,
                                     LINKG_NETWORK_CELLULAR_THREAD_NAME,
                                     _linkg_network_cellular_init,
                                     _linkg_network_cellular_start,
                                     _linkg_network_cellular_run,
                                     _linkg_network_cellular_stop,
                                     _linkg_network_cellular_deinit);
    if (ret != 0)
    {
        (void)_linkg_network_worker_deinit(&g_network.wifi_worker);
        return ret;
    }

    ret = linkg_thread_init(&g_network.manager_thread, LINKG_NETWORK_MANAGER_THREAD_NAME, _linkg_network_manager_thread, NULL);
    if (ret != 0)
    {
        (void)_linkg_network_worker_deinit(&g_network.cellular_worker);
        (void)_linkg_network_worker_deinit(&g_network.wifi_worker);
        return ret;
    }

    return 0;
}

/**
 * @brief 启动Network长期管理线程。
 *
 * 不等待Wi-Fi、Cellular初始化或启动。
 */
int _linkg_network_manager_start(void)
{
    int ret;

    if (!g_network.manager_thread.initialized)
    {
        return -ENODEV;
    }

    if (linkg_thread_is_started(&g_network.manager_thread))
    {
        return -EALREADY;
    }

    /**
     * Network重新Start时，两个Owner重新获得首次启动机会。
     */
    pthread_mutex_lock(&g_network.lock);

    memset(&g_network_manager, 0, sizeof(g_network_manager));
    g_network_manager.cell_recovery_requested = true;

    g_network.wifi_worker.start_attempted     = false;
    g_network.cellular_worker.start_attempted = false;

    pthread_mutex_unlock(&g_network.lock);

    ret = linkg_thread_start(&g_network.manager_thread);

    return ret;
}

/**
 * @brief 停止Manager并等待两个Owner完成清理。
 */
int _linkg_network_manager_stop(void)
{
    int ret;

    if (!g_network.manager_thread.initialized)
    {
        return 0;
    }

    if (!linkg_thread_is_started(&g_network.manager_thread))
    {
        return (g_network_manager.task_fault || g_network_manager.cell_task_fault) ? -EBUSY : 0;
    }

    ret = linkg_thread_stop(&g_network.manager_thread);
    if (ret != 0)
    {
        return ret;
    }

    pthread_mutex_lock(&g_network.lock);

    ret = (g_network_manager.task_fault || g_network_manager.cell_task_fault) ? -EBUSY : g_network_manager.shutdown_result;

    pthread_mutex_unlock(&g_network.lock);

    return ret;
}

/**
 * @brief 释放Manager及两个Owner线程对象。
 */
int _linkg_network_manager_deinit(void)
{
    int ret;

    ret = _linkg_network_manager_stop();
    if (ret != 0)
    {
        return ret;
    }

    ret = _linkg_network_worker_deinit(&g_network.cellular_worker);
    if (ret != 0)
    {
        return ret;
    }

    ret = _linkg_network_worker_deinit(&g_network.wifi_worker);
    if (ret != 0)
    {
        return ret;
    }

    if (g_network.manager_thread.initialized)
    {
        linkg_thread_deinit(&g_network.manager_thread);
    }

    memset(&g_network_manager, 0, sizeof(g_network_manager));

    return 0;
}

/****************************** 独立重启 ******************************/

/**
 * @brief 请求指定模块独立完整重启。
 *
 * 只提交请求并唤醒Manager，不在调用线程执行模块生命周期。
 */
static int _linkg_network_manager_request_restart(bool wifi)
{
    int ret;

    pthread_mutex_lock(&g_network.lock);

    if (g_network.state != LINKG_NETWORK_STATE_RUNNING ||
        !linkg_thread_is_started(&g_network.manager_thread) ||
        !linkg_thread_is_running(&g_network.manager_thread))
    {
        pthread_mutex_unlock(&g_network.lock);
        return -ESHUTDOWN;
    }

    if ((wifi && (g_network_manager.task_fault || g_network_manager.task_phase != LINKG_NETWORK_TASK_IDLE)) ||
        (!wifi && (g_network_manager.cell_task_fault || g_network_manager.cell_task_phase != LINKG_NETWORK_TASK_IDLE)))
    {
        pthread_mutex_unlock(&g_network.lock);
        return -EBUSY;
    }

    if (wifi)
    {
        g_network_manager.wifi_restart_requested = true;
    }
    else
    {
        g_network_manager.cellular_restart_requested = true;
    }

    pthread_mutex_unlock(&g_network.lock);

    ret = linkg_thread_wakeup(&g_network.manager_thread);

    return ret;
}

/**
 * @brief 请求Wi-Fi独立重启。
 */
int _linkg_network_manager_request_wifi_restart(void)
{
    return _linkg_network_manager_request_restart(true);
}

/**
 * @brief 提交AP工作模式通知及完整重启请求。
 *
 * 调用方必须持有配置事务，并已完成新Wi-Fi配置更新。
 */
int _linkg_network_manager_request_wifi_mode_restart(linkg_wifi_work_mode_t mode)
{
    int ret;

    if (mode != LINKG_WIFI_WORK_MODE_NARROW &&
        mode != LINKG_WIFI_WORK_MODE_WIDE)
    {
        return -EINVAL;
    }

    pthread_mutex_lock(&g_network.lock);

    if (g_network.state != LINKG_NETWORK_STATE_RUNNING ||
        !linkg_thread_is_started(&g_network.manager_thread) ||
        !linkg_thread_is_running(&g_network.manager_thread))
    {
        pthread_mutex_unlock(&g_network.lock);
        return -ESHUTDOWN;
    }

    if (g_network.role != LINKG_DEVICE_ROLE_AP)
    {
        pthread_mutex_unlock(&g_network.lock);
        return -EOPNOTSUPP;
    }

    if (g_network_manager.task_fault ||
        g_network_manager.task_phase != LINKG_NETWORK_TASK_IDLE)
    {
        pthread_mutex_unlock(&g_network.lock);
        return -EBUSY;
    }

    if (g_network.wifi_config.wideband.work_mode != mode)
    {
        pthread_mutex_unlock(&g_network.lock);
        return -EINVAL;
    }

    ret = linkg_thread_wakeup(&g_network.manager_thread);
    if (ret != 0)
    {
        pthread_mutex_unlock(&g_network.lock);
        return ret;
    }

    if (g_network_manager.wifi_mode_restart_target != mode)
    {
        g_network_manager.wifi_mode_restart_target   = mode;
        g_network_manager.wifi_mode_restart_ready_at = 0U;
    }

    g_network_manager.wifi_restart_requested = true;

    pthread_mutex_unlock(&g_network.lock);

    return 0;
}

/**
 * @brief 提交STA工作模式切换请求并唤醒Manager。
 *
 * 由Switch Worker调用，仅保存请求，不执行配置事务。
 */
int _linkg_network_manager_request_sta_wifi_mode(uint8_t peer_node_id, uint32_t peer_generation, uint32_t message_id, linkg_wifi_work_mode_t mode)
{
    int ret;

    if ((mode != LINKG_WIFI_WORK_MODE_NARROW &&
         mode != LINKG_WIFI_WORK_MODE_WIDE) ||
        peer_generation == 0U ||
        message_id == 0U)
    {
        return -EINVAL;
    }

    pthread_mutex_lock(&g_network.lock);

    if (g_network.state != LINKG_NETWORK_STATE_RUNNING ||
        !linkg_thread_is_started(&g_network.manager_thread) ||
        !linkg_thread_is_running(&g_network.manager_thread))
    {
        pthread_mutex_unlock(&g_network.lock);
        return -ESHUTDOWN;
    }

    if (g_network.role != LINKG_DEVICE_ROLE_STA)
    {
        pthread_mutex_unlock(&g_network.lock);
        return -EOPNOTSUPP;
    }

    if (g_network_manager.task_fault ||
        g_network_manager.task_phase != LINKG_NETWORK_TASK_IDLE)
    {
        pthread_mutex_unlock(&g_network.lock);
        return -EBUSY;
    }

    ret = linkg_thread_wakeup(&g_network.manager_thread);
    if (ret != 0)
    {
        pthread_mutex_unlock(&g_network.lock);
        return ret;
    }

    // 尚未处理的旧请求由最新收到的有效通知覆盖。
    g_network_manager.sta_wifi_mode_request.mode            = mode;
    g_network_manager.sta_wifi_mode_request.peer_node_id    = peer_node_id;
    g_network_manager.sta_wifi_mode_request.peer_generation = peer_generation;
    g_network_manager.sta_wifi_mode_request.message_id      = message_id;

    pthread_mutex_unlock(&g_network.lock);

    return 0;
}

/**
 * @brief 请求Cellular独立重启。
 */
int _linkg_network_manager_request_cellular_restart(void)
{
    return _linkg_network_manager_request_restart(false);
}

/****************************** 独占维护接口 ******************************/

/**
 * @brief 提交Wi-Fi独占维护任务，context有效期持续到finish返回。
 *
 * run仅在原Owner完整停止和反初始化后执行，且必须报告资源是否释放。
 * finish在恢复原Owner后调用；恢复成功表示服务启动成功，不表示已经关联对端。
 */
int linkg_network_wifi_task_start(linkg_network_wifi_task_run_t run, linkg_network_wifi_task_finish_t finish, void *context)
{
    if (run == NULL || finish == NULL)
    {
        return -EINVAL;
    }
    if (g_network.state == LINKG_NETWORK_STATE_UNINITIALIZED)
    {
        return -ENODEV;
    }
    pthread_mutex_lock(&g_network.lock);
    if (g_network.state != LINKG_NETWORK_STATE_RUNNING ||
        !linkg_thread_is_running(&g_network.manager_thread))
    {
        pthread_mutex_unlock(&g_network.lock);
        return -ESHUTDOWN;
    }
    if (g_network_manager.task_fault || !g_network.wifi_config.enabled || !g_network.wifi_worker.start_succeeded ||
        !linkg_thread_is_running(&g_network.wifi_worker.thread) ||
        g_network_manager.wifi_restart_requested ||
        g_network_manager.wifi_mode_restart_target != LINKG_WIFI_WORK_MODE_UNKNOWN ||
        g_network_manager.sta_wifi_mode_request.mode != LINKG_WIFI_WORK_MODE_UNKNOWN ||
        g_network_manager.cell_task_phase != LINKG_NETWORK_TASK_IDLE ||
        g_network_manager.task_phase != LINKG_NETWORK_TASK_IDLE)
    {
        pthread_mutex_unlock(&g_network.lock);
        return -EBUSY;
    }
    g_network_manager.task_run = run;
    g_network_manager.task_finish = finish;
    g_network_manager.task_context = context;
    g_network_manager.task_ready_at = linkg_time_elapsed_ms() + 1000U;
    g_network_manager.task_error = 0;
    g_network_manager.task_released = true;
    g_network_manager.task_cancel = false;
    g_network_manager.task_phase = LINKG_NETWORK_TASK_PENDING;
    pthread_mutex_unlock(&g_network.lock);
    (void)linkg_thread_wakeup(&g_network.manager_thread);
    return 0;
}

/**
 * @brief 请求取消独占操作；即使取消仍必须等待资源释放与原服务恢复。
 */
int linkg_network_wifi_task_cancel(void)
{
    if (g_network.state == LINKG_NETWORK_STATE_UNINITIALIZED)
    {
        return -ENODEV;
    }
    pthread_mutex_lock(&g_network.lock);
    if (g_network_manager.task_phase == LINKG_NETWORK_TASK_IDLE)
    {
        pthread_mutex_unlock(&g_network.lock);
        return -ENOENT;
    }
    g_network_manager.task_cancel = true;
    if (g_network_manager.task_phase == LINKG_NETWORK_TASK_RUNNING)
    {
        atomic_store(&g_network_manager.task_thread.running, false);
        (void)linkg_thread_wakeup(&g_network_manager.task_thread);
    }
    pthread_mutex_unlock(&g_network.lock);
    (void)linkg_thread_wakeup(&g_network.manager_thread);
    return 0;
}

/**
 * @brief 查询Wi-Fi是否正处于独占维护事务中。
 */
bool linkg_network_wifi_task_active(void)
{
    bool active;

    if (g_network.state == LINKG_NETWORK_STATE_UNINITIALIZED)
    {
        return false;
    }
    pthread_mutex_lock(&g_network.lock);
    active = g_network_manager.task_phase != LINKG_NETWORK_TASK_IDLE;
    pthread_mutex_unlock(&g_network.lock);
    return active;
}

/**
 * @brief 提交Cellular独占维护任务，context有效期持续到finish返回。
 *
 * run仅在原Owner完整停止和反初始化后执行，且必须报告资源是否释放。
 * finish在恢复原Owner后调用；恢复成功表示服务启动成功，不表示已经驻网。
 */
static int _linkg_network_cellular_task_submit(linkg_network_cellular_task_run_t run, linkg_network_cellular_task_finish_t finish, linkg_network_cellular_task_ready_t ready, bool rf_recovery, void *context)
{
    if (run == NULL || finish == NULL)
    {
        return -EINVAL;
    }
    if (g_network.state == LINKG_NETWORK_STATE_UNINITIALIZED)
    {
        return -ENODEV;
    }
    pthread_mutex_lock(&g_network.lock);
    if (g_network.state != LINKG_NETWORK_STATE_RUNNING ||
        !linkg_thread_is_running(&g_network.manager_thread))
    {
        pthread_mutex_unlock(&g_network.lock);
        return -ESHUTDOWN;
    }
    if (g_network_manager.cell_task_fault && g_network_manager.cell_recovery_retryable)
    {
        g_network_manager.cell_recovery_requested = true;
        pthread_mutex_unlock(&g_network.lock);
        (void)linkg_thread_wakeup(&g_network.manager_thread);
        return -EINPROGRESS;
    }
    if (!g_network_manager.cell_task_ready || g_network_manager.cell_task_fault || g_network_manager.cellular_restart_requested ||
        g_network_manager.task_phase != LINKG_NETWORK_TASK_IDLE ||
        g_network_manager.cell_task_phase != LINKG_NETWORK_TASK_IDLE)
    {
        pthread_mutex_unlock(&g_network.lock);
        return -EBUSY;
    }
    g_network_manager.cell_task_preparing = false;
    g_network_manager.cell_task_restore = g_network.cellular_config.enabled;
    g_network_manager.cell_task_run = run;
    g_network_manager.cell_task_finish = finish;
    g_network_manager.cell_task_ready_check = ready;
    g_network_manager.cell_task_rf_recovery = rf_recovery;
    g_network_manager.cell_task_context = context;
    g_network_manager.cell_task_ready_at = linkg_time_elapsed_ms() + 1000U;
    g_network_manager.cell_task_error = 0;
    g_network_manager.cell_task_released = true;
    g_network_manager.cell_task_cancel = false;
    g_network_manager.cell_task_phase = LINKG_NETWORK_TASK_PENDING;
    pthread_mutex_unlock(&g_network.lock);
    (void)linkg_thread_wakeup(&g_network.manager_thread);
    return 0;
}

/**
 * @brief 提交原有RF独占维护，保留FTM恢复和网络就绪检查。
 */
int linkg_network_cellular_task_start(linkg_network_cellular_task_run_t run, linkg_network_cellular_task_finish_t finish, void *context)
{
    return _linkg_network_cellular_task_submit(run, finish, linkg_rf_test_restore_ready, true, context);
}

/**
 * @brief 提交通用蜂窝维护，按调用方检查恢复；NULL仅等待Owner启动。
 *
 * 通用任务未释放资源时禁止以RF恢复逻辑解除故障。
 */
int linkg_network_cellular_task_start_ex(linkg_network_cellular_task_run_t run, linkg_network_cellular_task_finish_t finish, linkg_network_cellular_task_ready_t ready, void *context)
{
    return _linkg_network_cellular_task_submit(run, finish, ready, false, context);
}

/**
 * @brief 请求取消独占操作；即使取消仍必须等待资源释放与原服务恢复。
 */
int linkg_network_cellular_task_cancel(void)
{
    if (g_network.state == LINKG_NETWORK_STATE_UNINITIALIZED)
    {
        return -ENODEV;
    }
    pthread_mutex_lock(&g_network.lock);
    if (g_network_manager.cell_task_phase == LINKG_NETWORK_TASK_IDLE)
    {
        pthread_mutex_unlock(&g_network.lock);
        return -ENOENT;
    }
    g_network_manager.cell_task_cancel = true;
    if (g_network_manager.cell_task_phase == LINKG_NETWORK_TASK_RUNNING)
    {
        atomic_store(&g_network_manager.cell_task_thread.running, false);
        (void)linkg_thread_wakeup(&g_network_manager.cell_task_thread);
    }
    pthread_mutex_unlock(&g_network.lock);
    (void)linkg_thread_wakeup(&g_network.manager_thread);
    return 0;
}

/**
 * @brief 查询Cellular是否正处于独占维护事务中。
 */
bool linkg_network_cellular_task_active(void)
{
    bool active;

    if (g_network.state == LINKG_NETWORK_STATE_UNINITIALIZED)
    {
        return false;
    }
    pthread_mutex_lock(&g_network.lock);
    active = g_network_manager.cell_task_phase != LINKG_NETWORK_TASK_IDLE;
    pthread_mutex_unlock(&g_network.lock);
    return active;
}
