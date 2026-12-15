/**
 * @file linkg_ethernet_phy.c
 * @brief T113板内eth0与YT8531C链路的只读观察和有限次恢复
 */

#include "linkg_ethernet_phy.h"

#include <errno.h>
#include <inttypes.h>
#include <linux/ethtool.h>
#include <linux/mii.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "linkg_log.h"
#include "linkg_system_resources.h"
#include "linkg_time.h"

/****************************** 宏定义 ******************************/

#ifndef LINKG_ETHERNET_PHY_RECOVERY
#define LINKG_ETHERNET_PHY_RECOVERY 1           // 设为0后不创建PHY套接字，不访问MII
#endif

#define PHY_ID                      0x4f51e91bU // 板内YT8531C
#define PHY_CONTROL                 0x10U       // 方向控制寄存器
#define PHY_STATUS                  0x11U       // 实时状态寄存器
#define PHY_LIVE                    0x0400U     // 实时链路有效
#define PHY_RESOLVED                0x0800U     // 速率和双工解析完成
#define PHY_STATUS_MDIX             0x0040U     // 0x11 bit6，实际线对方向
#define PHY_MODE_MASK               0x0060U     // 仅修改控制寄存器的位6和位5
#define PHY_MDI                     0x0000U     // 固定MDI
#define PHY_MDIX                    0x0020U     // 固定MDI-X
#define PHY_RESERVED                0x0040U     // 保留配置
#define PHY_AUTO                    0x0060U     // 自动选择方向
#define PHY_TRIED_MDI               1U          // 本轮已使用MDI
#define PHY_TRIED_MDIX              2U          // 本轮已使用MDI-X
#define PHY_SAMPLE_US               500000ULL   // 单次读数耗时上限
#define PHY_GAP_US                  1500000ULL  // 连续样本间隔上限
#define PHY_DOWN_US                 6000000ULL  // 双侧连续断链时间
#define PHY_STABLE_US               5000000ULL  // 稳定确认时间
#define PHY_RESET_US                2000000ULL  // 复位确认时限
#define PHY_COOLDOWN_US             60000000ULL // 回到Auto后的冷却时间
#define PHY_WARNING_US              60000000ULL // 持续异常告警间隔

/****************************** 类型定义 ******************************/

typedef struct
{
    int      index;     // eth0接口索引
    uint16_t bmcr;      // 自动协商及基本控制
    uint16_t advertise; // 本端通告
    uint16_t gigabit;   // 千兆通告
    uint16_t control;   // 含配置方向的完整寄存器
} phy_config_t;

typedef struct
{
    phy_config_t config;   // 同一轮采集的配置
    uint64_t     start_us; // 采集开始时刻
    uint64_t     time_us;  // 采集结束时刻
    uint16_t     status;   // 物理实时状态
    bool         carrier;  // 内核链路状态
} phy_sample_t;

typedef struct
{
    uint64_t last_us;  // 最近一次连续采集的结束时刻
    uint64_t since_us; // 扣除慢读耗时后的连续双离线或稳定候选起点
    unsigned state;    // 上次物理链路、解析和carrier组合
    bool     valid;    // 时间戳0也能作为首样
    bool     stable;   // 本次在线已报告稳定
    bool     slow;     // 上次完整采集耗时过长
} phy_watch_t;

typedef struct
{
    int          fd;           // 仅监控线程持有
    phy_watch_t  watch;        // 线程退出即失效的连续证据
    phy_config_t expected;     // 上次核实的基线或复位目标
    bool         known;        // 已建立完整基线
    bool         owned;        // 本进程复位后已核实的固定方向
    unsigned     tried;        // 整轮故障共用的方向掩码
    uint64_t     cooldown_us;  // 冷却到期时刻
    bool         pending;      // 软件复位等待确认
    uint64_t     reset_us;     // 发起复位的时刻
    uint64_t     pause_us;     // 仅补偿一次成功的复位慢读，下一轮必须确认
    bool         read_only;    // 写入有歧义，本进程禁止再次写入
    uint64_t     next_warn_us; // 限频告警时刻
} phy_context_t;

