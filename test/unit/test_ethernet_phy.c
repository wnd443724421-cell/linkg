/**
 * @file test_ethernet_phy.c
 * @brief 使用模拟单调时间及Linux ioctl直接驱动生产状态机，禁止访问实板
 */

#include <dirent.h>
#include <poll.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>

#include "linkg_ethernet.h"
#include "linkg_file.h"
#include "linkg_network_ops.h"
#include "test_assert.h"

// 与其他白盒测试一致，直接包含私有实现，以便模拟进程重启而不增加产品测试接口。
#include "../../modules/ethernet/linkg_ethernet_phy.c"

/****************************** 硬件替身 ******************************/

typedef struct
{
    uint64_t      us;            // 模拟单调时钟
    uint64_t      delay;         // 当前读数耗时
    uint64_t      mii_delay;     // 查询PHY地址时的阻塞时长
    uint64_t      reset_delay;   // BMCR复位写入耗时
    unsigned      delay_read;    // 1为普通采样或复位确认，2为写前复查
    int           index;         // 接口编号
    bool          up;            // 管理状态
    unsigned      carrier;       // 内核链路状态
    uint16_t      address;       // MDIO地址
    uint16_t      reg[32];       // 模拟寄存器
    unsigned long fail_ioctl;    // 读取错误注入
    int           fail_errno;    // 真实ioctl返回的错误
    unsigned      fail_write;    // 第几次写入报错
    bool          fail_socket;   // 禁止创建监控套接字
    bool          ignore_mode;   // ioctl成功但硬件未切换
    bool          hold_reset;    // 复位位未自清
    unsigned      writes;        // 实际请求的写次数
    uint16_t      values[32];    // 模式和复位请求值
    unsigned      sockets;       // 套接字请求次数
    unsigned      reads;         // 当前周期内的采样次数
    unsigned      race;          // 写前复查注入
    bool          replay;        // 轨迹首个拟写即结束
    unsigned      polls;         // 真实监控循环次数
    unsigned      pause_at;      // 开始真实等待停止的轮次
    unsigned      carrier_reads; // 普通网口状态查询次数
    unsigned      arp;           // ARP请求次数
    unsigned      ipv4;          // 设置地址次数
    unsigned      irq;           // IRQ绑定次数
    bool          ip_error;      // 未分配地址
    bool          arp_error;     // ARP发送失败
    bool          poll_error;    // 异常退出监控
    bool          real_interval; // 首个间隔使用真实500ms等待
} device_t;

static device_t        dev;
static linkg_thread_t  owner;
static pthread_mutex_t control = PTHREAD_MUTEX_INITIALIZER;
static sem_t           waiting;

/**
 * @brief 在工作线程中也检查禁止项，失败直接终止测试。
 */
static void require(bool ok)
{
    if (!ok)
    {
        fprintf(stderr, "Invalid simulated device operation at %" PRIu64 " us\n", dev.us);
        abort();
    }
}

/**
 * @brief 读取注入时钟。
 */
uint64_t linkg_time_monotonic_us(void)
{
    return dev.us;
}

/**
 * @brief 仅创建可检查泄漏的eventfd。
 */
int __wrap_socket(int domain, int type, int protocol)
{
    require(domain == AF_INET && type == (SOCK_DGRAM | SOCK_CLOEXEC) && protocol == 0);
    dev.sockets++;
    if (dev.fail_socket)
    {
        errno = EPERM;
        return -1;
    }
    return eventfd(0U, EFD_CLOEXEC);
}

/**
 * @brief 检查写入范围、顺序、掩码和保留位。模拟复位前读方向仍为旧值。
 */
static int write_register(const struct mii_ioctl_data *data)
{
    unsigned n = dev.writes;

    require(n < 32U && data->phy_id == 0U);
    require(dev.up && !dev.carrier && !(dev.reg[17] & 0x0400U));
    if ((n & 1U) == 0U)
    {
        require(data->reg_num == 16U && ((data->val_in ^ dev.reg[16]) & ~0x60U) == 0U);
        require((data->val_in & 0x60U) != 0x40U);
    }
    else
    {
        require(data->reg_num == 0U && data->val_in == (dev.reg[0] | 0x8000U));
    }
    dev.values[dev.writes++] = data->val_in;
    if (dev.fail_write == dev.writes || dev.replay)
    {
        // 仅记录轨迹的首次拟写，阻止后续复位请求。
        errno = EPERM;
        return -1;
    }
    if (data->reg_num == 0U)
    {
        dev.us += dev.reset_delay;
        if (!dev.ignore_mode)
        {
            dev.reg[16] = dev.values[n - 1U];
        }
        if (dev.hold_reset)
        {
            dev.reg[0] = data->val_in;
        }
    }
    return 0;
}

/**
 * @brief 在写前第二次采集中模拟不同的并发事件。
 */
static void inject_change(void)
{
    switch (dev.race)
    {
        case 1:
            dev.carrier = 1U;
            break;
        case 2:
            dev.reg[17] = 0x0400U;
            break;
        case 3:
            dev.reg[4] ^= 0x20U;
            break;
        case 4:
            dev.reg[3]++;
            break;
        case 5:
            dev.up = false;
            break;
        case 6:
            dev.reg[0] |= 0x0800U;
            break;
        case 7:
            atomic_store(&owner.running, false);
            break;
        case 8:
            dev.delay = 500001U;
            break;
        case 9:
            dev.reg[16] ^= 2U;
            break;
        case 10:
            dev.fail_ioctl = SIOCETHTOOL;
            break;
    }
}

/**
 * @brief 拒绝未授权的请求和会清除锁存事件的寄存器。
 */
