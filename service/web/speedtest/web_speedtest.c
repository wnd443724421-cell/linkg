/**
 * @file web_speedtest.c
 * @brief LinkG Web网络吞吐量诊断任务及iperf3服务端管理
 * @author Dawn
 * @version 1.0.0
 * @date 2026-11-09
 */

#define _POSIX_C_SOURCE                       200809L          // POSIX.1-2008接口
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE                       1                // 默认系统接口
#endif

#include "web_speedtest.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <ifaddrs.h>
#include <math.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "linkg_cellular.h"
#include "linkg_log.h"
#include "linkg_network.h"
#include "linkg_system_resources.h"
#include "linkg_thread.h"
#include "linkg_time.h"

#include "web_address.h"

/****************************** 模块常量 ******************************/

#define LINKG_WEB_SPEEDTEST_THREAD_NAME         "web-speedtest"  // 线程名
#define LINKG_WEB_SPEEDTEST_POLL_MS             200              // 子进程轮询周期，单位毫秒
#define LINKG_WEB_SPEEDTEST_CONNECT_EXTRA_MS    20000ULL         // 测试连接及收尾额外超时
#define LINKG_WEB_SPEEDTEST_KILL_GRACE_MS       1500ULL          // 终止后等待强制退出的时间
#define LINKG_WEB_SPEEDTEST_LINE_SIZE           512U             // 单行输出最大缓冲长度
#define LINKG_WEB_SPEEDTEST_UDP_BUFFER          "2M"             // 仅测速UDP Socket申请2MiB缓冲
#define LINKG_WEB_SPEEDTEST_UDP_BURST_MAX       32U              // 实板对照后限制单流UDP突发最多32包
#define LINKG_WEB_SPEEDTEST_UDP_BURST_WINDOW_US 4000U            // 按目标速率限制单批对应时间为4ms
#define LINKG_WEB_SPEEDTEST_BUFFER_LIMIT        4194304UL        // 显式Socket缓冲允许上限至少4MiB

#ifndef LINKG_WEB_SPEEDTEST_RMEM_MAX_PATH
#define LINKG_WEB_SPEEDTEST_RMEM_MAX_PATH     "/proc/sys/net/core/rmem_max"
#endif
#ifndef LINKG_WEB_SPEEDTEST_WMEM_MAX_PATH
#define LINKG_WEB_SPEEDTEST_WMEM_MAX_PATH     "/proc/sys/net/core/wmem_max"
#endif

#define LINKG_WEB_SPEEDTEST_PUBLIC_SERVER     "116.169.118.91" // 默认公共节点IP
#define LINKG_WEB_SPEEDTEST_PUBLIC_PORT_FIRST 5201U            // 公共端口范围起始
#define LINKG_WEB_SPEEDTEST_PUBLIC_PORT_LAST  5220U            // 公共端口范围终点
#define LINKG_WEB_SPEEDTEST_RETRY_DELAY_MS    300              // 端口轮换间隔毫秒

/****************************** 内部类型 ******************************/

typedef struct
{
    pthread_mutex_t              lock;             // 保护任务状态和参数
    linkg_thread_t               worker;           // 常驻测速Worker线程
    bool                         initialized;      // 线程资源是否完成初始化
    bool                         started;          // Web测速模块是否已启动
    bool                         stopping;         // Web测速模块正在停止
    bool                         pending;          // 是否存在尚未执行的任务
    bool                         server_busy;      // 当前公网端口是否明确报告繁忙
    bool                         last_summary_sum; // 当前最终统计是否已采用SUM汇总
    bool                         last_sender_sum;  // 发送端汇总是否已采用SUM
    uint64_t                     started_ms;       // 当前测速开始时刻
    uint32_t                     next_job_id;      // 下一个任务编号
    linkg_web_speedtest_params_t pending_params;   // 即将执行的参数副本
    linkg_web_speedtest_status_t status;           // 最近任务状态快照
} linkg_web_speedtest_context_t;

/****************************** 全局上下文 ******************************/

static linkg_web_speedtest_context_t g_web_speedtest =
{
    .lock = PTHREAD_MUTEX_INITIALIZER // 状态互斥锁
};

/****************************** 参数检查 ******************************/

/**
 * @brief 读取内核Socket缓冲上限。
 */
static int _linkg_web_speedtest_read_buffer_limit(const char *path, unsigned long *value)
{
    FILE *stream;
    int   fields;
    int   ret;

    stream = fopen(path, "re");
    if (stream == NULL)
    {
        return -errno;
    }
    fields = fscanf(stream, "%lu", value);
    ret = fields == 1 ? 0 : -EINVAL;
    if (fclose(stream) != 0 && ret == 0)
    {
        ret = -errno;
    }
    return ret;
}

/**
 * @brief 仅提高不足的上限，不降低已有更大值，不修改Socket默认值。
 */
static int _linkg_web_speedtest_raise_buffer_limit(const char *path)
{
    unsigned long value;
    FILE         *stream;
    int           ret;

    ret = _linkg_web_speedtest_read_buffer_limit(path, &value);
    if (ret != 0 || value >= LINKG_WEB_SPEEDTEST_BUFFER_LIMIT)
    {
        return ret;
    }
    stream = fopen(path, "we");
    if (stream == NULL)
    {
        return -errno;
    }
    ret = fprintf(stream, "%lu\n", LINKG_WEB_SPEEDTEST_BUFFER_LIMIT) < 0 ? -EIO : 0;
    if (fclose(stream) != 0 && ret == 0)
    {
        ret = -errno;
    }
    if (ret != 0)
    {
        return ret;
    }
    ret = _linkg_web_speedtest_read_buffer_limit(path, &value);
    return ret != 0 ? ret : (value >= LINKG_WEB_SPEEDTEST_BUFFER_LIMIT ? 0 : -ENOBUFS);
}

/**
 * @brief 测速模块初始化时准备UDP缓冲额度；不修改rmem/wmem_default。
 */
static int _linkg_web_speedtest_prepare_buffer_limits(void)
{
    int receive_ret;
    int send_ret;

    receive_ret = _linkg_web_speedtest_raise_buffer_limit(LINKG_WEB_SPEEDTEST_RMEM_MAX_PATH);
    send_ret = _linkg_web_speedtest_raise_buffer_limit(LINKG_WEB_SPEEDTEST_WMEM_MAX_PATH);
    return receive_ret != 0 ? receive_ret : send_ret;
}

/**
 * @brief 检查服务器是否为合法IPv4、IPv6或ASCII域名。
 */