// 仅network-eth读写。stop完成join后下一次start才可接管，无跨进程存储。
static phy_context_t g_phy = {.fd = -1};

/****************************** MII访问 ******************************/

/**
 * @brief 构造仅绑定板内接口的ioctl请求。
 */
static struct ifreq _phy_request(void)
{
    struct ifreq request = {0};

    memcpy(request.ifr_name, "eth0", sizeof("eth0"));
    return request;
}

/**
 * @brief 仅向地址0发送请求。查询地址时内核还会读取指定寄存器，选用无锁存的BMCR。
 */
static int _phy_mii(unsigned long command, uint16_t reg, uint16_t *value)
{
    struct ifreq          request = _phy_request();
    struct mii_ioctl_data data    = {0};

    data.reg_num = reg;
    data.val_in  = *value;
    data.val_out = UINT16_MAX;
    memcpy(&request.ifr_ifru, &data, sizeof(data));
    if (ioctl(g_phy.fd, command, &request) < 0)
    {
        return -errno;
    }

    memcpy(&data, &request.ifr_ifru, sizeof(data));
    if (data.phy_id != 0U)
    {
        return -ENODEV;
    }
    if (command != SIOCSMIIREG)
    {
        // SDK可能将负errno截断为16位返回，不能只检查ioctl返回码。
        if (data.val_out >= 0xf001U)
        {
            return -EIO;
        }
        *value = data.val_out;
    }
    return 0;
}

/**
 * @brief 读取管理状态、设备身份、控制基线、实时链路和carrier，任意一项失败均不计时。
 */
static int _phy_read(phy_sample_t *sample)
{
    struct ifreq         request = _phy_request();
    struct ethtool_value link    = {.cmd = ETHTOOL_GLINK};
    phy_config_t         *config = &sample->config;
    uint16_t             initial = 0U;
    uint16_t             high    = 0U;
    uint16_t             low     = 0U;
    int                  ret;

    if (ioctl(g_phy.fd, SIOCGIFINDEX, &request) < 0)
    {
        return -errno;
    }
    config->index = request.ifr_ifindex;
    if (config->index <= 0)
    {
        return -ENODEV;
    }
    if (ioctl(g_phy.fd, SIOCGIFFLAGS, &request) < 0)
    {
        return -errno;
    }
    if ((request.ifr_flags & IFF_UP) == 0)
    {
        return -ENETDOWN;
    }

    ret = _phy_mii(SIOCGMIIPHY, MII_BMCR, &initial);
    if (ret != 0)
    {
        return ret;
    }
    if ((ret = _phy_mii(SIOCGMIIREG, MII_PHYSID1, &high)) != 0 ||
        (ret = _phy_mii(SIOCGMIIREG, MII_PHYSID2, &low)) != 0)
    {
        return ret;
    }
    if ((((uint32_t)high << 16U) | low) != PHY_ID)
    {
        return -ENODEV;
    }

    // 复位尚未清零时控制寄存器可能处于过渡态，下一轮再核实。
    if ((initial & BMCR_RESET) != 0U)
    {
        return -EINPROGRESS;
    }
    if ((ret = _phy_mii(SIOCGMIIREG, MII_ADVERTISE, &config->advertise)) != 0 ||
        (ret = _phy_mii(SIOCGMIIREG, MII_CTRL1000, &config->gigabit)) != 0 ||
        (ret = _phy_mii(SIOCGMIIREG, PHY_CONTROL, &config->control)) != 0 ||
        (ret = _phy_mii(SIOCGMIIREG, MII_BMCR, &config->bmcr)) != 0 ||
        (ret = _phy_mii(SIOCGMIIREG, PHY_STATUS, &sample->status)) != 0)
    {
        return ret;
    }
    if (config->bmcr != initial)
    {
        return -ESTALE;
    }
    request.ifr_data = (void *)&link;
    if (ioctl(g_phy.fd, SIOCETHTOOL, &request) < 0)
    {
        return -errno;
    }
    if (link.data > 1U)
    {
        return -EIO;
    }
    sample->carrier = link.data == 1U;
    return 0;
}

/**
 * @brief 记录完整采样区间，拒绝时钟回退和不允许接管的控制状态。
 */
