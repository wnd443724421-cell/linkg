/**
 * @file test_network_rf.c
 * @brief RG255 FTM命令及独占诊断清理逻辑测试
 */

#define _POSIX_C_SOURCE 200809L // POSIX接口

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "linkg_cellular.h"
#include "linkg_network_task.h"
#include "linkg_rf_test.h"
#include "linkg_time.h"

#include "at_channel.h"
#include "rg255_at_device.h"
#include "rg255_cmd.h"
#include "rg255_rf.h"

typedef struct
{
    const char *command;  // 预期AT指令
    int         result;   // 通道返回值
    const char *response; // 模拟AT回包
} rf_test_reply_t;

struct at_channel
{
    bool started; // 模拟串口是否已启动
};

static at_channel_t g_test_channel;
static bool g_test_network_ready = true;
static bool g_test_device_present = true;
static const rf_test_reply_t *g_test_replies;
static size_t g_test_reply_count;
static size_t g_test_reply_index;
static char g_test_dir[] = "/tmp/linkg-rf-test-XXXXXX";
static char g_test_marker[128];
static char g_test_legacy_marker[128];
static uint64_t g_test_now_ms;
static bool g_test_running;
static bool g_test_cancel_on_wait;
static bool g_test_cancel_on_entry_wait;
static uint64_t g_test_mode_zero_ms;
static unsigned int g_test_close_failures;
static unsigned int g_test_destroy_failures;
static unsigned int g_test_restarts;
static linkg_network_cellular_task_run_t g_test_run;
static linkg_network_cellular_task_finish_t g_test_finish;
static void *g_test_context;

int __real_open(const char *path, int flags, ...);
int __real_access(const char *path, int mode);
int __real_unlink(const char *path);

/**
 * @brief 把生产标记路径映射到隔离测试目录。
 */
static const char *_test_path(const char *path)
{
    if (strcmp(path, "/app") == 0)
    {
        return g_test_dir;
    }
    if (strcmp(path, "/app/.linkg-rf-pending") == 0)
    {
        return g_test_marker;
    }
    assert(strcmp(path, "/tmp/linkg-rf-pending") == 0);
    return g_test_legacy_marker;
}

/**
 * @brief 在临时目录执行标记打开。
 */
int __wrap_open(const char *path, int flags, ...)
{
    if (flags & O_CREAT)
    {
        va_list args;
        int     mode;

        va_start(args, flags);
        mode = va_arg(args, int);
        va_end(args);
        return __real_open(_test_path(path), flags, mode);
    }
    return __real_open(_test_path(path), flags);
}

/**
 * @brief 在临时目录执行标记查询。
 */
int __wrap_access(const char *path, int mode)
{
    return __real_access(_test_path(path), mode);
}

/**
 * @brief 在临时目录执行标记删除。
 */
int __wrap_unlink(const char *path)
{
    return __real_unlink(_test_path(path));
}

int linkg_cellular_get_status(linkg_cellular_status_snapshot_t *snapshot)
{
    memset(snapshot, 0, sizeof(*snapshot));
    if (!g_test_network_ready)
    {
        return -ENODEV;
    }
    snapshot->local.sim_state = LINKG_CELLULAR_SIM_STATE_READY;
    snapshot->network.registration = LINKG_CELLULAR_REGISTRATION_STATE_REGISTERED;
    snapshot->data.pdp_valid = true;
    snapshot->data.pdp_active = true;
    snapshot->data.ipv4_valid = true;
    snapshot->data.global_ipv6_valid = true;
    return 0;
}

int linkg_cellular_get_internet_available(linkg_cellular_available_type_t type, bool *available)
{
    (void)type;
    *available = g_test_network_ready;
    return 0;
}

/**
 * @brief 模拟AT接口已重枚举到新的tty编号。
 */