static bool _linkg_web_speedtest_server_valid(const char *server)
{
    struct in_addr  ipv4;
    struct in6_addr ipv6;
    size_t          length;
    size_t          index;
    size_t          label_length;
    unsigned char   ch;

    if (server == NULL)
    {
        return false;
    }

    length = strnlen(server, sizeof(g_web_speedtest.pending_params.server));
    if (length == 0U || length >= sizeof(g_web_speedtest.pending_params.server))
    {
        return false;
    }

    if (inet_pton(AF_INET, server, &ipv4) == 1 ||
        inet_pton(AF_INET6, server, &ipv6) == 1)
    {
        return true;
    }

    label_length = 0U;
    for (index = 0U; index < length; index++)
    {
        ch = (unsigned char)server[index];

        if (ch == '.')
        {
            if (label_length == 0U || label_length > 63U || server[index - 1U] == '-')
            {
                return false;
            }
            label_length = 0U;
            continue;
        }

        if (!isalnum(ch) && ch != '-')
        {
            return false;
        }

        if (label_length == 0U && ch == '-')
        {
            return false;
        }
        label_length++;
    }

    return label_length > 0U && label_length <= 63U && server[length - 1U] != '-';
}

/**
 * @brief 判断目标是否属于当前运行的LinkG组网网段。
 */
static bool _linkg_web_speedtest_overlay_target(const char *server)
{
    linkg_network_config_t      network;
    linkg_network_ipv4_config_t overlay;
    struct in_addr              address;

    if (inet_pton(AF_INET, server, &address) != 1 ||
        linkg_network_get_running_config(&network) != 0 ||
        linkg_network_config_get_virtual_network(&network, &overlay) != 0)
    {
        return false;
    }

    return (address.s_addr & overlay.netmask.s_addr) == overlay.ip.s_addr;
}

/**
 * @brief 校验服务端和客户端两种任务参数。
 */
static bool _linkg_web_speedtest_params_valid(const linkg_web_speedtest_params_t *params)
{
    if (params == NULL || params->port == 0U ||
        (params->target != LINKG_WEB_SPEEDTEST_TARGET_LINKG &&
         params->target != LINKG_WEB_SPEEDTEST_TARGET_CELLULAR) ||
        (params->mode != LINKG_WEB_SPEEDTEST_MODE_CLIENT &&
         params->mode != LINKG_WEB_SPEEDTEST_MODE_SERVER))
    {
        return false;
    }

    if (params->mode == LINKG_WEB_SPEEDTEST_MODE_SERVER)
    {
        return params->target == LINKG_WEB_SPEEDTEST_TARGET_LINKG && params->node_id == 0U && !params->auto_port && !params->bidirectional;
    }

    if (params->duration_sec < 5U || params->duration_sec > 60U ||
        (params->protocol != LINKG_WEB_SPEEDTEST_TCP && params->protocol != LINKG_WEB_SPEEDTEST_UDP) ||
        (params->direction != LINKG_WEB_SPEEDTEST_UPLOAD && params->direction != LINKG_WEB_SPEEDTEST_DOWNLOAD))
    {
        return false;
    }

    if (params->node_id != 0U)
    {
        if (params->target != LINKG_WEB_SPEEDTEST_TARGET_LINKG ||
            params->node_id < LINKG_RESOURCE_NODE_ID_MIN || params->node_id > LINKG_RESOURCE_NODE_ID_MAX ||
            params->server[0] != '\0' || params->auto_port)
        {
            return false;
        }
    }
    else if (!_linkg_web_speedtest_server_valid(params->server) ||
             (params->target == LINKG_WEB_SPEEDTEST_TARGET_LINKG) != _linkg_web_speedtest_overlay_target(params->server))
    {
        return false;
    }

    // 已验证公共节点由5201逐步尝试至5220，自定义服务器端口保持固定。
    if (params->auto_port &&
        (params->target != LINKG_WEB_SPEEDTEST_TARGET_CELLULAR ||
         (strcmp(params->server, LINKG_WEB_SPEEDTEST_PUBLIC_SERVER) != 0 &&
          strcmp(params->server, "114.230.93.99") != 0 &&
          strcmp(params->server, "123.53.44.221") != 0) ||
         params->port != LINKG_WEB_SPEEDTEST_PUBLIC_PORT_FIRST))
    {
        return false;
    }

    if (params->protocol == LINKG_WEB_SPEEDTEST_UDP &&
        (!isfinite(params->bandwidth_mbps) || params->bandwidth_mbps < 0.1 ||
         params->bandwidth_mbps > 200.0 || params->packet_length < 200U ||
         params->packet_length > 1472U))
    {
        return false;
    }

    return true;
}

/**
 * @brief 按目标速率和包长选择不超过4ms负载的二次幂突发，低速至少单包发送。
 * @note 仅用于已经通过校验的UDP客户端参数，不改变目标总速率。
 */
static uint32_t _linkg_web_speedtest_udp_burst(const linkg_web_speedtest_params_t *params)
{
    double   packets;
    uint32_t burst;

    packets = params->bandwidth_mbps * (double)LINKG_WEB_SPEEDTEST_UDP_BURST_WINDOW_US /
              (8.0 * (double)params->packet_length);
    burst = 1U;

    while (burst < LINKG_WEB_SPEEDTEST_UDP_BURST_MAX && (double)(burst * 2U) <= packets)
    {
        burst *= 2U;
    }

    return burst;
}

/****************************** 状态辅助 ******************************/

/**
 * @brief 判断测速任务是否占用唯一Worker。
 */
static bool _linkg_web_speedtest_state_active(linkg_web_speedtest_state_t state)
{
    return state == LINKG_WEB_SPEEDTEST_STARTING || state == LINKG_WEB_SPEEDTEST_RUNNING ||
           state == LINKG_WEB_SPEEDTEST_LISTENING;
}

/**
 * @brief 更新最近一次任务提示信息。
 */
static void _linkg_web_speedtest_set_message(const char *message)
{
    pthread_mutex_lock(&g_web_speedtest.lock);
    snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message), "%s", message);
    pthread_mutex_unlock(&g_web_speedtest.lock);
}

/**
 * @brief 判断任务是否被取消或模块正在停止。
 */
static bool _linkg_web_speedtest_cancelled(const linkg_thread_t *thread)
{
    bool cancel;

    pthread_mutex_lock(&g_web_speedtest.lock);
    cancel = g_web_speedtest.status.cancel_requested;
    pthread_mutex_unlock(&g_web_speedtest.lock);

    return cancel || !linkg_thread_is_running(thread);
}

/****************************** 输出解析 ******************************/

/**
 * @brief 将1秒统计和最终收发汇总转换为线程安全的任务快照。
 *
 * 服务器模式允许连续多个测试会话，收到Accepted时清空上一轮曲线。
 * 客户端实时为本机区间速率，最终优先采用接收端汇总。
 */