int __wrap_ioctl(int fd, unsigned long cmd, ...)
{
    struct mii_ioctl_data data;
    struct ifreq          *request;
    va_list               args;

    va_start(args, cmd);
    request = va_arg(args, struct ifreq *);
    va_end(args);
    require(fd == g_phy.fd && strcmp(request->ifr_name, "eth0") == 0);
    if (cmd == SIOCGIFINDEX && ++dev.reads == 2U)
    {
        inject_change();
    }
    if (cmd == SIOCGMIIPHY && dev.reads == dev.delay_read)
    {
        dev.us       += dev.mii_delay;
        dev.mii_delay = 0U;
    }
    if (cmd == dev.fail_ioctl)
    {
        errno = dev.fail_errno;
        return -1;
    }
    if (cmd == SIOCGIFINDEX)
    {
        request->ifr_ifindex = dev.index;
        return 0;
    }
    if (cmd == SIOCGIFFLAGS)
    {
        request->ifr_flags = dev.up ? IFF_UP : 0;
        return 0;
    }
    if (cmd == SIOCETHTOOL)
    {
        struct ethtool_value *value = (void *)request->ifr_data;

        require(value->cmd == ETHTOOL_GLINK);
        value->data = dev.carrier;
        dev.us     += dev.delay;
        dev.delay   = 0U;
        if (dev.reads == 2U && dev.race == 12U)
        {
            // carrier仍为0，查询期间PHY已上线，尚未完成速率解析。
            dev.us += 100000U;
            dev.reg[17] = 0x0400U;
        }
        if (dev.reads == 2U && dev.race == 13U)
        {
            dev.fail_ioctl = SIOCGMIIREG;
        }
        if (dev.reads == 2U && dev.race == 14U)
        {
            dev.reg[17] = 0xffffU;
        }
        if (dev.reads == 2U && dev.race == 15U)
        {
            dev.us += 100000U;
            dev.delay = 400001U;
        }
        return 0;
    }

    memcpy(&data, &request->ifr_ifru, sizeof(data));
    if (cmd == SIOCSMIIREG)
    {
        return write_register(&data);
    }
    require(cmd == SIOCGMIIPHY || cmd == SIOCGMIIREG);
    require(data.reg_num == 0U || data.reg_num == 2U || data.reg_num == 3U ||
            data.reg_num == 4U || data.reg_num == 9U || data.reg_num == 16U || data.reg_num == 17U);
    require(data.phy_id == 0U);
    if (dev.race == 15U && data.reg_num == 17U)
    {
        dev.us   += dev.delay;
        dev.delay = 0U;
    }
    data.phy_id  = dev.address;
    data.val_out = dev.reg[data.reg_num];
    if (dev.race == 11U && cmd == SIOCGMIIREG && data.reg_num == 0U)
    {
        data.val_out ^= 0x100U;
    }
    memcpy(&request->ifr_ifru, &data, sizeof(data));
    return 0;
}

/****************************** 模拟时间和进程 ******************************/

/**
 * @brief 每个测试使用独立进程状态，原始配置含额外控制位。
 */
static void fresh(void)
{
    linkg_ethernet_phy_release();
    g_phy      = (phy_context_t){.fd = -1};
    dev        = (device_t){.index = 3, .up = true, .fail_errno = EACCES};
    dev.reg[0]  = 0x1140U;
    dev.reg[2]  = 0x4f51U;
    dev.reg[3]  = 0xe91bU;
    dev.reg[4]  = 0x11e1U;
    dev.reg[9]  = 0x0200U;
    dev.reg[16] = 0x8062U;
    owner.initialized = true;
    atomic_store(&owner.running, true);
    linkg_ethernet_phy_init();
}

/**
 * @brief 只重启监控，保留进程内状态。
 */
static void restart(void)
{
    linkg_ethernet_phy_release();
    linkg_ethernet_phy_init();
}

/**
 * @brief 采样一次，计时单位为毫秒。
 */
static void at(uint64_t ms)
{
    dev.us    = ms * 1000U;
    dev.reads = 0U;
    linkg_ethernet_phy_tick(&owner, &control);
}

/**
 * @brief 在闭区间内按500ms采样。
 */
static void run(uint64_t first, uint64_t last)
{
    for (uint64_t t = first; t <= last; t += 500U)
    {
        at(t);
    }
}

/**
 * @brief 注入各侧在线状态。
 */
static void link_state(uint16_t status, unsigned carrier)
{
    dev.reg[17] = status;
    dev.carrier = carrier;
}

/****************************** 判定与保护 ******************************/

/**
 * @brief 物理、内核和解析状态各自独立；始终不因方向位单独操作。
 */
static void online(void)
{
    fresh();
    link_state(0x7c40U, 1U);
    run(0, 35000);
    TEST_CHECK(g_phy.watch.stable);
    link_state(0x0400U, 0U);
    run(35500, 44000);
    link_state(0x0000U, 1U);
    run(44500, 55000);
    link_state(0x0400U, 1U);
    run(55500, 65000);
    TEST_CHECK(!g_phy.watch.stable);
    TEST_CHECK_EQ(dev.writes, 0);
}

/**
 * @brief 5999/6000ms、写前抢先上线、控制锁竞争和停止竞态。
 */
static void threshold(void)
{
    fresh();
    run(0, 5500);
    at(5999);
    TEST_CHECK_EQ(dev.writes, 0);
    at(6000);
    TEST_CHECK_EQ(dev.writes, 2);
    TEST_CHECK_EQ(dev.values[0], 0x8022);
    TEST_CHECK_EQ(dev.values[1], 0x9140);
    for (unsigned i = 1; i <= 10; i++)
    {
        fresh();
        run(0, 5500);
        dev.race = i;
        at(6000);
        TEST_CHECK_EQ(dev.writes, 0);
    }
    fresh();
    dev.race = 11U;
    run(0, 12500);
    TEST_CHECK_EQ(dev.writes, 0);
    fresh();
    run(0, 5500);
    pthread_mutex_lock(&control);
    at(6000);
    pthread_mutex_unlock(&control);
    TEST_CHECK_EQ(dev.writes, 0);
}

/**
 * @brief 写前已上线或读取失败时重新计时。仅复查耗时过长时，等下轮重新核实。
 */