int rg255_at_device_find(char *device, size_t size)
{
    if (!g_test_device_present)
    {
        device[0] = '\0';
        return -ENODEV;
    }
    assert(size > strlen("/dev/ttyUSB7"));
    strcpy(device, "/dev/ttyUSB7");
    return 0;
}

/**
 * @brief 验证诊断使用独占串口。
 */
at_channel_t *at_channel_create(const char *device, const uart_config_t *config)
{
    assert(strcmp(device, "/dev/ttyUSB7") == 0 && config->exclusive);
    assert(!g_test_channel.started);
    return &g_test_channel;
}

/**
 * @brief 模拟AT接收线程启动。
 */
int at_channel_start(at_channel_t *channel)
{
    channel->started = true;
    return 0;
}

/**
 * @brief 模拟AT线程停止或暂时无法停止。
 */
int at_channel_stop(at_channel_t *channel)
{
    if (g_test_close_failures != 0U)
    {
        g_test_close_failures--;
        return -EBUSY;
    }
    channel->started = false;
    return 0;
}

/**
 * @brief 确认通道只在停机后销毁。
 */
int at_channel_destroy(at_channel_t *channel)
{
    assert(!channel->started);
    if (g_test_destroy_failures != 0U)
    {
        g_test_destroy_failures--;
        return -EBUSY;
    }

    return 0;
}

/**
 * @brief 模拟AT返回并校验完整命令序列。
 */
int at_channel_exec(at_channel_t *channel, const char *command, const at_command_config_t *config, char *response, int size)
{
    const rf_test_reply_t *reply;

    assert(channel->started && config->timeout_ms > 0);
    assert(g_test_reply_index < g_test_reply_count);
    reply = &g_test_replies[g_test_reply_index++];
    assert(strcmp(command, reply->command) == 0);
    if (strcmp(command, "AT+QRFTESTMODE?") == 0)
    {
        assert(config->timeout_ms >= 10000 && strcmp(config->expect_prefix, "+QRFTESTMODE:") == 0);
        if (reply->result == 0 && strcmp(reply->response, "+QRFTESTMODE: 0") == 0)
        {
            g_test_mode_zero_ms = g_test_now_ms;
        }
    }
    if (strcmp(command, "AT+QRFTESTMODE=1") == 0)
    {
        assert(config->timeout_ms >= 10000);
        assert(g_test_now_ms - g_test_mode_zero_ms >= 3000U);
    }
    if (strcmp(command, "AT+QRFTESTMODE=0") == 0)
    {
        assert(config->timeout_ms >= 10000);
    }
    if (strncmp(command, "AT+QRFTEST=", 11) == 0)
    {
        assert(config->timeout_ms >= 300);
    }
    if (strncmp(command, "AT+QRFTEST=", 11) == 0 || strcmp(command, "AT+QRFTESTMODE=1") == 0)
    {
        assert(__real_access(g_test_marker, F_OK) == 0);
    }
    assert(response != NULL && size > 0);
    snprintf(response, (size_t)size, "%s", reply->response);
    return reply->result;
}

/**
 * @brief 模拟普通AT可用。
 */
int rg255_cmd_test(at_channel_t *channel)
{
    assert(channel->started);
    return 0;
}

/**
 * @brief 模拟模组重启被拒绝。
 */
int rg255_cmd_restart(at_channel_t *channel)
{
    assert(channel->started);
    g_test_restarts++;
    return -EREMOTEIO;
}

/**
 * @brief 以虚拟时钟执行10秒窗口测试。
 */
uint64_t linkg_time_elapsed_ms(void)
{
    return g_test_now_ms;
}

/**
 * @brief 推进虚拟时钟并按需注入强发期间取消。
 */
int linkg_time_sleep_ms(uint32_t milliseconds)
{
    g_test_now_ms += milliseconds;
    if (milliseconds == 100U && (g_test_cancel_on_entry_wait ||
        (g_test_cancel_on_wait && g_test_reply_index != 0U &&
         strstr(g_test_replies[g_test_reply_index - 1U].command, ",\"on\",") != NULL)))
    {
        g_test_running = false;
    }
    return 0;
}

