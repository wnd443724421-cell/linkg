/**
 * @file at_adb.c
 * @brief LinkG AT临时ADB维护生命周期
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-10
 */

#include "at_internal.h"

#include <errno.h>
#include <stdint.h>

#include "linkg_log.h"
#include "linkg_os.h"
#include "linkg_platform_config.h"
#include "linkg_time.h"

/****************************** 模块常量 ******************************/

#define LINKG_AT_ADB_TIMEOUT_US       3600000000ULL // 单次维护有效期，60分钟
#define LINKG_AT_ADB_POLL_MS          1000          // 维护期间检查周期，单位毫秒
#define LINKG_AT_ADB_RETRY_US         5000000ULL    // 关闭失败重试间隔，5秒
#define LINKG_AT_ADB_STATUS_TRIES     10U           // 状态确认次数
#define LINKG_AT_ADB_STATUS_DELAY_MS  100U          // 状态确认间隔，单位毫秒

/****************************** 内部类型 ******************************/

typedef struct
{
    uint64_t deadline_us; // 维护截止时间，不因重复开启而延长
    uint64_t retry_us;    // 下次关闭重试时间
    bool     managed;     // AT已接管本次ADB维护服务
    bool     stopping;    // 正在关闭，不再允许开启
} linkg_at_adb_context_t;

/****************************** 全局上下文 ******************************/

// 运行期间仅由AT服务线程访问，线程回收后由生命周期接口接管。
static linkg_at_adb_context_t g_at_adb;

/****************************** 内部辅助 ******************************/

/**
 * @brief 有界等待adbd实际进程状态与目标状态一致。
 */
static int _linkg_at_adb_wait_state(bool enable)
{
    unsigned int index;
    bool         running;
    int          ret;

    for (index = 0U; index < LINKG_AT_ADB_STATUS_TRIES; index++)
    {
        ret = linkg_os_get_adb_running(&running);
        if (ret != 0)
        {
            return ret;
        }

        if (running == enable)
        {
            return 0;
        }

        if (index + 1U < LINKG_AT_ADB_STATUS_TRIES)
        {
            ret = linkg_time_sleep_ms(LINKG_AT_ADB_STATUS_DELAY_MS);
            if (ret != 0)
            {
                return ret;
            }
        }
    }

    return -ETIMEDOUT;
}

/**
 * @brief 关闭ADB并确认进程退出，失败时保留待清理状态。
 */
static int _linkg_at_adb_close(void)
{
    int startup_ret;
    int ret;

    g_at_adb.managed  = true;
    g_at_adb.stopping = true;

    startup_ret = 0;

    if (LINKG_PLATFORM_ADB_ENABLE == 0U)
    {
        startup_ret = linkg_os_set_adb_autostart(false);
    }

    // 自启动策略设置失败时仍然尝试停止当前服务。
    ret = linkg_os_set_adb_enable(false);
    if (ret == 0)
    {
        ret = _linkg_at_adb_wait_state(false);
    }

    if (ret == 0)
    {
        ret = startup_ret;
    }

    if (ret != 0)
    {
        g_at_adb.retry_us = linkg_time_monotonic_us() + LINKG_AT_ADB_RETRY_US;

        LINKG_LOG_WARN("AT: ADB maintenance cleanup pending, error=%d", ret);

        return ret;
    }

    g_at_adb = (linkg_at_adb_context_t){0};

    LINKG_LOG_INFO("AT: ADB maintenance closed");

    return 0;
}

/****************************** 维护控制 ******************************/

/**
 * @brief 正式版本启动时检查ADB关闭策略，失败交由服务线程重试。
 */
void _linkg_at_adb_prepare(void)
{
    bool running;
    int  ret;

    if (LINKG_PLATFORM_ADB_ENABLE != 0U)
    {
        return;
    }

    ret = linkg_os_set_adb_autostart(false);
    if (ret != 0 ||
        linkg_os_get_adb_running(&running) != 0 ||
        running)
    {
        (void)_linkg_at_adb_close();
    }
}

/**
 * @brief 开启或关闭临时ADB，重复开启不延长原有期限。
 */
int _linkg_at_adb_set(bool enable)
{
    uint64_t now_us;
    bool     running;
    int      ret;

    if (!enable)
    {
        if (!g_at_adb.managed &&
            linkg_os_get_adb_running(&running) == 0 &&
            !running)
        {
            return 0;
        }

        return _linkg_at_adb_close();
    }

    now_us = linkg_time_monotonic_us();
    if (now_us == 0U)
    {
        return -EIO;
    }

    if (g_at_adb.managed)
    {
        if (g_at_adb.stopping || now_us >= g_at_adb.deadline_us)
        {
            return -EBUSY;
        }

        ret = _linkg_at_adb_wait_state(true);

        now_us = linkg_time_monotonic_us();
        if (ret == 0 &&
            (now_us == 0U || now_us >= g_at_adb.deadline_us))
        {
            ret = -ETIMEDOUT;
        }

        if (ret != 0)
        {
            (void)_linkg_at_adb_close();
        }

        return ret;
    }

    // 正式版本临时开启前确保ADB不会开机自启动。
    if (LINKG_PLATFORM_ADB_ENABLE == 0U)
    {
        ret = linkg_os_set_adb_autostart(false);
        if (ret != 0)
        {
            (void)_linkg_at_adb_close();
            return ret;
        }
    }

    // 启动失败也必须尝试清理可能已经启动的服务。
    g_at_adb.managed     = true;
    g_at_adb.deadline_us = now_us + LINKG_AT_ADB_TIMEOUT_US;

    ret = linkg_os_set_adb_enable(true);
    if (ret == 0)
    {
        ret = _linkg_at_adb_wait_state(true);
    }

    now_us = linkg_time_monotonic_us();
    if (ret == 0 &&
        (now_us == 0U || now_us >= g_at_adb.deadline_us))
    {
        ret = -ETIMEDOUT;
    }

    if (ret != 0)
    {
        (void)_linkg_at_adb_close();
        return ret;
    }

    LINKG_LOG_INFO("AT: ADB maintenance opened");

    return 0;
}

/**
 * @brief 查询实际adbd进程状态。
 */
int _linkg_at_adb_get(bool *running)
{
    return linkg_os_get_adb_running(running);
}

/**
 * @brief 无维护任务时无限等待，有任务时检查维护期限。
 */
int _linkg_at_adb_poll_timeout(void)
{
    return g_at_adb.managed ? LINKG_AT_ADB_POLL_MS : -1;
}

/**
 * @brief 检查ADB超时和待清理任务，不创建额外线程。
 */
void _linkg_at_adb_tick(void)
{
    uint64_t now_us;

    if (!g_at_adb.managed)
    {
        return;
    }

    now_us = linkg_time_monotonic_us();

    if (now_us != 0U)
    {
        if (g_at_adb.stopping && now_us < g_at_adb.retry_us)
        {
            return;
        }

        if (!g_at_adb.stopping && now_us < g_at_adb.deadline_us)
        {
            return;
        }
    }

    (void)_linkg_at_adb_close();
}

/**
 * @brief 在AT服务退出时回收本模块开启的ADB服务。
 */
int _linkg_at_adb_shutdown(void)
{
    if (!g_at_adb.managed)
    {
        return 0;
    }

    return _linkg_at_adb_close();
}