static int _phy_sample(phy_sample_t *sample, bool verify_down)
{
    const uint16_t forbidden = BMCR_LOOPBACK | BMCR_PDOWN | BMCR_ISOLATE | BMCR_ANRESTART | BMCR_CTST;
    int            ret;

    sample->start_us = linkg_time_monotonic_us();
    ret              = _phy_read(sample);

    // 查询carrier期间PHY可能已上线。仅在写前双侧仍离线时补读实时状态，计入同一次采样耗时。
    if (ret == 0 && verify_down && !sample->carrier && (sample->status & PHY_LIVE) == 0U)
    {
        ret = _phy_mii(SIOCGMIIREG, PHY_STATUS, &sample->status);
    }
    sample->time_us = linkg_time_monotonic_us();
    if (sample->time_us < sample->start_us ||
        (g_phy.watch.valid && sample->start_us < g_phy.watch.last_us))
    {
        return -ETIME;
    }
    if (ret != 0)
    {
        return ret;
    }
    if ((sample->config.bmcr & (forbidden | BMCR_ANENABLE)) != BMCR_ANENABLE ||
        (sample->config.control & PHY_MODE_MASK) == PHY_RESERVED ||
        (sample->config.advertise & ADVERTISE_SLCT) != ADVERTISE_CSMA)
    {
        return -EPROTO;
    }
    return 0;
}

/**
 * @brief 逐字段核对设备及完整配置，不用解析出的方向推断设置。
 */
static bool _phy_matches(const phy_config_t *config)
{
    return config->index == g_phy.expected.index &&
           config->bmcr == g_phy.expected.bmcr &&
           config->advertise == g_phy.expected.advertise &&
           config->gigabit == g_phy.expected.gigabit &&
           config->control == g_phy.expected.control;
}

/****************************** 基线和恢复轮次 ******************************/

/**
 * @brief 格式化配置方向，调用前已排除保留编码。
 */
static const char *_phy_name(uint16_t control)
{
    switch (control & PHY_MODE_MASK)
    {
        case PHY_MDI:
            return "MDI";
        case PHY_MDIX:
            return "MDI-X";
        default:
            return "Auto";
    }
}

/**
 * @brief 中断计时。仅在确定设备或控制状态变更时撤销旧归属。
 */
static void _phy_interrupt(int error, uint64_t now_us)
{
    g_phy.watch.valid = false;
    g_phy.watch.slow  = false;
    if (error == -ENODEV || error == -EPROTO || error == -EINPROGRESS || error == -ESTALE)
    {
        // 归属失效不解除冷却。冷却仅在期限届满或连续稳定上线后结束。
        g_phy.known = false;
        g_phy.owned = false;
        g_phy.tried = 0U;
    }

    if (now_us >= g_phy.next_warn_us)
    {
        LINKG_LOG_WARN("Ethernet PHY observe only, error=%d (%s), read_only=%d",
                       error, strerror(-error), g_phy.read_only);
        g_phy.next_warn_us = now_us + PHY_WARNING_US;
    }
}

/**
 * @brief 有写入歧义时锁存只读保护，后续采样和同进程重启均不能重发。
 */
static void _phy_uncertain(const char *phase, int error, uint64_t now_us)
{
    g_phy.pending     = false;
    g_phy.read_only   = true;
    g_phy.watch.valid = false;
    LINKG_LOG_WARN("Ethernet PHY %s failed, target=%s, error=%d, elapsed_us=%" PRIu64 ", no more writes",
                   phase, _phy_name(g_phy.expected.control), error,
                   now_us < g_phy.reset_us ? (uint64_t)0 : now_us - g_phy.reset_us);
}

/**
 * @brief 异步确认复位结果。允许复位位在两次采样之间自行清除。
 */