/**
 * @brief 返回模拟任务取消状态。
 */
bool linkg_thread_is_running(const linkg_thread_t *thread)
{
    assert(thread != NULL);
    return g_test_running;
}

/**
 * @brief 模拟Manager接收独占任务。
 */
int linkg_network_cellular_task_start(linkg_network_cellular_task_run_t run, linkg_network_cellular_task_finish_t finish, void *context)
{
    g_test_run = run;
    g_test_finish = finish;
    g_test_context = context;
    return 0;
}

/**
 * @brief 提供未使用的取消入口替身。
 */
int linkg_network_cellular_task_cancel(void)
{
    return -ENOSYS;
}

/**
 * @brief 模拟独占任务及原Owner恢复后的完成通知。
 */
static void _test_complete_job(void)
{
    linkg_thread_t thread = {0};
    bool           released = false;
    int            ret;

    ret = g_test_run(&thread, g_test_context, &released);
    g_test_finish(g_test_context, ret, 0, released);
}

/**
 * @brief 设置一组模拟模组响应。
 */
static void _test_replies(const rf_test_reply_t *replies, size_t count)
{
    g_test_replies = replies;
    g_test_reply_count = count;
    g_test_reply_index = 0U;
}

/**
 * @brief 获取模拟任务并校验测试结果与清理结果各自保留。
 */
static void _test_run(int test_error, int cleanup_error, bool released, bool tx_confirmed, uint64_t elapsed_ms)
{
    const linkg_rf_params_t params = {2, 41, 3, 2593005, 10};
    linkg_rf_status_t       status;
    uint32_t               job_id;

    assert(linkg_rf_test_start(&params, &job_id) == 0);
    assert(job_id != 0U);
    _test_complete_job();
    linkg_rf_test_get(&status);
    assert(status.channel == 518601U && status.actual_khz == 2593005U);
    assert(status.test_error == test_error && status.cleanup_error == cleanup_error);
    assert(status.recovery_blocked == !released && status.tx_confirmed == tx_confirmed);
    assert(status.elapsed_ms == elapsed_ms && !status.active);
    assert(g_test_reply_index == g_test_reply_count);
}

/**
 * @brief 固定CN型号频段集合并校验新增频段、带宽上限和边缘信道。
 */