static void last_link_check(void)
{
    for (unsigned race = 12U; race <= 15U; race++)
    {
        fresh();
        dev.reg[0]  = 0x1000U;
        dev.reg[16] = 0x0062U;
        run(0, 5500);
        dev.race = race;
        at(6000);
        TEST_CHECK_EQ(dev.writes, 0);
        TEST_CHECK(!g_phy.pending && !g_phy.read_only);
        TEST_CHECK_EQ(g_phy.tried, 0);
        dev.race       = 0U;
        dev.fail_ioctl = 0U;
        if (race == 15U)
        {
            TEST_CHECK(g_phy.watch.valid && g_phy.watch.since_us == 500001U);
            at(7000);
            TEST_CHECK_EQ(dev.reads, 2);
            TEST_CHECK_EQ(dev.writes, 2);
            continue;
        }
        TEST_CHECK(!g_phy.watch.valid);
        link_state(0, 0);
        run(7000, 12500);
        at(12999);
        TEST_CHECK_EQ(dev.writes, 0);
        at(13000);
        TEST_CHECK_EQ(dev.writes, 2);
        TEST_CHECK_EQ(dev.values[0], 0x0022);
        TEST_CHECK_EQ(dev.values[1], 0x9000);
    }
}

/**
 * @brief 从断链起点开始，在指定的采样环节模拟一次查询PHY地址阻塞。
 */
static void block_stage(unsigned stage, unsigned ms)
{
    fresh();
    run(0, stage == 2U ? 6000 : 5500);
    dev.delay_read = stage == 1U ? 2U : 1U;
    dev.mii_delay  = ms * 1000U;
    at(stage == 2U ? 6500 : 6000);
}

/**
 * @brief 分别验证普通采样、写前复查和复位确认的阻塞，不重复写入且仍能尝试另一方向。
 */
static void slow_stages(void)
{
    const unsigned   delays[] = {1140U, 1530U};
    const char *const names[] = {"sample", "precheck", "confirm"};

    for (unsigned i = 0; i < sizeof(delays) / sizeof(*delays); i++)
    {
        unsigned ms = delays[i];

        for (unsigned stage = 0U; stage < 3U; stage++)
        {
            unsigned first_ms;
            unsigned verified_ms;

            block_stage(stage, ms);
            TEST_CHECK_EQ(dev.mii_delay, 0);
            TEST_CHECK_EQ(dev.reads, dev.delay_read);
            if (stage == 2U)
            {
                TEST_CHECK(g_phy.pending && !g_phy.read_only && !g_phy.owned);
                TEST_CHECK_EQ(g_phy.pause_us, ms * 1000U);
            }
            else
            {
                TEST_CHECK_EQ(dev.writes, 0);
                TEST_CHECK(g_phy.watch.valid && !g_phy.pending);
                TEST_CHECK_EQ(g_phy.watch.since_us, ms * 1000U);
                TEST_CHECK_EQ(g_phy.watch.last_us, (6000U + ms) * 1000U);
                at(6500U + ms);
                TEST_CHECK_EQ(dev.reads, 2);
                TEST_CHECK(g_phy.pending && !g_phy.read_only);
            }
            TEST_CHECK_EQ(dev.writes, 2);
            TEST_CHECK_EQ(dev.values[0], 0x8022);
            first_ms = g_phy.reset_us / 1000U;
            at(7000U + ms);
            TEST_CHECK_EQ(dev.reads, 1);
            TEST_CHECK(!g_phy.pending && !g_phy.read_only && g_phy.owned);
            verified_ms = dev.us / 1000U;
            run(7500U + ms, 12500U + ms);
            at(12999U + ms);
            TEST_CHECK_EQ(dev.writes, 2);
            at(13000U + ms);
            TEST_CHECK_EQ(dev.writes, 4);
            TEST_CHECK_EQ(dev.values[2], 0x8002);
            printf("stage=%s delay_ms=%u first_ms=%u verified_ms=%u next_ms=%u writes=%u\n",
                   names[stage], ms, first_ms, verified_ms, (unsigned)(g_phy.reset_us / 1000U), dev.writes);

            // 同一阻塞后已上线，确认时只允许之前已发出的那一组写入。
            block_stage(stage, ms);
            link_state(0x0c40U, 1U);
            run((stage == 2U ? 7000U : 6500U) + ms, 14000U + ms);
            TEST_CHECK(g_phy.watch.stable && !g_phy.pending && !g_phy.read_only);
            TEST_CHECK_EQ(dev.writes, stage == 2U ? 2 : 0);
        }
    }
}

/**
 * @brief 慢读耗时不计入断链或稳定时长。采集空档、上线和配置变动仍中断计时。
 */
static void slow_sample(void)
{
    fresh();
    run(0, 4500);
    dev.delay = 1530000U;
    at(5000);
    at(7030);
    at(7529);
    TEST_CHECK_EQ(dev.writes, 0);
    at(7530);
    TEST_CHECK_EQ(dev.writes, 2);

    fresh();
    link_state(0x0c40U, 1U);
    run(0, 4000);
    dev.delay = 1140000U;
    at(4500);
    at(6139);
    TEST_CHECK(!g_phy.watch.stable);
    at(6140);
    TEST_CHECK(g_phy.watch.stable && g_phy.watch.since_us == 1140000U);
    TEST_CHECK_EQ(dev.writes, 0);

    // 慢读期间任一侧上线，或下一轮才看到上线，均不能沿用之前的断链时间。
    for (unsigned i = 0; i < 3U; i++)
    {
        fresh();
        run(0, 5500);
        link_state(i == 0U ? 0x0400U : 0U, i == 1U ? 1U : 0U);
        dev.delay = 500001U;
        at(6000);
        link_state(0U, i == 2U ? 1U : 0U);
        at(7000);
        link_state(0U, 0U);
        run(7500, 12500);
        TEST_CHECK_EQ(dev.writes, 0);
    }

    // 采样前后已有长空档，不能用慢读填补。
    fresh();
    run(0, 5000);
    dev.delay = 1100000U;
    at(6501);
    at(8101);
    TEST_CHECK_EQ(dev.writes, 0);
    TEST_CHECK_EQ(g_phy.watch.since_us, 8101000U);

    fresh();
    run(0, 5500);
    dev.delay = 1140000U;
    at(6000);
    at(8641);
    TEST_CHECK_EQ(dev.writes, 0);
    TEST_CHECK_EQ(g_phy.watch.since_us, 8641000U);

    fresh();
    run(0, 5500);
    dev.reg[4] ^= 0x20U;
    dev.delay = 1140000U;
    at(6000);
    at(7640);
    TEST_CHECK_EQ(dev.writes, 0);

    // ioctl本身返回ETIME时，即使同时阻塞，也不能沿用断链计时。
    fresh();
    run(0, 5500);
    dev.delay_read = 1U;
    dev.mii_delay  = 1140000U;
    dev.fail_ioctl = SIOCGMIIREG;
    dev.fail_errno = ETIME;
    at(6000);
    TEST_CHECK(!g_phy.watch.valid);
    dev.fail_ioctl = 0U;
    at(7640);
    TEST_CHECK_EQ(dev.writes, 0);
}