static void _linkg_web_speedtest_parse_line(const char *line)
{
    const char *close_bracket;
    const char *percent;
    const char *open_paren;
    double      start_sec;
    double      end_sec;
    double      transfer;
    double      bitrate;
    double      mbps;
    double      loss;
    char        transfer_unit[32];
    char        rate_unit[32];
    bool        receiver;
    bool        sender;
    bool        is_sum;
    bool        server_mode;
    bool        summary_accepted;
    int         fields;

    if (strncmp(line, "iperf3: error", 13U) == 0)
    {
        pthread_mutex_lock(&g_web_speedtest.lock);
        if (strstr(line, "server is busy running a test") != NULL)
        {
            g_web_speedtest.server_busy = true;
        }
        snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message), "%s", line);
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return;
    }

    if (strstr(line, "Server listening on") != NULL)
    {
        pthread_mutex_lock(&g_web_speedtest.lock);
        if (g_web_speedtest.status.params.mode == LINKG_WEB_SPEEDTEST_MODE_SERVER)
        {
            g_web_speedtest.status.state            = LINKG_WEB_SPEEDTEST_LISTENING;
            g_web_speedtest.status.server_connected = false;
            snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message),
                     "%s", "服务器已监听，等待组网内客户端连接");
        }
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return;
    }

    if (strstr(line, "Accepted connection from") != NULL)
    {
        pthread_mutex_lock(&g_web_speedtest.lock);
        if (g_web_speedtest.status.params.mode == LINKG_WEB_SPEEDTEST_MODE_SERVER)
        {
            g_web_speedtest.status.session_id++;
            g_web_speedtest.status.state               = LINKG_WEB_SPEEDTEST_RUNNING;
            g_web_speedtest.status.server_connected    = true;
            g_web_speedtest.status.current_mbps        = 0.0;
            g_web_speedtest.status.average_mbps        = 0.0;
            g_web_speedtest.status.packet_loss_percent = 0.0;
            g_web_speedtest.status.average_valid       = false;
            g_web_speedtest.status.packet_loss_valid   = false;
            g_web_speedtest.status.average_is_sender   = false;
            g_web_speedtest.status.sample_count        = 0U;
            g_web_speedtest.status.interval_count      = 0U;
            g_web_speedtest.last_summary_sum           = false;
            g_web_speedtest.last_sender_sum            = false;
            g_web_speedtest.status.sender_valid        = false;
            g_web_speedtest.status.sender_mbps         = 0.0;
            snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message),
                     "%s", "客户端已连接，正在接收测试数据");
        }
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return;
    }

    if (line[0] != '[' || strstr(line, "(omitted)") != NULL)
    {
        return;
    }

    close_bracket = strchr(line, ']');
    if (close_bracket == NULL)
    {
        return;
    }

    is_sum = strncmp(line, "[SUM]", 5U) == 0;
    fields = sscanf(close_bracket + 1, " %lf-%lf sec %lf %31s %lf %31s",
                    &start_sec, &end_sec, &transfer, transfer_unit, &bitrate, rate_unit);
    if (fields != 6 || !isfinite(bitrate) || bitrate < 0.0 ||
        !isfinite(start_sec) || !isfinite(end_sec) || end_sec <= start_sec)
    {
        return;
    }

    if (strcmp(rate_unit, "Mbits/sec") == 0)
    {
        mbps = bitrate;
    }
    else if (strcmp(rate_unit, "Kbits/sec") == 0)
    {
        mbps = bitrate / 1000.0;
    }
    else if (strcmp(rate_unit, "Gbits/sec") == 0)
    {
        mbps = bitrate * 1000.0;
    }
    else if (strcmp(rate_unit, "bits/sec") == 0)
    {
        mbps = bitrate / 1000000.0;
    }
    else
    {
        return;
    }

    sender   = strstr(line, " sender") != NULL;
    receiver = strstr(line, " receiver") != NULL;

    pthread_mutex_lock(&g_web_speedtest.lock);
    server_mode = g_web_speedtest.status.params.mode == LINKG_WEB_SPEEDTEST_MODE_SERVER;

    if (receiver || sender)
    {
        if (sender && (!g_web_speedtest.last_sender_sum || is_sum))
        {
            g_web_speedtest.status.sender_mbps = mbps;
            g_web_speedtest.status.sender_valid = true;
            g_web_speedtest.last_sender_sum = is_sum;
        }
        // 接收端优先；同一方向的SUM优先于单流，服务端反向测试允许sender汇总。
        summary_accepted = (receiver || server_mode) &&
                           (!g_web_speedtest.status.average_valid ||
                            (receiver && g_web_speedtest.status.average_is_sender) ||
                            (sender == g_web_speedtest.status.average_is_sender &&
                             (!g_web_speedtest.last_summary_sum || is_sum)));
        if (summary_accepted)
        {
            g_web_speedtest.status.average_mbps      = mbps;
            g_web_speedtest.status.average_valid     = true;
            g_web_speedtest.status.average_is_sender = sender;
            g_web_speedtest.last_summary_sum         = is_sum;
        }

        if (receiver && summary_accepted)
        {
            percent    = strchr(line, '%');
            open_paren = NULL;
            if (percent != NULL)
            {
                const char *cursor;
                for (cursor = percent; cursor > line; cursor--)
                {
                    if (*cursor == '(')
                    {
                        open_paren = cursor;
                        break;
                    }
                }
            }
            if (open_paren != NULL && sscanf(open_paren + 1, "%lf", &loss) == 1 &&
                isfinite(loss) && loss >= 0.0 && loss <= 100.0)
            {
                g_web_speedtest.status.packet_loss_percent = loss;
                g_web_speedtest.status.packet_loss_valid   = true;
            }
        }
        if (server_mode && receiver)
        {
            g_web_speedtest.status.server_connected = false;
            g_web_speedtest.status.state            = LINKG_WEB_SPEEDTEST_LISTENING;
            snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message),
                     "%s", "本轮测速完成，服务器继续等待连接");
        }
    }
    else if (end_sec - start_sec <= 2.0)
    {
        uint32_t index;
        bool     same_interval;

        same_interval = g_web_speedtest.status.sample_count > 0U &&
                        end_sec <= g_web_speedtest.status.samples[g_web_speedtest.status.sample_count - 1U].second + 0.2;
        if (same_interval)
        {
            // 多流场景[SUM]覆盖单流，普通流不再覆盖已收到的汇总。
            if (is_sum)
            {
                index                                      = g_web_speedtest.status.sample_count - 1U;
                g_web_speedtest.status.samples[index].mbps = mbps;
                g_web_speedtest.status.current_mbps        = mbps;
            }
        }
        else
        {
            if (g_web_speedtest.status.sample_count >= LINKG_WEB_SPEEDTEST_SAMPLE_MAX)
            {
                memmove(&g_web_speedtest.status.samples[0], &g_web_speedtest.status.samples[1],
                        (LINKG_WEB_SPEEDTEST_SAMPLE_MAX - 1U) * sizeof(g_web_speedtest.status.samples[0]));
                index = LINKG_WEB_SPEEDTEST_SAMPLE_MAX - 1U;
            }
            else
            {
                index = g_web_speedtest.status.sample_count++;
            }
            g_web_speedtest.status.samples[index].second = end_sec;
            g_web_speedtest.status.samples[index].mbps   = mbps;
            g_web_speedtest.status.current_mbps          = mbps;
            g_web_speedtest.status.interval_count++;
        }
    }

    pthread_mutex_unlock(&g_web_speedtest.lock);
}