static void _test_cn_profile(void)
{
    static const uint32_t lte_bands[] = {1, 3, 5, 8, 34, 38, 39, 40, 41};
    static const uint32_t nr_bands[] = {1, 3, 5, 8, 28, 40, 41, 78, 79};
    static const uint32_t lte_widths[] = {0x3c, 0x3f, 0x0f, 0x0f, 0x1c, 0x3c, 0x3c, 0x3c, 0x3c};
    static const uint32_t nr_widths[] = {0x3c, 0x3c, 0x3c, 0x3c, 0x3c, 0x3c, 0x38, 0x38, 0x28};
    static const struct
    {
        linkg_rf_params_t params;
        uint32_t          channel;
        uint32_t          frequency;
    } examples[] =
    {
        {{1, 34, 3, 2017500, 10}, 36275, 2017500},
        {{1, 38, 3, 2595000, 10}, 38000, 2595000},
        {{2,  3, 3, 1747500, 10}, 349500, 1747500},
        {{2,  5, 3,  836500, 10}, 167300,  836500},
        {{2,  8, 3,  897500, 10}, 179500,  897500},
        {{2, 40, 3, 2350000, 10}, 470000, 2350000},
        {{2, 79, 5, 4800000, 10}, 720000, 4800000}
    };
    const linkg_rf_band_t *bands;
    linkg_rf_params_t     params;
    size_t                count;
    uint32_t              channel;
    uint32_t              actual;
    uint32_t              width;

    bands = linkg_rf_test_bands(&count);
    assert(count == 18U);
    for (size_t index = 0U; index < count; index++)
    {
        const linkg_rf_band_t *band = &bands[index];
        size_t position = index % 9U;

        assert(band->rat == (index < 9U ? 1U : 2U));
        assert(band->band == (index < 9U ? lte_bands[position] : nr_bands[position]));
        assert(band->bandwidth_mask == (index < 9U ? lte_widths[position] : nr_widths[position]));
        params = (linkg_rf_params_t){band->rat, band->band, 0U, band->default_khz, 10U};
        for (uint32_t code = 0U; code <= 10U; code++)
        {
            params.bandwidth_code = code;
            params.frequency_khz = band->default_khz;
            if ((band->bandwidth_mask & (1U << code)) == 0U)
            {
                assert(linkg_rf_test_resolve(&params, &channel, &actual) == -EINVAL);
                continue;
            }

            width = linkg_rf_test_bandwidth_khz(code);
            assert(width > 0U && width <= 20000U);
            assert(linkg_rf_test_resolve(&params, &channel, &actual) == 0);
            for (unsigned int edge = 0U; edge < 2U; edge++)
            {
                params.frequency_khz = edge == 0U ? band->low_khz + width / 2U : band->high_khz - width / 2U;
                assert(linkg_rf_test_resolve(&params, &channel, &actual) == 0);
                assert(channel >= band->first_channel && channel <= band->last_channel);
                assert((channel - band->first_channel) % band->channel_step == 0U);
                assert(actual >= band->low_khz + width / 2U && actual <= band->high_khz - width / 2U);
                params.frequency_khz = edge == 0U ? band->low_khz + width / 2U - 1U : band->high_khz - width / 2U + 1U;
                assert(linkg_rf_test_resolve(&params, &channel, &actual) == -EINVAL);
            }
        }
    }

    for (size_t index = 0U; index < sizeof(examples) / sizeof(examples[0]); index++)
    {
        assert(linkg_rf_test_resolve(&examples[index].params, &channel, &actual) == 0);
        assert(channel == examples[index].channel && actual == examples[index].frequency);
    }

    params = (linkg_rf_params_t){1, 28, 3, 725500, 10};
    assert(linkg_rf_test_resolve(&params, &channel, &actual) == -EINVAL);
    params = (linkg_rf_params_t){2, 77, 3, 3500000, 10};
    assert(linkg_rf_test_resolve(&params, &channel, &actual) == -EINVAL);
    params = (linkg_rf_params_t){2, 79, 4, 4800000, 10};
    assert(linkg_rf_test_resolve(&params, &channel, &actual) == -EINVAL);
}

/**
 * @brief 验证正常到期、超时收尾、错误分离和遗留标记恢复。
 */