/**
 * @brief 慢读不掩盖真实错误，复位补偿最多一次，超过期限或无法确认仍永久停写。
 */
static void slow_confirm_failures(void)
{
    for (unsigned i = 0; i < 7U; i++)
    {
        fresh();
        run(0, 6000);
        dev.delay_read = 1U;
        dev.mii_delay  = i == 0U ? 2000001U : 1530000U;
        if (i == 1U)
        {
            dev.reg[4] ^= 0x20U;
        }
        if (i == 2U)
        {
            dev.fail_ioctl = SIOCGMIIREG;
        }
        at(6500);
        if (i >= 3U)
        {
            TEST_CHECK(g_phy.pending && !g_phy.read_only);
            if (i == 3U)
            {
                dev.delay = 500001U;
            }
            if (i == 4U)
            {
                dev.reg[16] ^= 0x20U;
            }
            if (i == 5U)
            {
                dev.fail_ioctl = SIOCETHTOOL;
                dev.fail_errno = ETIME;
            }
            at(i == 6U ? 9531 : 8530);
        }
        TEST_CHECK(!g_phy.pending && g_phy.read_only);
        dev.fail_ioctl = 0U;
        run(10000, 30000);
        TEST_CHECK_EQ(dev.writes, 2);
    }
}

/**
 * @brief 样本间隙、回退、停用和读取错误均打断持续证据。
 */
static void continuity(void)
{
    fresh();
    run(0, 5000);
    run(6501, 12001);
    TEST_CHECK_EQ(dev.writes, 0);
    at(12501);
    TEST_CHECK_EQ(dev.writes, 2);

    fresh();
    run(0, 5500);
    at(5000);
    run(6000, 11500);
    TEST_CHECK_EQ(dev.writes, 0);
    at(12000);
    TEST_CHECK_EQ(dev.writes, 2);

    fresh();
    run(0, 5000);
    at(6500);
    TEST_CHECK_EQ(dev.writes, 2);
    fresh();
    dev.delay = 500000U;
    at(0);
    run(1000, 6000);
    TEST_CHECK_EQ(dev.writes, 0);
    at(6500);
    TEST_CHECK_EQ(dev.writes, 2);

    fresh();
    run(0, 5500);
    dev.up = false;
    at(6000);
    dev.up = true;
    run(6500, 12000);
    dev.fail_ioctl = SIOCETHTOOL;
    at(12500);
    dev.fail_ioctl = 0U;
    run(13000, 18500);
    TEST_CHECK_EQ(dev.writes, 0);
    at(19000);
    TEST_CHECK_EQ(dev.writes, 2);
}

/**
 * @brief Auto两种历史解析结果均走完整三步；复位确认后开始计时或冷却。
 */
static void full_round(void)
{
    for (unsigned i = 0; i < 2; i++)
    {
        fresh();
        link_state(i == 0U ? 0x0c40U : 0x0c00U, 1U);
        run(0, 5000);
        link_state(i == 0U ? 0x0040U : 0x0000U, 0U);
        run(5500, 11500);
        TEST_CHECK_EQ(dev.values[0], 0x8022);
        run(12000, 17500);
        TEST_CHECK_EQ(dev.writes, 2);
        at(18000);
        TEST_CHECK_EQ(dev.values[2], 0x8002);
        run(18500, 24500);
        TEST_CHECK_EQ(dev.writes, 6);
        TEST_CHECK_EQ(dev.values[4], 0x8062);
        run(25000, 30000);
        TEST_CHECK_EQ(g_phy.cooldown_us, 85000000);
        restart();
        run(45000, 84500);
        at(84999);
        run(85000, 90500);
        TEST_CHECK_EQ(dev.writes, 6);
        at(91000);
        TEST_CHECK_EQ(dev.writes, 8);
        TEST_CHECK_EQ(dev.values[6], 0x8022);
    }

    fresh();
    run(0, 19500);
    link_state(0x0c00U, 1U);
    run(20000, 25000);
    TEST_CHECK_EQ(g_phy.cooldown_us, 0);
    link_state(0, 0);
    run(25500, 31500);
    TEST_CHECK_EQ(dev.writes, 8);
}

/**
 * @brief 冷却中设备暂时不可用、重启协商、已有复位或基线改变均不得缩短停写期限。
 */
static void cooldown_interruptions(void)
{
    for (unsigned fault = 0; fault < 4U; fault++)
    {
        fresh();
        run(0, 19500);
        TEST_CHECK_EQ(dev.writes, 6);
        TEST_CHECK_EQ(g_phy.cooldown_us, 79500000);
        switch (fault)
        {
            case 0:
                dev.index = 0;
                break;
            case 1:
                dev.reg[0] |= BMCR_ANRESTART;
                break;
            case 2:
                dev.reg[0] |= BMCR_RESET;
                break;
            case 3:
                dev.reg[4] ^= 0x20U;
                break;
        }
        at(20000);
        TEST_CHECK_EQ(g_phy.cooldown_us, 79500000);
        dev.index  = 3;
        dev.reg[0] = 0x1140U;
        dev.reg[4] = 0x11e1U;
        run(20500, 26500);
        TEST_CHECK_EQ(dev.writes, 6);
        restart();
        run(27000, 79000);
        at(79499);
        TEST_CHECK_EQ(dev.writes, 6);
        run(79500, 85000);
        at(85499);
        TEST_CHECK_EQ(dev.writes, 6);
        at(85500);
        TEST_CHECK_EQ(dev.writes, 8);
        TEST_CHECK_EQ(dev.values[6], 0x8022);
    }
}