/**
 * @brief 将输出流按换行拆分，容忍拆包、CRLF和过长日志行。
 */
static void _linkg_web_speedtest_consume_bytes(const char *bytes, size_t count, char *line, size_t *used)
{
    size_t index;

    for (index = 0U; index < count; index++)
    {
        if (bytes[index] == '\n')
        {
            if (*used < LINKG_WEB_SPEEDTEST_LINE_SIZE)
            {
                line[*used] = '\0';
                _linkg_web_speedtest_parse_line(line);
            }
            *used = 0U;
            continue;
        }

        if (bytes[index] == '\r')
        {
            continue;
        }

        if (*used >= LINKG_WEB_SPEEDTEST_LINE_SIZE)
        {
            continue;
        }

        if (*used < LINKG_WEB_SPEEDTEST_LINE_SIZE - 1U)
        {
            line[(*used)++] = bytes[index];
        }
        else
        {
            // 用越界哨兵丢弃整行，直到下一个换行符。
            *used = LINKG_WEB_SPEEDTEST_LINE_SIZE;
        }
    }
}

/****************************** 子进程执行 ******************************/

/**
 * @brief 获取当前运行配置对应的本机组网地址，用于服务端监听。
 *
 * 精确匹配本机节点的虚拟子网网关，避免误选其他组网地址。
 */
static int _linkg_web_speedtest_local_overlay(char *address, size_t size)
{
    linkg_network_config_t network;
    struct in_addr         expected;
    struct ifaddrs        *list;
    struct ifaddrs        *current;
    int                    ret;

    if (linkg_network_get_running_config(&network) != 0)
    {
        return -ENETDOWN;
    }

    if (linkg_network_config_get_local_virtual_address(&network, &expected) != 0)
    {
        return -EADDRNOTAVAIL;
    }

    if (getifaddrs(&list) != 0)
    {
        return -errno;
    }

    ret = -EADDRNOTAVAIL;
    for (current = list; current != NULL; current = current->ifa_next)
    {
        const struct sockaddr_in *sockaddr_ipv4;

        if (current->ifa_addr == NULL || current->ifa_addr->sa_family != AF_INET ||
            (current->ifa_flags & IFF_UP) == 0U)
        {
            continue;
        }
        sockaddr_ipv4 = (const struct sockaddr_in *)current->ifa_addr;
        if (sockaddr_ipv4->sin_addr.s_addr == expected.s_addr)
        {
            ret = inet_ntop(AF_INET, &expected, address, (socklen_t)size) != NULL ? 0 : -errno;
            break;
        }
    }

    freeifaddrs(list);
    return ret;
}

/**
 * @brief 在测速任务开始时解析一次对端，确保同一任务的上下行使用同一个地址。
 */
static int _linkg_web_speedtest_resolve_peer(linkg_web_speedtest_params_t *params)
{
    linkg_network_config_t network;
    struct in_addr         address;
    int                    ret;

    ret = linkg_network_get_running_config(&network);
    if (ret != 0)
    {
        return ret;
    }

    ret = _linkg_web_get_peer_virtual_address(&network, params->node_id, &address);
    if (ret != 0)
    {
        return ret;
    }

    if (inet_ntop(AF_INET, &address, params->server, sizeof(params->server)) == NULL)
    {
        return -errno;
    }

    pthread_mutex_lock(&g_web_speedtest.lock);
    snprintf(g_web_speedtest.status.params.server, sizeof(g_web_speedtest.status.params.server), "%s", params->server);
    pthread_mutex_unlock(&g_web_speedtest.lock);
    return 0;
}

/**
 * @brief 获取公网客户端蜂窝源地址；组网目标由现有路由自行选择源地址。
 */
static int _linkg_web_speedtest_bind_address(const linkg_web_speedtest_params_t *params,
                                             char *address, size_t address_size, const char **family)
{
    linkg_cellular_status_snapshot_t snapshot;
    struct in_addr                   ipv4;
    struct in6_addr                  ipv6;
    int                              ret;

    address[0] = '\0';
    *family    = "-4";

    // 组网任务交给当前LinkG路由；蜂窝任务始终绑定蜂窝源地址。
    if (params->target == LINKG_WEB_SPEEDTEST_TARGET_LINKG)
    {
        return _linkg_web_speedtest_overlay_target(params->server) ? 0 : -EINVAL;
    }

    ret = linkg_cellular_get_status(&snapshot);
    if (ret != 0 || !snapshot.data.pdp_active)
    {
        return -ENETDOWN;
    }

    if (inet_pton(AF_INET, params->server, &ipv4) == 1)
    {
        if (!snapshot.data.ipv4_valid ||
            inet_ntop(AF_INET, &snapshot.data.ipv4, address, (socklen_t)address_size) == NULL)
        {
            return -EADDRNOTAVAIL;
        }
        return 0;
    }

    if (inet_pton(AF_INET6, params->server, &ipv6) == 1)
    {
        if (!snapshot.data.global_ipv6_valid ||
            inet_ntop(AF_INET6, &snapshot.data.global_ipv6, address, (socklen_t)address_size) == NULL)
        {
            return -EADDRNOTAVAIL;
        }
        *family = "-6";
        return 0;
    }

    if (snapshot.data.ipv4_valid &&
        inet_ntop(AF_INET, &snapshot.data.ipv4, address, (socklen_t)address_size) != NULL)
    {
        return 0;
    }

    if (snapshot.data.global_ipv6_valid &&
        inet_ntop(AF_INET6, &snapshot.data.global_ipv6, address, (socklen_t)address_size) != NULL)
    {
        *family = "-6";
        return 0;
    }

    return -EADDRNOTAVAIL;
}

/**
 * @brief 执行一次客户端测速或持续运行组网iperf3服务端。
 *
 * 由常驻Worker持有fork子进程；取消、模块关闭均确保waitpid完成回收。
 */