int main(void)
{
    static const rf_test_reply_t success[] =
    {
        {"AT+QRFTESTMODE?", 0, "+QRFTESTMODE: 0"},
        {"AT+QRFTESTMODE=1", 0, ""},
        {"AT+QRFTESTMODE?", 0, "+QRFTESTMODE: 0"},
        {"AT+QRFTESTMODE?", 0, "+QRFTESTMODE: 1"},
        {"AT+QRFTEST=\"NR5G n41\",518601,\"on\",200,1", 0, ""},
        {"AT+QRFTEST=\"NR5G n41\",518601,\"off\",200,1", 0, ""},
        {"AT+QRFTESTMODE=0", 0, ""},
        {"AT+QRFTESTMODE?", 0, "+QRFTESTMODE: 0"}
    };
    static const rf_test_reply_t timeout[] =
    {
        {"AT+QRFTESTMODE?", 0, "+QRFTESTMODE: 0"},
        {"AT+QRFTESTMODE=1", 0, ""},
        {"AT+QRFTESTMODE?", 0, "+QRFTESTMODE: 1"},
        {"AT+QRFTEST=\"NR5G n41\",518601,\"on\",200,1", -ETIMEDOUT, ""},
        {"AT+QRFTEST=\"NR5G n41\",518601,\"off\",200,1", -EAGAIN, ""},
        {"AT+QRFTEST=\"NR5G n41\",518601,\"off\",200,1", -EREMOTEIO, "+CME ERROR: 3"},
        {"AT+QRFTESTMODE=0", 0, ""},
        {"AT+QRFTESTMODE?", 0, "+QRFTESTMODE: 0"}
    };
    static const rf_test_reply_t failed_mode[] =
    {
        {"AT+QRFTESTMODE?", -EREMOTEIO, "ERROR"}
    };
    static const rf_test_reply_t failed_exit[] =
    {
        {"AT+QRFTESTMODE?", 0, "+QRFTESTMODE: 0"},
        {"AT+QRFTESTMODE=1", -EREMOTEIO, "ERROR"},
        {"AT+QRFTESTMODE=0", -EREMOTEIO, "ERROR"},
        {"AT+QRFTESTMODE?", -EPROTO, ""}
    };
    static const rf_test_reply_t recover[] =
    {
        {"AT+QRFTESTMODE=0", 0, ""},
        {"AT+QRFTESTMODE?", 0, "+QRFTESTMODE: 0"}
    };
    static const rf_test_reply_t cancelled_before_enter[] =
    {
        {"AT+QRFTESTMODE?", 0, "+QRFTESTMODE: 0"}
    };
    static const rf_test_reply_t bandwidths[] =
    {
        {"AT+QRFTEST=\"LTE BAND1\",18300,\"off\",200,5", 0, ""},
        {"AT+QRFTEST=\"NR5G n78\",633333,\"off\",200,0", 0, ""},
        {"AT+QRFTEST=\"NR5G n78\",633333,\"off\",200,2", 0, ""},
        {"AT+QRFTEST=\"NR5G n78\",633333,\"off\",200,3", 0, ""},
    };
    linkg_rf_params_t invalid = {2, 41, 10, 2496000, 10};
    int fd;
    uint32_t channel;
    uint32_t khz;

    _test_cn_profile();

    // 恢复必须连续就绪，短暂成功之后再次断线会重置确认窗口。
    assert(linkg_rf_test_restore_ready() == -EINPROGRESS);
    g_test_now_ms += 19000U;
    assert(linkg_rf_test_restore_ready() == -EINPROGRESS);
    g_test_network_ready = false;
    assert(linkg_rf_test_restore_ready() == -EINPROGRESS);
    g_test_network_ready = true;
    assert(linkg_rf_test_restore_ready() == -EINPROGRESS);
    g_test_now_ms += 20000U;
    assert(linkg_rf_test_restore_ready() == 0);
    g_test_network_ready = false;
    g_test_now_ms += 180000U;
    assert(linkg_rf_test_restore_ready() == -ETIMEDOUT);
    g_test_network_ready = true;

    assert(mkdtemp(g_test_dir) != NULL);
    snprintf(g_test_marker, sizeof(g_test_marker), "%s/pending", g_test_dir);
    snprintf(g_test_legacy_marker, sizeof(g_test_legacy_marker), "%s/legacy", g_test_dir);
    assert(linkg_rf_test_resolve(&invalid, &channel, &khz) == -EINVAL);

    // 使用隔离测试标记验证平台层LTE/NR5G编码，不启动射频。
    fd = __real_open(g_test_marker, O_CREAT | O_WRONLY, 0600);
    assert(fd >= 0 && close(fd) == 0);
    g_test_channel.started = true;
    _test_replies(bandwidths, sizeof(bandwidths) / sizeof(bandwidths[0]));
    assert(rg255_rf_set_tx(&g_test_channel, 1U, 1U, 5U, 18300U, false) == 0);
    assert(rg255_rf_set_tx(&g_test_channel, 2U, 78U, 2U, 633333U, false) == 0);
    assert(rg255_rf_set_tx(&g_test_channel, 2U, 78U, 4U, 633333U, false) == 0);
    assert(rg255_rf_set_tx(&g_test_channel, 2U, 78U, 5U, 633333U, false) == 0);
    assert(rg255_rf_set_tx(&g_test_channel, 2U, 78U, 6U, 633333U, false) == -EINVAL);
    assert(rg255_rf_set_tx(&g_test_channel, 2U, 78U, 8U, 633333U, false) == -EINVAL);
    assert(rg255_rf_set_tx(&g_test_channel, 2U, 78U, 10U, 633333U, false) == -EINVAL);
    assert(rg255_rf_set_tx(&g_test_channel, 2U, 78U, 0U, 633333U, false) == -EINVAL);
    assert(rg255_rf_set_tx(&g_test_channel, 1U, 1U, 6U, 18300U, false) == -EINVAL);
    assert(rg255_rf_set_tx(&g_test_channel, 3U, 1U, 5U, 18300U, false) == -EINVAL);
    assert(g_test_reply_index == g_test_reply_count);
    g_test_channel.started = false;
    assert(__real_unlink(g_test_marker) == 0);

    g_test_running = true;
    g_test_cancel_on_entry_wait = true;
    _test_replies(cancelled_before_enter, sizeof(cancelled_before_enter) / sizeof(cancelled_before_enter[0]));
    _test_run(-ECANCELED, 0, true, false, 0U);
    assert(__real_access(g_test_marker, F_OK) != 0);
    g_test_cancel_on_entry_wait = false;
    g_test_running = true;
    _test_replies(success, sizeof(success) / sizeof(success[0]));
    _test_run(0, 0, true, true, 10000U);

    _test_replies(timeout, sizeof(timeout) / sizeof(timeout[0]));
    _test_run(-ETIMEDOUT, -EREMOTEIO, true, false, 0U);

    _test_replies(failed_mode, sizeof(failed_mode) / sizeof(failed_mode[0]));
    _test_run(-EREMOTEIO, 0, true, false, 0U);
    assert(g_test_restarts == 0U && __real_access(g_test_marker, F_OK) != 0);

    _test_replies(failed_exit, sizeof(failed_exit) / sizeof(failed_exit[0]));
    _test_run(-EREMOTEIO, -EREMOTEIO, false, false, 0U);
    assert(g_test_restarts == 1U && __real_access(g_test_marker, F_OK) == 0);

    _test_replies(recover, sizeof(recover) / sizeof(recover[0]));
    assert(linkg_rf_test_recover_pending() == 0);
    assert(g_test_reply_index == g_test_reply_count && __real_access(g_test_marker, F_OK) != 0);

    g_test_close_failures = 1U;
    _test_replies(success, sizeof(success) / sizeof(success[0]));
    _test_run(0, -EBUSY, false, true, 10000U);
    assert(g_test_channel.started && __real_access(g_test_marker, F_OK) == 0);
    _test_replies(recover, sizeof(recover) / sizeof(recover[0]));
    assert(linkg_rf_test_recover_pending() == 0);
    assert(!g_test_channel.started && g_test_reply_index == g_test_reply_count);

    // RX已停止但销毁失败时仍保留通道，不能提前恢复正常Owner。
    g_test_destroy_failures = 1U;
    _test_replies(success, sizeof(success) / sizeof(success[0]));
    _test_run(0, -EBUSY, false, true, 10000U);
    assert(!g_test_channel.started && __real_access(g_test_marker, F_OK) == 0);
    _test_replies(recover, sizeof(recover) / sizeof(recover[0]));
    assert(linkg_rf_test_recover_pending() == 0);
    assert(g_test_reply_index == g_test_reply_count && __real_access(g_test_marker, F_OK) != 0);

    g_test_cancel_on_wait = true;
    _test_replies(success, sizeof(success) / sizeof(success[0]));
    _test_run(-ECANCELED, 0, true, true, 100U);
    assert(rmdir(g_test_dir) == 0);
    return 0;
}