/**
 * @brief 两个受控方向稳定后都只试另一方向；短闪和未观察时间不能结束本轮。
 */
static void controlled(void)
{
    for (unsigned i = 0; i < 2; i++)
    {
        unsigned end = 6000U + i * 6500U;
        unsigned n   = 2U + i * 2U;

        fresh();
        run(0, end);
        link_state(0x0c40U, 1U);
        run(end + 500U, end + 5000U);
        at(end + 5499U);
        TEST_CHECK(!g_phy.watch.stable);
        run(end + 5500U, end + 36500U);
        TEST_CHECK(g_phy.watch.stable && g_phy.owned);
        TEST_CHECK_EQ(g_phy.tried, 0);
        TEST_CHECK_EQ(dev.writes, n);
        link_state(0, 0);
        run(end + 37000U, end + 42500U);
        link_state(0x0400U, 0U);
        at(end + 43000U);
        link_state(0, 0);
        run(end + 43500U, end + 49000U);
        restart();
        run(end + 49500U, end + 55000U);
        TEST_CHECK_EQ(dev.writes, n);
        at(end + 55500U);
        TEST_CHECK_EQ(dev.values[n], i ? 0x8022 : 0x8002);
        link_state(0x0c00U, 1U);
        run(end + 56000U, end + 60500U);
        link_state(0, 0);
        run(end + 61000U, end + 67000U);
        TEST_CHECK_EQ(dev.writes, n + 4U);
        TEST_CHECK_EQ(dev.values[n + 2U], 0x8062);
    }
}

/**
 * @brief 人工固定、进程重启和外部基线变更不继承归属。
 */
static void ownership(void)
{
    for (unsigned i = 0; i < 2; i++)
    {
        fresh();
        run(0, 6500U + 6500U * i);
        TEST_CHECK(g_phy.owned);
        linkg_ethernet_phy_release();
        g_phy = (phy_context_t){.fd = -1};
        linkg_ethernet_phy_init();
        dev.writes = 0;
        link_state(0x0c00U, 1U);
        run(14000, 21000);
        link_state(0, 0);
        run(21500, 90000);
        TEST_CHECK_EQ(dev.writes, 0);
        dev.reg[16] = 0x8062U;
        linkg_ethernet_phy_release();
        g_phy = (phy_context_t){.fd = -1};
        linkg_ethernet_phy_init();
        run(90500, 96500);
        TEST_CHECK_EQ(dev.values[0], 0x8022);
    }
    for (unsigned i = 0; i < 4; i++)
    {
        fresh();
        run(0, 12000);
        switch (i)
        {
            case 0:
                dev.reg[16] = 0x8002U;
                break;
            case 1:
                dev.reg[4] ^= 0x20U;
                break;
            case 2:
                dev.index++;
                break;
            default:
                dev.reg[0] ^= 0x100U;
                break;
        }
        run(12500, 24000);
        TEST_CHECK(!g_phy.owned);
        TEST_CHECK_EQ(dev.writes, 2);
    }
}

/**
 * @brief 无效控制、设备及读取错误不能写入。
 */
static void rejected(void)
{
    const uint16_t controls[] = {0x0000, 0x2100, 0x9000, 0x5000, 0x1800, 0x1400, 0x1200, 0x1080, 0xffff};
    const unsigned requests[] = {SIOCGIFINDEX, SIOCGIFFLAGS, SIOCGMIIPHY, SIOCGMIIREG, SIOCETHTOOL};
    const unsigned regs[]     = {0, 2, 3, 4, 9, 16, 17};

    for (unsigned i = 0; i < sizeof(controls) / sizeof(*controls); i++)
    {
        fresh();
        dev.reg[0] = controls[i];
        run(0, 15000);
        TEST_CHECK_EQ(dev.writes, 0);
    }
    for (unsigned i = 0; i < sizeof(requests) / sizeof(*requests); i++)
    {
        fresh();
        dev.fail_ioctl = requests[i];
        run(0, 15000);
        TEST_CHECK_EQ(dev.writes, 0);
    }
    for (unsigned i = 0; i < sizeof(regs) / sizeof(*regs); i++)
    {
        fresh();
        dev.reg[regs[i]] = 0xffffU;
        run(0, 15000);
        TEST_CHECK_EQ(dev.writes, 0);
    }
    fresh();
    dev.address = 1U;
    run(0, 10000);
    dev.address = 0U;
    dev.reg[3]++;
    run(10500, 22000);
    dev.reg[3]--;
    dev.reg[16] = 0x8042U;
    run(22500, 34000);
    dev.reg[16] = 0x8062U;
    dev.carrier = 2U;
    run(34500, 46000);
    TEST_CHECK_EQ(dev.writes, 0);
}

/**
 * @brief 写失败、错误回读、板内重置超时及通告漂移均进入只读。
 */
static void uncertain(void)
{
    for (unsigned i = 0; i < 11; i++)
    {
        fresh();
        dev.fail_write  = i < 2U ? i + 1U : 0U;
        dev.hold_reset  = i == 2U;
        dev.ignore_mode = i == 3U;
        run(0, 6000);
        switch (i)
        {
            case 4:
                dev.reg[4] ^= 0x20U;
                break;
            case 5:
                dev.reg[9] ^= 0x100U;
                break;
            case 6:
                dev.reg[16] ^= 0x8000U;
                break;
            case 7:
                dev.reg[0] ^= 0x100U;
                break;
            case 8:
                dev.fail_ioctl = SIOCGMIIREG;
                break;
            case 9:
                dev.reg[3]++;
                break;
            case 10:
                at(8001);
                break;
        }
        run(6500, 8000);
        TEST_CHECK(g_phy.read_only);
        dev.fail_ioctl = 0U;
        dev.reg[0]     = 0x1000U;
        dev.reg[16]    = 0x0062U;
        restart();
        run(8500, 95000);
        TEST_CHECK_EQ(dev.writes, i == 0U ? 1 : 2);
    }

    fresh();
    dev.hold_reset = true;
    run(0, 7500);
    TEST_CHECK(g_phy.pending);
    dev.reg[0] = 0x1140U;
    run(8000, 13500);
    TEST_CHECK(g_phy.owned);
    TEST_CHECK_EQ(dev.writes, 2);
    at(14000);
    TEST_CHECK_EQ(dev.writes, 4);
}