static int _linkg_web_speedtest_run(const linkg_web_speedtest_params_t *params, const linkg_thread_t *thread)
{
    char          bind_address[INET6_ADDRSTRLEN];
    char          port[8];
    char          duration[8];
    char          bandwidth[32];
    char          packet_length[8];
    char          line[LINKG_WEB_SPEEDTEST_LINE_SIZE];
    char          chunk[512];
    char         *argv[28];
    const char   *family;
    struct pollfd descriptor;
    uint64_t      start_ms;
    uint64_t      terminate_ms;
    uint64_t      reaped_ms;
    pid_t         pid;
    pid_t         waited;
    size_t        used;
    int           pipe_fd[2];
    int           arg_count;
    int           status;
    int           ret;
    int           count;
    uint32_t      udp_burst;
    bool          reaped;
    bool          eof;
    bool          stopping;
    bool          timed_out;
    bool          sent_kill;
    bool          server_busy;
    bool          server_mode;

    if (_linkg_web_speedtest_cancelled(thread))
    {
        return -ECANCELED;
    }

    server_mode = params->mode == LINKG_WEB_SPEEDTEST_MODE_SERVER;
    if (server_mode)
    {
        ret    = _linkg_web_speedtest_local_overlay(bind_address, sizeof(bind_address));
        family = "-4";
        if (ret != 0)
        {
            _linkg_web_speedtest_set_message("本机组网地址尚未就绪，无法启动监听");
            return ret;
        }
    }
    else
    {
        ret = _linkg_web_speedtest_bind_address(params, bind_address, sizeof(bind_address), &family);
        if (ret != 0)
        {
            _linkg_web_speedtest_set_message("测速网络未就绪或缺少匹配地址，请检查所选网络");
            return ret;
        }
    }

    pthread_mutex_lock(&g_web_speedtest.lock);
    snprintf(g_web_speedtest.status.bind_address, sizeof(g_web_speedtest.status.bind_address),
             "%s", bind_address);
    pthread_mutex_unlock(&g_web_speedtest.lock);

    snprintf(port, sizeof(port), "%u", (unsigned int)params->port);
    snprintf(duration, sizeof(duration), "%u", (unsigned int)params->duration_sec);
    snprintf(packet_length, sizeof(packet_length), "%u", (unsigned int)params->packet_length);
    if (!server_mode && params->protocol == LINKG_WEB_SPEEDTEST_UDP)
    {
        // 保持单流总速率，按带宽与包长选择突发，避免低速任务出现长时间空窗。
        udp_burst = _linkg_web_speedtest_udp_burst(params);
        if (udp_burst > 1U)
        {
            snprintf(bandwidth, sizeof(bandwidth), "%.6fM/%u", params->bandwidth_mbps, (unsigned int)udp_burst);
        }
        else
        {
            snprintf(bandwidth, sizeof(bandwidth), "%.6fM", params->bandwidth_mbps);
        }
    }

    arg_count = 0;
    argv[arg_count++] = "iperf3";
    argv[arg_count++] = server_mode ? "-s" : "-c";
    if (!server_mode)
    {
        argv[arg_count++] = (char *)params->server;
    }
    argv[arg_count++] = "-p";
    argv[arg_count++] = port;
    if (!server_mode)
    {
        argv[arg_count++] = "-t";
        argv[arg_count++] = duration;
    }
    argv[arg_count++] = "-i";
    argv[arg_count++] = "1";
    argv[arg_count++] = "-f";
    argv[arg_count++] = "m";
    argv[arg_count++] = "--forceflush";
    argv[arg_count++] = (char *)family;
    if (bind_address[0] != '\0')
    {
        argv[arg_count++] = "-B";
        argv[arg_count++] = bind_address;
    }
    if (!server_mode && params->target == LINKG_WEB_SPEEDTEST_TARGET_CELLULAR)
    {
        // 同时绑定源地址与蜂窝设备，禁止借用其他公网出口。
        argv[arg_count++] = "--bind-dev";
        argv[arg_count++] = LINKG_RESOURCE_INTERFACE_CELLULAR;
    }
    if (!server_mode && params->direction == LINKG_WEB_SPEEDTEST_DOWNLOAD)
    {
        argv[arg_count++] = "-R";
    }
    if (!server_mode && params->protocol == LINKG_WEB_SPEEDTEST_UDP)
    {
        argv[arg_count++] = "-u";
        // -w由客户端协商到两端；服务端命令不接受该选项。
        argv[arg_count++] = "-w";
        argv[arg_count++] = LINKG_WEB_SPEEDTEST_UDP_BUFFER;
        argv[arg_count++] = "-b";
        argv[arg_count++] = bandwidth;
        argv[arg_count++] = "-l";
        argv[arg_count++] = packet_length;
    }
    argv[arg_count] = NULL;

    if (_linkg_web_speedtest_cancelled(thread))
    {
        return -ECANCELED;
    }
    if (pipe(pipe_fd) != 0)
    {
        return -errno;
    }
    pid = fork();
    if (pid < 0)
    {
        ret = -errno;
        close(pipe_fd[0]);
        close(pipe_fd[1]);
        return ret;
    }
    if (pid == 0)
    {
        long fd;
        // fork后只调用异步信号安全函数，再exec替换进程。
        close(pipe_fd[0]);
        if (dup2(pipe_fd[1], STDOUT_FILENO) < 0 ||
            dup2(pipe_fd[1], STDERR_FILENO) < 0)
        {
            _exit(127);
        }
        if (pipe_fd[1] > STDERR_FILENO)
        {
            close(pipe_fd[1]);
        }
        for (fd = 3; fd < 1024; fd++)
        {
            close((int)fd);
        }
        execvp("iperf3", argv);
        _exit(127);
    }

    close(pipe_fd[1]);
    descriptor.fd     = pipe_fd[0];
    descriptor.events = POLLIN | POLLHUP;
    used              = 0U;
    status            = 0;
    reaped            = false;
    eof               = false;
    stopping          = false;
    timed_out         = false;
    sent_kill         = false;
    terminate_ms      = 0U;
    reaped_ms         = 0U;
    start_ms          = linkg_time_elapsed_ms();

    while (!reaped || !eof)
    {
        uint64_t now_ms;

        now_ms = linkg_time_elapsed_ms();
        if (!stopping && (_linkg_web_speedtest_cancelled(thread) ||
            (!server_mode && now_ms - start_ms >
             (uint64_t)params->duration_sec * 1000ULL + LINKG_WEB_SPEEDTEST_CONNECT_EXTRA_MS)))
        {
            timed_out    = !_linkg_web_speedtest_cancelled(thread);
            stopping     = true;
            terminate_ms = now_ms;
            if (!reaped)
            {
                kill(pid, SIGTERM);
            }
        }
        if (stopping && !reaped && !sent_kill &&
            now_ms - terminate_ms >= LINKG_WEB_SPEEDTEST_KILL_GRACE_MS)
        {
            kill(pid, SIGKILL);
            sent_kill = true;
        }
        if (!eof)
        {
            descriptor.revents = 0;
            ret                = poll(&descriptor, 1, LINKG_WEB_SPEEDTEST_POLL_MS);
            if (ret > 0 && (descriptor.revents & (POLLIN | POLLHUP | POLLERR)) != 0)
            {
                count = (int)read(pipe_fd[0], chunk, sizeof(chunk));
                if (count > 0)
                {
                    _linkg_web_speedtest_consume_bytes(chunk, (size_t)count, line, &used);
                }
                else if (count == 0)
                {
                    eof = true;
                }
                else if (errno != EINTR)
                {
                    eof = true;
                }
            }
        }
        if (eof && !reaped)
        {
            poll(NULL, 0, LINKG_WEB_SPEEDTEST_POLL_MS);
        }
        if (!reaped)
        {
            waited = waitpid(pid, &status, WNOHANG);
            if (waited == pid || (waited < 0 && errno == ECHILD))
            {
                reaped    = true;
                reaped_ms = linkg_time_elapsed_ms();
            }
        }
        else if (!eof && linkg_time_elapsed_ms() - reaped_ms > 2000ULL)
        {
            eof = true;
        }
    }
    close(pipe_fd[0]);
    if (used != 0U && used < LINKG_WEB_SPEEDTEST_LINE_SIZE)
    {
        line[used] = '\0';
        _linkg_web_speedtest_parse_line(line);
    }
    if (stopping)
    {
        if (timed_out)
        {
            _linkg_web_speedtest_set_message("测速执行超时，已终止iperf3；请检查路由及远端收尾");
            return -ETIMEDOUT;
        }
        return -ECANCELED;
    }

    pthread_mutex_lock(&g_web_speedtest.lock);
    server_busy = g_web_speedtest.server_busy;
    pthread_mutex_unlock(&g_web_speedtest.lock);
    if (server_busy)
    {
        return -EAGAIN;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
    {
        pthread_mutex_lock(&g_web_speedtest.lock);
        if (strncmp(g_web_speedtest.status.message, "iperf3: error", 13U) != 0)
        {
            if (WIFSIGNALED(status))
            {
                snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message),
                         "iperf3进程被信号%d终止", WTERMSIG(status));
            }
            else
            {
                snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message),
                         "iperf3进程退出异常，状态码=%d", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
            }
        }
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return -EIO;
    }
    if (server_mode)
    {
        _linkg_web_speedtest_set_message("iperf3服务端已退出");
        return -EPIPE;
    }
    pthread_mutex_lock(&g_web_speedtest.lock);
    ret = g_web_speedtest.status.average_valid ? 0 : -ENODATA;
    pthread_mutex_unlock(&g_web_speedtest.lock);
    if (ret != 0)
    {
        _linkg_web_speedtest_set_message("iperf3未返回完整的接收端最终统计");
    }
    return ret;
}