static bool _phy_confirm(const phy_sample_t *sample, int error)
{
    uint64_t now_us   = sample->time_us;
    uint64_t read_us  = now_us - sample->start_us;
    bool     slow     = error == 0 && read_us > PHY_SAMPLE_US;
    uint64_t pause_us = slow ? read_us : g_phy.pause_us;

    // 只补偿一次完整慢读，至多补偿一个复位窗口，不能延长已过期的确认。
    if (slow && (g_phy.pause_us != 0U || read_us > PHY_RESET_US))
    {
        _phy_uncertain("reset slow readback", -ETIME, now_us);
        return false;
    }
    if (sample->start_us < g_phy.reset_us || now_us < sample->start_us ||
        now_us - g_phy.reset_us > PHY_RESET_US + pause_us ||
        (error == -EINPROGRESS && now_us - g_phy.reset_us == PHY_RESET_US))
    {
        _phy_uncertain("reset timeout", -ETIMEDOUT, now_us);
        return false;
    }
    // 仅在尚未观察到复位完成时允许继续等待复位位自清。
    if (error == -EINPROGRESS && g_phy.pause_us == 0U)
    {
        return false;
    }
    if (error != 0)
    {
        _phy_uncertain("reset readback", error, now_us);
        return false;
    }
    if (!_phy_matches(&sample->config))
    {
        LINKG_LOG_WARN("Ethernet PHY readback mismatch, ifindex=%d/%d, BMCR=%04x/%04x, "
                       "r04=%04x/%04x, r09=%04x/%04x, r10=%04x/%04x (actual/expected)",
                       sample->config.index, g_phy.expected.index, sample->config.bmcr, g_phy.expected.bmcr,
                       sample->config.advertise, g_phy.expected.advertise, sample->config.gigabit, g_phy.expected.gigabit,
                       sample->config.control, g_phy.expected.control);
        _phy_uncertain("reset verification", -ESTALE, now_us);
        return false;
    }

    // 复位位已清零且配置一致，保留pending，下一轮只读确认，不重发写入。
    if (slow)
    {
        g_phy.pause_us = read_us;
        LINKG_LOG_INFO("Ethernet PHY reset readback deferred, elapsed_us=%" PRIu64, read_us);
        return false;
    }

    g_phy.pending = false;
    g_phy.owned   = (sample->config.control & PHY_MODE_MASK) != PHY_AUTO;
    if (g_phy.owned)
    {
        g_phy.tried |= (sample->config.control & PHY_MODE_MASK) == PHY_MDIX ? PHY_TRIED_MDIX : PHY_TRIED_MDI;
    }
    else
    {
        g_phy.cooldown_us = now_us + PHY_COOLDOWN_US;
    }
    LINKG_LOG_INFO("Ethernet PHY reset verified, mode=%s, elapsed_us=%" PRIu64
                   ", live=%d, carrier=%d, cooldown_until_us=%" PRIu64,
                   _phy_name(sample->config.control), now_us - g_phy.reset_us,
                   !!(sample->status & PHY_LIVE), sample->carrier, g_phy.cooldown_us);
    return true;
}

/**
 * @brief 同轮内每个固定方向只使用一次，稳定后保留的当前配置也计入下一轮。
 */
static uint16_t _phy_next(uint16_t control)
{
    if (g_phy.owned)
    {
        g_phy.tried |= (control & PHY_MODE_MASK) == PHY_MDIX ? PHY_TRIED_MDIX : PHY_TRIED_MDI;
    }
    if ((g_phy.tried & PHY_TRIED_MDIX) == 0U)
    {
        return PHY_MDIX;
    }
    if ((g_phy.tried & PHY_TRIED_MDI) == 0U)
    {
        return PHY_MDI;
    }
    return PHY_AUTO;
}

/**
 * @brief 慢读只延续已有的同状态计时，不能据此确认稳定或写入PHY。
 */
static bool _phy_defer_slow(const phy_sample_t *sample, unsigned state)
{
    phy_watch_t *watch     = &g_phy.watch;
    uint64_t    elapsed_us = sample->time_us - sample->start_us;

    if (elapsed_us <= PHY_SAMPLE_US)
    {
        watch->slow = false;
        return false;
    }

    // 推迟计时起点以扣除本次慢读。采集前后的空档仍各自受间隔上限约束。
    if (watch->valid && watch->state == state && sample->start_us - watch->last_us <= PHY_GAP_US)
    {
        watch->since_us += elapsed_us;
        watch->last_us   = sample->time_us;
    }
    else
    {
        watch->valid = false;
    }

    if (watch->slow && sample->time_us >= g_phy.next_warn_us)
    {
        LINKG_LOG_WARN("Ethernet PHY repeated slow samples, elapsed_us=%" PRIu64, elapsed_us);
        g_phy.next_warn_us = sample->time_us + PHY_WARNING_US;
    }
    else
    {
        LINKG_LOG_DEBUG("Ethernet PHY slow sample, elapsed_us=%" PRIu64, elapsed_us);
    }
    watch->slow = true;
    return true;
}