/****************************** 真实监控线程与唤醒 ******************************/

/**
 * @brief 模拟平台设备连接。
 */
ssize_t __wrap_readlink(const char *path, char *buffer, size_t size)
{
    require(strcmp(path, "/sys/class/net/eth0/device") == 0 && size >= 4U);
    memcpy(buffer, "gmac", 4U);
    return 4;
}

/**
 * @brief 只允许读取内存中的模拟IRQ表。
 */
int linkg_file_stream_open(const char *path, const char *mode, FILE **stream)
{
    static char table[] = "  23:  0  gmac\n";

    require(strcmp(path, "/proc/interrupts") == 0 && strcmp(mode, "r") == 0);
    *stream = fmemopen(table, strlen(table), mode);
    return *stream == NULL ? -errno : 0;
}

/**
 * @brief 关闭模拟IRQ表。
 */
int linkg_file_stream_close(FILE **stream)
{
    return fclose(*stream);
}

/**
 * @brief 只接收原有IRQ绑定请求，不写入文件。
 */
int linkg_file_write_all(const char *path, const void *data, size_t size)
{
    require(strcmp(path, "/proc/irq/23/smp_affinity_list") == 0 && size == 2U && !memcmp(data, "0\n", size));
    dev.irq++;
    return 0;
}

/**
 * @brief 禁止阻塞式等待。
 */
int linkg_time_sleep_ms(uint32_t ms)
{
    (void)ms;
    abort();
}

/**
 * @brief 模拟合法地址。
 */
bool linkg_network_ipv4_address_valid(const struct in_addr *address)
{
    return address != NULL;
}

/**
 * @brief 模拟合法掩码。
 */
bool linkg_network_ipv4_netmask_valid(const struct in_addr *mask)
{
    return mask != NULL;
}

/**
 * @brief 提供ARP日志文本。
 */
bool linkg_network_ipv4_to_string(const struct in_addr *address, char *out, size_t size)
{
    require(address && size > 0U);
    out[0] = 0;
    return true;
}

/**
 * @brief 确认等待原始接口。
 */
int linkg_network_interface_wait(const char *name, uint32_t timeout)
{
    require(!strcmp(name, "eth0") && timeout == 3000U);
    return 0;
}

/**
 * @brief 记录地址配置次数。
 */
int linkg_network_interface_set_ipv4(const char *name, const struct in_addr *ip, const struct in_addr *mask)
{
    require(!strcmp(name, "eth0") && ip && mask);
    dev.ipv4++;
    return 0;
}

/**
 * @brief 记录管理状态。
 */
int linkg_network_interface_set_up(const char *name, bool up)
{
    require(!strcmp(name, "eth0"));
    dev.up = up;
    return 0;
}

/**
 * @brief 返回管理状态。
 */
int linkg_network_interface_is_up(const char *name, bool *up)
{
    require(!strcmp(name, "eth0"));
    *up = dev.up;
    return 0;
}

/**
 * @brief 返回内核链路状态。
 */
int linkg_network_interface_carrier_is_up(const char *name, bool *up)
{
    require(!strcmp(name, "eth0"));
    dev.carrier_reads++;
    *up = dev.carrier != 0U;
    return 0;
}

/**
 * @brief 模拟地址尚未分配。
 */
int linkg_network_interface_get_ipv4(const char *name, struct in_addr *address)
{
    require(!strcmp(name, "eth0"));
    address->s_addr = 1U;
    return dev.ip_error ? -EADDRNOTAVAIL : 0;
}

/**
 * @brief 模拟本机MAC。
 */
int linkg_network_interface_get_mac(const char *name, uint8_t mac[LINKG_NETWORK_MAC_ADDRESS_LENGTH])
{
    require(!strcmp(name, "eth0"));
    memset(mac, 2, LINKG_NETWORK_MAC_ADDRESS_LENGTH);
    return 0;
}

/**
 * @brief 验证ARP宣告次数。
 */
int linkg_network_interface_announce_ipv4(const char *name)
{
    require(!strcmp(name, "eth0"));
    dev.arp++;
    return dev.arp_error ? -EIO : 0;
}

int __real_poll(struct pollfd *fds, nfds_t count, int timeout);

/**
 * @brief 模拟周期推进，停止时用真实poll和生产eventfd，故障时注入异常返回。
 */
int __wrap_poll(struct pollfd *fds, nfds_t count, int timeout)
{
    require(count == 1 && timeout == 500 && fds->events == POLLIN);
    dev.polls++;
    dev.us += 500000U;
    if (dev.polls == dev.pause_at)
    {
        require(sem_post(&waiting) == 0);
        if (dev.poll_error)
        {
            errno = EIO;
            return -1;
        }
    }
    if (dev.polls >= dev.pause_at || dev.real_interval)
    {
        return __real_poll(fds, count, timeout);
    }
    return 0;
}

/**
 * @brief 统计真实描述符，覆盖eventfd和监控套接字生命周期。
 */
static unsigned fd_count(void)
{
    DIR      *dir = opendir("/proc/self/fd");
    unsigned n    = 0U;

    require(dir != NULL);
    while (readdir(dir) != NULL)
    {
        n++;
    }
    closedir(dir);
    return n;
}

/**
 * @brief 使用生产start、stop、join和重复启动检测。
 */
static void monitor(unsigned count)
{
    struct timespec start;
    struct timespec end;

    dev.polls    = 0U;
    dev.pause_at = count;
    TEST_CHECK_EQ(linkg_ethernet_start(), 0);
    TEST_CHECK_EQ(linkg_ethernet_start(), -EALREADY);
    TEST_CHECK_EQ(sem_wait(&waiting), 0);
    clock_gettime(CLOCK_MONOTONIC, &start);
    TEST_CHECK_EQ(linkg_ethernet_stop(), 0);
    clock_gettime(CLOCK_MONOTONIC, &end);
    TEST_CHECK((end.tv_sec - start.tv_sec) * 1000000000LL + end.tv_nsec - start.tv_nsec < 450000000LL);
    TEST_CHECK_EQ(g_phy.fd, -1);
    TEST_CHECK_EQ(linkg_ethernet_stop(), 0);
}