/**
 * @brief 清空当前方向的统计并更新实际执行参数，调用方持有状态锁。
 */
static void _linkg_web_speedtest_reset_attempt_locked(const linkg_web_speedtest_params_t *params)
{
    g_web_speedtest.server_busy                 = false;
    g_web_speedtest.last_summary_sum            = false;
    g_web_speedtest.last_sender_sum             = false;
    g_web_speedtest.status.sender_valid         = false;
    g_web_speedtest.status.sender_mbps          = 0.0;
    g_web_speedtest.status.params.port          = params->port;
    g_web_speedtest.status.current_mbps         = 0.0;
    g_web_speedtest.status.average_mbps         = 0.0;
    g_web_speedtest.status.packet_loss_percent  = 0.0;
    g_web_speedtest.status.sample_count         = 0U;
    g_web_speedtest.status.interval_count       = 0U;
    g_web_speedtest.status.average_valid        = false;
    g_web_speedtest.status.packet_loss_valid    = false;
    g_web_speedtest.started_ms                  = linkg_time_elapsed_ms();
    g_web_speedtest.status.params.direction     = params->direction;
    g_web_speedtest.status.rate_is_sender       = params->mode == LINKG_WEB_SPEEDTEST_MODE_CLIENT &&
                                                params->direction == LINKG_WEB_SPEEDTEST_UPLOAD;
    g_web_speedtest.status.average_is_sender    = false;
    g_web_speedtest.status.elapsed_ms           = 0U;
    g_web_speedtest.status.bind_address[0]      = '\0';
    g_web_speedtest.status.message[0]           = '\0';
}

/**
 * @brief 公共节点仅在收到明确繁忙错误后循环尝试端口，每个端口最多一次。
 */
static int _linkg_web_speedtest_run_with_retry(const linkg_web_speedtest_params_t *params, const linkg_thread_t *thread)
{
    linkg_web_speedtest_params_t attempt;
    uint16_t                     previous_port;
    int                          ret;

    attempt = *params;
    for (;;)
    {
        if (_linkg_web_speedtest_cancelled(thread))
        {
            return -ECANCELED;
        }
        pthread_mutex_lock(&g_web_speedtest.lock);
        _linkg_web_speedtest_reset_attempt_locked(&attempt);
        if (params->auto_port)
        {
            snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message),
                     "正在尝试公共服务器端口 %u（5201–5220）", (unsigned int)attempt.port);
        }
        else
        {
            g_web_speedtest.status.message[0] = '\0';
        }
        pthread_mutex_unlock(&g_web_speedtest.lock);

        ret = _linkg_web_speedtest_run(&attempt, thread);
        if (ret != -EAGAIN || !params->auto_port)
        {
            return ret;
        }
        previous_port = attempt.port;
        attempt.port = previous_port == LINKG_WEB_SPEEDTEST_PUBLIC_PORT_LAST ?
                       LINKG_WEB_SPEEDTEST_PUBLIC_PORT_FIRST : previous_port + 1U;

        // 上行可能从下行成功端口开始，回到起始端口才代表已遍历完整范围。
        if (attempt.port == params->port)
        {
            _linkg_web_speedtest_set_message("公共服务器5201～5220全部繁忙，请稍后再试");
            return -EBUSY;
        }
        pthread_mutex_lock(&g_web_speedtest.lock);
        g_web_speedtest.status.params.port = attempt.port;
        snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message),
                 "端口 %u 繁忙，正在自动尝试 %u", (unsigned int)previous_port, (unsigned int)attempt.port);
        pthread_mutex_unlock(&g_web_speedtest.lock);
        poll(NULL, 0, LINKG_WEB_SPEEDTEST_RETRY_DELAY_MS);
    }
}

/**
 * @brief 在同一任务内依次执行下行和上行，保留已完成的下行统计。
 */