/**
 * @brief 再取完整样本，复查后仅写方向掩码和复位位。不依赖复位前的方向回读。
 */
static void _phy_switch(const linkg_thread_t *owner, pthread_mutex_t *control_lock)
{
    phy_sample_t check = {0};
    uint16_t     mode;
    uint16_t     control;
    uint16_t     reset;
    bool         down;
    const char   *phase = "mode write";
    int          ret;

    if (!linkg_thread_is_running(owner))
    {
        return;
    }

    ret = _phy_sample(&check, true);
    if (ret != 0 || !_phy_matches(&check.config))
    {
        _phy_interrupt(ret != 0 ? ret : -ESTALE, check.time_us);
        return;
    }
    down = (check.status & PHY_LIVE) == 0U && !check.carrier;
    if (down && _phy_defer_slow(&check, 0U))
    {
        return;
    }
    if (!down || check.time_us - g_phy.watch.last_us > PHY_GAP_US)
    {
        g_phy.watch.valid = false;
        LINKG_LOG_INFO("Ethernet PHY switch cancelled, live=%d, carrier=%d",
                       !!(check.status & PHY_LIVE), check.carrier);
        return;
    }

    // stop持有control_lock并等待join。只尝试加锁，不排队，确保两笔写与stop互斥。
    if (pthread_mutex_trylock(control_lock) != 0)
    {
        g_phy.watch.valid = false;
        return;
    }
    if (!linkg_thread_is_running(owner))
    {
        pthread_mutex_unlock(control_lock);
        return;
    }

    mode    = _phy_next(check.config.control);
    control = (check.config.control & ~PHY_MODE_MASK) | mode;
    reset   = check.config.bmcr | BMCR_RESET;

    g_phy.watch.valid      = false;
    g_phy.expected.control = control;
    g_phy.pause_us         = 0U;
    ret = _phy_mii(SIOCSMIIREG, PHY_CONTROL, &control);
    if (ret == 0)
    {
        phase = "reset write";
        ret = _phy_mii(SIOCSMIIREG, MII_BMCR, &reset);
    }

    // 复位写入成功后开始确认计时。写入失败时仍从写前复查结束时刻统计耗时。
    g_phy.reset_us = ret == 0 ? linkg_time_monotonic_us() : check.time_us;
    pthread_mutex_unlock(control_lock);

    LINKG_LOG_INFO("Ethernet PHY %s -> %s, down_us=%" PRIu64 ", live=0, carrier=0, write_result=%d",
                   _phy_name(check.config.control), _phy_name(control),
                   check.time_us - g_phy.watch.since_us, ret);
    if (ret != 0)
    {
        _phy_uncertain(phase, ret, linkg_time_monotonic_us());
        return;
    }
    g_phy.pending = true;
}

/****************************** 连续性判定 ******************************/

/**
 * @brief 任一侧在线即中断双离线计时。解析完成仅用于稳定判定，忽略解析出的实际方向。
 */
