/**
 * @file linkg_fast_nat_uplink.c
 * @brief 按配置的接口名跟踪公网出口，允许设备晚于Fast NAT出现。
 */
#include "linkg_fast_nat_internal.h"

#include <linux/netdevice.h>
#include <net/net_namespace.h>

static int g_uplink_ifindex;

/* 注册回放和后续事件由RTNL串行处理。回调不能再获取START/STOP持有的control_lock。 */
static int _linkg_fast_nat_uplink_notify(struct notifier_block *nb, unsigned long event, void *data)
{
    struct net_device             *dev = netdev_notifier_info_to_dev(data);
    const linkg_fast_nat_config_t *config;
    int                            old_index;
    int                            new_index;

    (void)nb;

    if (!net_eq(dev_net(dev), &init_net) ||
        (event != NETDEV_REGISTER && event != NETDEV_UNREGISTER && event != NETDEV_CHANGENAME))
    {
        return NOTIFY_DONE;
    }

    config    = linkg_fast_nat_get_config();
    old_index = READ_ONCE(g_uplink_ifindex);

    if (event != NETDEV_UNREGISTER && strcmp(dev->name, config->uplink_ifname) == 0 &&
        dev->ifindex != config->ethernet_ifindex && dev->ifindex != config->tun_ifindex)
    {
        new_index = dev->ifindex;
    }
    else if (dev->ifindex == old_index)
    {
        // 仅解除当前设备的绑定，旧设备的注销通知不能覆盖新绑定。
        new_index = 0;
    }
    else
    {
        return NOTIFY_DONE;
    }

    if (new_index != old_index)
    {
        WRITE_ONCE(g_uplink_ifindex, new_index);
        pr_info("LinkG Fast NAT: uplink=%s ifindex=%d->%d\n", config->uplink_ifname, old_index, new_index);
    }

    return NOTIFY_DONE;
}

static struct notifier_block g_uplink_notifier =
{
    .notifier_call = _linkg_fast_nat_uplink_notify,
};

int linkg_fast_nat_uplink_start(void)
{
    int ret;

    // 注册时同步回放已有网卡。未匹配到目标接口时保持0，继续启动。
    ret = register_netdevice_notifier(&g_uplink_notifier);
    if (ret != 0)
    {
        WRITE_ONCE(g_uplink_ifindex, 0);
    }

    return ret;
}

void linkg_fast_nat_uplink_stop(void)
{
    unregister_netdevice_notifier(&g_uplink_notifier);
    WRITE_ONCE(g_uplink_ifindex, 0);
}

int linkg_fast_nat_uplink_get_ifindex(void)
{
    return READ_ONCE(g_uplink_ifindex);
}