static int _linkg_web_speedtest_run_client_pair(const linkg_web_speedtest_params_t *params, const linkg_thread_t *thread)
{
    linkg_web_speedtest_params_t  attempt;
    linkg_web_speedtest_result_t *download;
    int                           ret;

    attempt           = *params;
    attempt.direction = LINKG_WEB_SPEEDTEST_DOWNLOAD;
    ret = _linkg_web_speedtest_run_with_retry(&attempt, thread);
    if (ret != 0)
    {
        return ret;
    }

    pthread_mutex_lock(&g_web_speedtest.lock);
    download = &g_web_speedtest.status.download;
    download->sample_count        = g_web_speedtest.status.sample_count;
    download->port                = g_web_speedtest.status.params.port;
    download->average_mbps        = g_web_speedtest.status.average_mbps;
    download->sender_mbps         = g_web_speedtest.status.sender_mbps;
    download->packet_loss_percent = g_web_speedtest.status.packet_loss_percent;
    download->sender_valid        = g_web_speedtest.status.sender_valid;
    download->packet_loss_valid   = g_web_speedtest.status.packet_loss_valid;
    download->completed           = true;
    memcpy(download->samples, g_web_speedtest.status.samples, download->sample_count * sizeof(download->samples[0]));

    if (g_web_speedtest.status.cancel_requested || !linkg_thread_is_running(thread))
    {
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return -ECANCELED;
    }

    // 优先复用已连接成功的端口；若繁忙，沿用公共节点端口轮换机制。
    attempt.port      = download->port;
    attempt.direction = LINKG_WEB_SPEEDTEST_UPLOAD;
    _linkg_web_speedtest_reset_attempt_locked(&attempt);
    pthread_mutex_unlock(&g_web_speedtest.lock);

    return _linkg_web_speedtest_run_with_retry(&attempt, thread);
}

/****************************** Worker线程 ******************************/

/**
 * @brief 执行常驻测速任务并汇总终态。
 */
static void _linkg_web_speedtest_worker(linkg_thread_t *thread, void *user_data)
{
    linkg_web_speedtest_params_t params;
    struct pollfd                descriptor;
    uint64_t                     start_ms;
    int                          ret;
    bool                         pending;

    (void)user_data;

    descriptor.fd     = linkg_thread_get_wakeup_fd(thread);
    descriptor.events = POLLIN;

    while (linkg_thread_is_running(thread))
    {
        pthread_mutex_lock(&g_web_speedtest.lock);
        pending = g_web_speedtest.pending;
        if (pending)
        {
            params                       = g_web_speedtest.pending_params;
            g_web_speedtest.pending      = false;
            g_web_speedtest.started_ms   = linkg_time_elapsed_ms();
            g_web_speedtest.status.state = LINKG_WEB_SPEEDTEST_RUNNING;
        }
        pthread_mutex_unlock(&g_web_speedtest.lock);

        if (!pending)
        {
            ret = poll(&descriptor, 1, 500);
            if (ret > 0 && (descriptor.revents & POLLIN) != 0)
            {
                linkg_thread_clear_wakeup(thread);
            }
            continue;
        }

        start_ms = linkg_time_elapsed_ms();
        ret      = params.node_id != 0U ? _linkg_web_speedtest_resolve_peer(&params) : 0;
        if (ret == 0)
        {
            ret = params.bidirectional ? _linkg_web_speedtest_run_client_pair(&params, thread) : _linkg_web_speedtest_run_with_retry(&params, thread);
        }
        else
        {
            _linkg_web_speedtest_set_message("无法取得目标节点的当前组网地址，请核对节点编号或在线状态");
        }

        pthread_mutex_lock(&g_web_speedtest.lock);
        g_web_speedtest.status.elapsed_ms = linkg_time_elapsed_ms() -
                                           (params.bidirectional ? g_web_speedtest.started_ms : start_ms);
        if (ret == 0 && (g_web_speedtest.status.cancel_requested || !linkg_thread_is_running(thread)))
        {
            ret = -ECANCELED;
        }
        g_web_speedtest.status.server_connected = false;

        if (ret == 0)
        {
            g_web_speedtest.status.state = LINKG_WEB_SPEEDTEST_COMPLETED;
            snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message), "%s", "测速完成");
            if (!params.bidirectional && params.mode == LINKG_WEB_SPEEDTEST_MODE_CLIENT && params.protocol == LINKG_WEB_SPEEDTEST_UDP &&
                g_web_speedtest.status.sender_valid &&
                g_web_speedtest.status.sender_mbps < params.bandwidth_mbps * 0.95)
            {
                snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message),
                         "测速完成；实际发送%.2f Mbps，未达到目标%.2f Mbps，本轮不能代表目标速率下的丢包表现",
                         g_web_speedtest.status.sender_mbps, params.bandwidth_mbps);
            }
        }
        else if (ret == -ECANCELED)
        {
            g_web_speedtest.status.state = LINKG_WEB_SPEEDTEST_CANCELLED;
            snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message), "%s", "测速已取消");
        }
        else
        {
            g_web_speedtest.status.state = LINKG_WEB_SPEEDTEST_FAILED;
            if (g_web_speedtest.status.message[0] == '\0')
            {
                snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message),
                         "测速失败，错误码=%d", ret);
            }
        }
        pthread_mutex_unlock(&g_web_speedtest.lock);

        LINKG_LOG_INFO("WEB-SPEEDTEST: job finished, error=%d", ret);
    }
}

/****************************** 生命周期 ******************************/

/**
 * @brief 初始化测速线程及任务状态。
 */
int _linkg_web_speedtest_init(void)
{
    int ret;

    pthread_mutex_lock(&g_web_speedtest.lock);
    if (g_web_speedtest.initialized)
    {
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return 0;
    }
    pthread_mutex_unlock(&g_web_speedtest.lock);

    ret = _linkg_web_speedtest_prepare_buffer_limits();
    if (ret != 0)
    {
        // 配额不足由iperf3在UDP任务启动时明确报错，不能阻止其他Web/TCP服务初始化。
        LINKG_LOG_WARN("WEB-SPEEDTEST: prepare UDP socket buffer limits failed, error=%d", ret);
    }

    ret = linkg_thread_init(&g_web_speedtest.worker, LINKG_WEB_SPEEDTEST_THREAD_NAME,
                            _linkg_web_speedtest_worker, NULL);
    if (ret != 0)
    {
        return ret;
    }

    pthread_mutex_lock(&g_web_speedtest.lock);
    memset(&g_web_speedtest.status, 0, sizeof(g_web_speedtest.status));
    g_web_speedtest.pending          = false;
    g_web_speedtest.server_busy      = false;
    g_web_speedtest.last_summary_sum = false;
    g_web_speedtest.last_sender_sum = false;
    g_web_speedtest.started_ms       = 0U;
    g_web_speedtest.initialized      = true;
    g_web_speedtest.status.state     = LINKG_WEB_SPEEDTEST_IDLE;
    pthread_mutex_unlock(&g_web_speedtest.lock);

    return 0;
}