/**
 * @brief 写复位耗时不占用确认窗口。两轮切换都应跳过写入后的普通查询，确认后立即恢复查询。
 */
static void reset_window(void)
{
    const unsigned              delays[] = {1140U, 1500U, 1501U, 1530U};
    linkg_network_ipv4_config_t config   = {0};

    for (unsigned i = 0; i < sizeof(delays) / sizeof(*delays); i++)
    {
        fresh();
        linkg_ethernet_phy_release();
        dev.reset_delay = delays[i] * 1000U;
        TEST_CHECK_EQ(sem_init(&waiting, 0, 0), 0);
        TEST_CHECK_EQ(linkg_ethernet_init(&config), 0);
        monitor(27);
        TEST_CHECK_EQ(linkg_ethernet_deinit(), 0);
        TEST_CHECK_EQ(sem_destroy(&waiting), 0);
        TEST_CHECK_EQ(dev.writes, 4);
        TEST_CHECK_EQ(dev.values[0], 0x8022);
        TEST_CHECK_EQ(dev.values[2], 0x8002);
        TEST_CHECK_EQ(g_phy.reset_us, 12500000U + 2U * dev.reset_delay);
        TEST_CHECK(g_phy.owned && !g_phy.pending && !g_phy.read_only);
        TEST_CHECK_EQ(dev.carrier_reads, 25);
    }
}

/**
 * @brief 复位未确认时重启监控，套接字创建失败仍应查询网口并发送ARP，重新接管时不得重发复位。
 */
static void check_pending_restart(void)
{
    dev.hold_reset = true;
    monitor(14);
    TEST_CHECK_EQ(dev.writes, 2);
    TEST_CHECK_EQ(dev.carrier_reads, 12);
    TEST_CHECK(g_phy.pending);

    // 套接字不可用时仅保留待确认记录，普通监控不应被挂起。
    dev.fail_socket = true;
    dev.reg[0]      = 0x1140U;
    link_state(0x0c40U, 1U);
    monitor(6);
    TEST_CHECK(g_phy.pending && !g_phy.read_only);
    TEST_CHECK_EQ(dev.arp, 2);
    TEST_CHECK_EQ(dev.carrier_reads, 18);
    TEST_CHECK(!linkg_ethernet_phy_pending());
    TEST_CHECK_EQ(dev.writes, 2);

    // 套接字恢复时原确认窗口已过期，保持只读且继续普通监控。
    dev.fail_socket = false;
    monitor(6);
    TEST_CHECK(!g_phy.pending && g_phy.read_only);
    TEST_CHECK_EQ(dev.carrier_reads, 24);
    TEST_CHECK_EQ(dev.arp, 4);
    link_state(0, 0);
    monitor(16);
    TEST_CHECK_EQ(dev.writes, 2);
}

/**
 * @brief 在同一次模块初始化中重启监控线程，断言失败后也释放测试资源。
 */
static void pending_restart(void)
{
    linkg_network_ipv4_config_t config = {0};

    fresh();
    linkg_ethernet_phy_release();
    TEST_CHECK_EQ(sem_init(&waiting, 0, 0), 0);
    TEST_CHECK_EQ(linkg_ethernet_init(&config), 0);
    check_pending_restart();
    TEST_CHECK_EQ(linkg_ethernet_deinit(), 0);
    TEST_CHECK_EQ(sem_destroy(&waiting), 0);
}

/**
 * @brief 真实监控覆盖未就绪、复位确认中停止、权限不足、异常退出、正常ARP与反复重启。
 */
static void lifecycle(void)
{
    linkg_network_ipv4_config_t config = {0};
    unsigned                    before;

    linkg_ethernet_phy_release();
    before = fd_count();
    fresh();
    linkg_ethernet_phy_release();
    TEST_CHECK_EQ(sem_init(&waiting, 0, 0), 0);
    TEST_CHECK_EQ(linkg_ethernet_init(&config), 0);
    monitor(13);
    TEST_CHECK_EQ(dev.writes, 2);
    TEST_CHECK(g_phy.pending);
    dev.real_interval = true;
    monitor(2);
    TEST_CHECK(g_phy.owned && !g_phy.pending);
    TEST_CHECK_EQ(dev.writes, 2);
    dev.real_interval = false;
    link_state(0x0c00U, 1U);
    dev.ip_error = true;
    monitor(20);
    TEST_CHECK_EQ(dev.arp, 0);
    dev.ip_error  = false;
    dev.arp_error = true;
    monitor(20);
    TEST_CHECK_EQ(dev.arp, 2);
    TEST_CHECK_EQ(dev.writes, 2);
    dev.arp_error   = false;
    dev.fail_socket = true;
    monitor(10);
    TEST_CHECK_EQ(dev.arp, 4);
    dev.fail_socket = false;
    dev.fail_ioctl  = SIOCGMIIPHY;
    monitor(10);
    TEST_CHECK_EQ(dev.arp, 6);
    dev.fail_ioctl = 0U;
    dev.poll_error = true;
    monitor(1);
    dev.poll_error = false;
    dev.reg[16]    = 0x8002U;
    link_state(0, 0);
    for (unsigned i = 0; i < 32U; i++)
    {
        monitor(16);
    }
    TEST_CHECK_EQ(dev.writes, 2);
    TEST_CHECK_EQ(dev.ipv4, 39);
    TEST_CHECK_EQ(dev.irq, dev.ipv4);
    TEST_CHECK_EQ(dev.sockets, dev.ipv4 + 1U);
    TEST_CHECK_EQ(linkg_ethernet_deinit(), 0);
    TEST_CHECK_EQ(sem_destroy(&waiting), 0);
    TEST_CHECK_EQ(fd_count(), before);

    // 现场可能允许读取但拒绝写入。写失败后接口上线应继续原有ARP宣告。
    fresh();
    linkg_ethernet_phy_release();
    dev.fail_write = 1U;
    TEST_CHECK_EQ(sem_init(&waiting, 0, 0), 0);
    TEST_CHECK_EQ(linkg_ethernet_init(&config), 0);
    monitor(15);
    TEST_CHECK_EQ(dev.writes, 1);
    link_state(0x0c00U, 1U);
    monitor(12);
    TEST_CHECK_EQ(dev.arp, 2);
    TEST_CHECK_EQ(dev.writes, 1);
    TEST_CHECK_EQ(linkg_ethernet_deinit(), 0);
    TEST_CHECK_EQ(sem_destroy(&waiting), 0);
    TEST_CHECK_EQ(fd_count(), before);
}