static bool _phy_due(const phy_sample_t *sample)
{
    phy_watch_t *watch   = &g_phy.watch;
    uint64_t    now_us   = sample->time_us;
    bool        live     = (sample->status & PHY_LIVE) != 0U;
    bool        resolved = live && (sample->status & PHY_RESOLVED) != 0U;
    unsigned    state    = (live ? 1U : 0U) | (resolved ? 2U : 0U) | (sample->carrier ? 4U : 0U);

    if (_phy_defer_slow(sample, state))
    {
        return false;
    }
    if (g_phy.cooldown_us != 0U && now_us >= g_phy.cooldown_us)
    {
        g_phy.cooldown_us = 0U;
        g_phy.tried       = 0U;
        if (state == 0U)
        {
            watch->valid = false;
        }
        LINKG_LOG_INFO("Ethernet PHY Auto cooldown ended");
    }
    if (!watch->valid || watch->state != state || now_us - watch->last_us > PHY_GAP_US)
    {
        watch->since_us = now_us;
        watch->state    = state;
        watch->valid    = true;
        watch->stable   = false;
        LINKG_LOG_INFO("Ethernet PHY mode=%s, live=%d, resolved=%d, carrier=%d, sample_us=%" PRIu64,
                       _phy_name(sample->config.control), live, resolved, sample->carrier, now_us);
    }
    watch->last_us = now_us;

    if (resolved && sample->carrier && !watch->stable && now_us - watch->since_us >= PHY_STABLE_US)
    {
        watch->stable     = true;
        g_phy.tried       = 0U;
        g_phy.cooldown_us = 0U;
        LINKG_LOG_INFO("Ethernet PHY stable, mode=%s, actual=%s, stable_us=%" PRIu64 ", sample_us=%" PRIu64,
                        _phy_name(sample->config.control),
                        (sample->status & PHY_STATUS_MDIX) != 0U ? "MDI-X" : "MDI",
                        now_us - watch->since_us, now_us);
    }
    return !live && !sample->carrier && g_phy.cooldown_us == 0U && now_us - watch->since_us >= PHY_DOWN_US;
}

/****************************** 生命周期 ******************************/

/**
 * @brief 按监控线程生命周期打开套接字。不改变PHY，也不继承未观测时段。
 */
void linkg_ethernet_phy_init(void)
{
    g_phy.watch = (phy_watch_t){0};
    if (!LINKG_ETHERNET_PHY_RECOVERY || strcmp(LINKG_RESOURCE_INTERFACE_ETHERNET, "eth0") != 0)
    {
        return;
    }
    g_phy.fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (g_phy.fd < 0)
    {
        LINKG_LOG_WARN("Ethernet PHY recovery unavailable, socket error=%d", errno);
    }
}

/**
 * @brief 每轮监控推进一次，所有阶段均复用原有poll等待。
 */
void linkg_ethernet_phy_tick(const linkg_thread_t *owner, pthread_mutex_t *control_lock)
{
    phy_sample_t sample = {0};
    int          ret;

    if (g_phy.fd < 0 || !linkg_thread_is_running(owner))
    {
        return;
    }

    ret = _phy_sample(&sample, false);
    if (g_phy.pending)
    {
        if (!_phy_confirm(&sample, ret))
        {
            return;
        }
    }
    else if (ret != 0)
    {
        _phy_interrupt(ret, sample.time_us);
        return;
    }

    if (g_phy.known && !_phy_matches(&sample.config))
    {
        _phy_interrupt(-ESTALE, sample.time_us);
    }
    if (!g_phy.known)
    {
        g_phy.expected = sample.config;
        g_phy.known    = true;
    }

    if (!g_phy.owned && (sample.config.control & PHY_MODE_MASK) != PHY_AUTO &&
        !sample.carrier && !(sample.status & PHY_LIVE) && sample.time_us >= g_phy.next_warn_us)
    {
        LINKG_LOG_WARN("Ethernet PHY fixed mode without ownership, mode=%s, observe only",
                       _phy_name(sample.config.control));
        g_phy.next_warn_us = sample.time_us + PHY_WARNING_US;
    }

    if (_phy_due(&sample) && !g_phy.read_only &&
        (g_phy.owned || (sample.config.control & PHY_MODE_MASK) == PHY_AUTO))
    {
        _phy_switch(owner, control_lock);
    }
}

/**
 * @brief 仅在当前监控线程能够继续确认复位时，推迟普通网口查询。
 */
bool linkg_ethernet_phy_pending(void)
{
    return g_phy.fd >= 0 && g_phy.pending;
}

/**
 * @brief 释放线程资源，保留进程内归属、轮次、待确认操作和冷却期限。
 */
void linkg_ethernet_phy_release(void)
{
    if (g_phy.fd >= 0)
    {
        close(g_phy.fd);
        g_phy.fd = -1;
    }
    g_phy.watch.valid = false;
}