/**
 * @brief 启动Web测速Worker线程。
 */
int _linkg_web_speedtest_start(void)
{
    int ret;

    pthread_mutex_lock(&g_web_speedtest.lock);
    if (!g_web_speedtest.initialized || g_web_speedtest.stopping)
    {
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return -EINVAL;
    }
    pthread_mutex_unlock(&g_web_speedtest.lock);

    ret = linkg_thread_start(&g_web_speedtest.worker);
    if (ret != 0)
    {
        return ret;
    }

    pthread_mutex_lock(&g_web_speedtest.lock);
    g_web_speedtest.started = true;
    pthread_mutex_unlock(&g_web_speedtest.lock);
    return 0;
}

/**
 * @brief 取消测速任务并等待Worker线程退出。
 */
int _linkg_web_speedtest_stop(void)
{
    int ret;

    pthread_mutex_lock(&g_web_speedtest.lock);
    if (!g_web_speedtest.started)
    {
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return 0;
    }
    g_web_speedtest.stopping                = true;
    g_web_speedtest.status.cancel_requested = true;
    pthread_mutex_unlock(&g_web_speedtest.lock);

    ret = linkg_thread_stop(&g_web_speedtest.worker);

    pthread_mutex_lock(&g_web_speedtest.lock);
    if (ret == 0)
    {
        g_web_speedtest.started  = false;
        g_web_speedtest.stopping = false;
        g_web_speedtest.pending  = false;
        if (_linkg_web_speedtest_state_active(g_web_speedtest.status.state))
        {
            g_web_speedtest.status.state = LINKG_WEB_SPEEDTEST_CANCELLED;
        }
    }
    pthread_mutex_unlock(&g_web_speedtest.lock);
    return ret;
}

/**
 * @brief 释放Web测速Worker线程资源。
 */
void _linkg_web_speedtest_deinit(void)
{
    if (_linkg_web_speedtest_stop() != 0)
    {
        return;
    }

    pthread_mutex_lock(&g_web_speedtest.lock);
    if (!g_web_speedtest.initialized)
    {
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return;
    }
    g_web_speedtest.initialized = false;
    pthread_mutex_unlock(&g_web_speedtest.lock);
    linkg_thread_deinit(&g_web_speedtest.worker);
}

/****************************** 任务控制 ******************************/

/**
 * @brief 校验参数并提交唯一测速任务。
 */
int _linkg_web_speedtest_submit(const linkg_web_speedtest_params_t *params, uint32_t *job_id)
{
    int ret;

    if (!_linkg_web_speedtest_params_valid(params) || job_id == NULL)
    {
        return -EINVAL;
    }

    pthread_mutex_lock(&g_web_speedtest.lock);
    if (!g_web_speedtest.started || g_web_speedtest.stopping)
    {
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return -ESHUTDOWN;
    }
    if (_linkg_web_speedtest_state_active(g_web_speedtest.status.state))
    {
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return -EBUSY;
    }

    g_web_speedtest.next_job_id++;
    if (g_web_speedtest.next_job_id == 0U)
    {
        g_web_speedtest.next_job_id = 1U;
    }
    memset(&g_web_speedtest.status, 0, sizeof(g_web_speedtest.status));
    g_web_speedtest.status.job_id = g_web_speedtest.next_job_id;
    g_web_speedtest.status.state  = LINKG_WEB_SPEEDTEST_STARTING;
    g_web_speedtest.status.params = *params;
    if (params->bidirectional)
    {
        g_web_speedtest.status.params.direction = LINKG_WEB_SPEEDTEST_DOWNLOAD;
    }
    g_web_speedtest.status.rate_is_sender = params->mode == LINKG_WEB_SPEEDTEST_MODE_CLIENT &&
                                            g_web_speedtest.status.params.direction == LINKG_WEB_SPEEDTEST_UPLOAD;
    g_web_speedtest.pending_params = *params;
    g_web_speedtest.pending        = true;
    *job_id                        = g_web_speedtest.next_job_id;
    pthread_mutex_unlock(&g_web_speedtest.lock);

    ret = linkg_thread_wakeup(&g_web_speedtest.worker);
    if (ret != 0)
    {
        pthread_mutex_lock(&g_web_speedtest.lock);
        g_web_speedtest.pending      = false;
        g_web_speedtest.status.state = LINKG_WEB_SPEEDTEST_FAILED;
        snprintf(g_web_speedtest.status.message, sizeof(g_web_speedtest.status.message),
                 "%s", "唤醒测速任务失败");
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return ret;
    }

    LINKG_LOG_INFO("WEB-SPEEDTEST: job=%u node=%u server=%s:%u protocol=%s direction=%s duration=%u",
                   (unsigned int)*job_id, (unsigned int)params->node_id, params->server, (unsigned int)params->port,
                   params->protocol == LINKG_WEB_SPEEDTEST_UDP ? "udp" : "tcp",
                   params->bidirectional ? "both" : params->direction == LINKG_WEB_SPEEDTEST_DOWNLOAD ? "download" : "upload",
                   (unsigned int)params->duration_sec);
    return 0;
}

/**
 * @brief 获取指定任务或最近一次测速状态快照。
 */
int _linkg_web_speedtest_get(uint32_t job_id, linkg_web_speedtest_status_t *status)
{
    if (status == NULL)
    {
        return -EINVAL;
    }

    pthread_mutex_lock(&g_web_speedtest.lock);
    if (job_id != 0U && job_id != g_web_speedtest.status.job_id)
    {
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return -ENOENT;
    }

    *status = g_web_speedtest.status;
    if (_linkg_web_speedtest_state_active(status->state) &&
        g_web_speedtest.started_ms != 0U)
    {
        status->elapsed_ms = linkg_time_elapsed_ms() - g_web_speedtest.started_ms;
    }
    pthread_mutex_unlock(&g_web_speedtest.lock);
    return 0;
}

/**
 * @brief 请求取消指定测速任务。
 */
int _linkg_web_speedtest_cancel(uint32_t job_id)
{
    pthread_mutex_lock(&g_web_speedtest.lock);
    if (job_id == 0U || job_id != g_web_speedtest.status.job_id)
    {
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return -ENOENT;
    }
    if (!_linkg_web_speedtest_state_active(g_web_speedtest.status.state))
    {
        pthread_mutex_unlock(&g_web_speedtest.lock);
        return -EALREADY;
    }
    g_web_speedtest.status.cancel_requested = true;
    pthread_mutex_unlock(&g_web_speedtest.lock);
    return 0;
}