/****************************** 历史轨迹 ******************************/

/**
 * @brief 从已确认的首个固定方向开始回放，复用生产复位确认路径。
 */
static void prepare_fixture(const char *initial)
{
    fresh();
    dev.reg[0]  = 0x1000U;
    dev.reg[16] = 0x0062U;
    if (strcmp(initial, "auto") != 0)
    {
        bool mdi = !strcmp(initial, "owned_first_MDI");

        require(mdi || !strcmp(initial, "owned_first_MDIX"));
        run(0, mdi ? 13000 : 6500);
        require(g_phy.owned && !g_phy.pending && dev.reg[16] == (mdi ? 2U : 34U));
        g_phy.tried = mdi ? PHY_TRIED_MDI : PHY_TRIED_MDIX;
        restart();
    }
    dev.writes = 0U;
    dev.replay = true;
}

/**
 * @brief 每个文件按采样结束时刻及read_ms推进，只对比首个动作与时刻。
 */
static void replay(void)
{
    FILE     *index = fopen("index.csv", "r");
    char     line[512];
    unsigned files = 0U;

    TEST_CHECK(index && fgets(line, sizeof(line), index));
    while (fgets(line, sizeof(line), index))
    {
        char       file[128];
        char       initial[32];
        char       expected[16];
        unsigned   due  = 0U;
        unsigned   rows = 0U;
        unsigned   time = 0U;
        int        down = -1;
        int        live = -1;
        int        both = -1;
        int        stable = -1;
        const char *action;
        FILE       *input;

        TEST_CHECK(sscanf(line, "%127[^,],%31[^,],%15[^,],%u", file, initial, expected, &due) >= 3);
        prepare_fixture(initial);
        input = fopen(file, "r");
        TEST_CHECK(input && fgets(line, sizeof(line), input));
        while (!dev.writes && fgets(line, sizeof(line), input))
        {
            unsigned duration, address, id, bmcr, adv, gig, ctrl, status, extra, carrier, errors;

            TEST_CHECK_EQ(sscanf(line, "%u,%u,%u,%x,%x,%x,%x,%x,%x,%x,%u,%u", &time, &duration,
                                 &address, &id, &bmcr, &adv, &gig, &ctrl, &status, &extra, &carrier, &errors), 12);
            dev.address    = address;
            dev.reg[0]     = bmcr;
            dev.reg[2]     = id >> 16U;
            dev.reg[3]     = id & 0xffffU;
            dev.reg[4]     = adv;
            dev.reg[9]     = gig;
            dev.reg[16]    = ctrl;
            dev.reg[17]    = status;
            dev.carrier    = carrier;
            dev.fail_ioctl = errors ? SIOCGMIIREG : 0U;
            dev.delay      = duration * 1000U;
            at(100000U + time - duration);
            if (duration <= 500U && !errors)
            {
                if (down < 0 && !(status & 0x400U) && !carrier)
                {
                    down = (int)time;
                }
                if (live < 0 && (status & 0x400U))
                {
                    live = (int)time;
                }
                if (both < 0 && (status & 0x400U) && carrier)
                {
                    both = (int)time;
                }
                if (stable < 0 && g_phy.watch.valid && g_phy.watch.stable)
                {
                    stable = (int)time;
                }
            }
            rows++;
        }
        fclose(input);
        action = !dev.writes ? "none" : (dev.values[0] & 0x60U) == 0x20U ? "MDIX" : "other";
        printf("%s rows=%u first=%s at_ms=%u expected=%s due_ms=%u\n", file, rows, action,
               dev.writes ? time : 0U, expected, due);
        printf("  trace_ms down=%d live=%d live_and_carrier=%d stable=%d (-1=unobserved)\n",
               down, live, both, stable);
        TEST_CHECK(rows > 0U && dev.writes <= 1U);
        TEST_CHECK_EQ(strcmp(action, expected), 0);
        TEST_CHECK_EQ(dev.writes ? time : 0U, due);
        files++;
    }
    fclose(index);
    TEST_CHECK_EQ(files, 9);
}

/**
 * @brief 验证内部开关禁用后不会访问PHY。
 */
static void disabled(void)
{
    fresh();
    run(0, 120000);
    TEST_CHECK(!linkg_ethernet_phy_pending());
    TEST_CHECK_EQ(dev.sockets, 0);
    TEST_CHECK_EQ(dev.writes, 0);
}

/**
 * @brief 运行无硬件测试，历史回放可单独指定样本目录。
 */
int main(int argc, char **argv)
{
    if (!LINKG_ETHERNET_PHY_RECOVERY)
    {
        TEST_RUN(disabled);
    }
    else if (argc == 2 && chdir(argv[1]) == 0)
    {
        TEST_RUN(replay);
    }
    else if (argc == 1)
    {
        TEST_RUN(online);
        TEST_RUN(threshold);
        TEST_RUN(slow_stages);
        TEST_RUN(slow_sample);
        TEST_RUN(slow_confirm_failures);
        TEST_RUN(last_link_check);
        TEST_RUN(continuity);
        TEST_RUN(full_round);
        TEST_RUN(cooldown_interruptions);
        TEST_RUN(controlled);
        TEST_RUN(ownership);
        TEST_RUN(rejected);
        TEST_RUN(uncertain);
        TEST_RUN(reset_window);
        TEST_RUN(pending_restart);
        TEST_RUN(lifecycle);
    }
    else
    {
        return 2;
    }
    linkg_ethernet_phy_release();
    return linkg_test_finish("ethernet_phy");
}
