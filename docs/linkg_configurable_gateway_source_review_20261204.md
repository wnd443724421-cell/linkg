# LinkG 可配置网关地址源码审查与板端补测报告

日期：2026-12-04（Asia/Shanghai）

本报告以实际 Ethernet IP 为配置来源，分析主机编号 1～254 的完整收发路径、DHCP、节点信息与拓扑同步。审查范围为主工程源码、Tina SDK 与 172.28.1.1 实板；不修改功能代码，不提交 Git，不改变板端配置或服务生命周期。

## 1 审查基线与结论

已在审查前阅读 `/home/dawn/project/linkg_v1/LinkG_C_Code_Style_Guide.md`。后续实现保持函数签名单行、四空格缩进、Allman 大括号、字段和注释对齐，并遵循模块所有权。

- LinkG 源码：`/home/dawn/project/linkg_v1`。
- Commit：`5bbcdd058ba6d24cacf1f3264923f96fad036689`。
- SDK：`/home/dawn/t113_tina5.0_v1.2`，目录版本标识 Tina Linux 5.0 v1.2。
- SDK `.buildconfig`：`sun8iw20p1`、`t113_evb1_auto_nor`、`evb1_auto_nor`、Linux 5.4.61；构建选择记录有 `LICHEE_BUILDING_SYSTEM=buildroot`、`LICHEE_LINUX_DEV=openwrt`。
- 实板：OpenWrt 21.02-SNAPSHOT，`OPENWRT_RELEASE=OpenWrt 21.02-SNAPSHOT 5.0`；Linux 5.4.61，构建标识 #46。
- 板端运行的 DHCP：BusyBox 1.33.2，已通过进程路径、帮助输出和二进制段比对定位到 SDK 构建树。
- SDK `.git` 没有可用 HEAD；SDK 版本证据使用配置、构建源码及产物比对。

实施结论：用 `ethernet_ip` 替换持久配置的 `ethernet_network` 是合理的。保留现有 NETMAP、SNAT、节点路由、链路切换和生命周期；必要修改集中在地址派生、fastnat 本机地址排除、DHCP 地址保护、Node/Discovery 元数据以及地址消费者。

必须同时解决三处实现缺口：

1. fastnat 必须按实际主机号识别 LinkG 管理地址，同时允许 `.1` 成为普通终端。
2. DHCP 完整使用 `.1～.254` 时，必须补齐 BusyBox 指定请求、租约复用和 ACK 等路径的服务器 IP 排除。
3. 同编号节点修改地址后重启时，Discovery 必须更新保留的 Node 信息，并在主机号变化时推进 AP Topology Revision。

## 2 已确定的目标地址模型

- Ethernet 固定 `/24`。
- 组网聚合网络固定 `/16`，每个节点占一个 `/24`。
- Ethernet IP 主机号范围 `1～254`。
- 本机组网访问地址与 Ethernet IP 使用相同主机号。
- 保存后通过完整重启 LinkG 服务生效；运行中不动态切换地址。
- 复用现有 Discovery 消息、锁、Session、Revision 和拓扑同步，不新增独立协议、线程或 NAT 映射表。

| 项目 | 节点2示例 |
| --- | --- |
| Ethernet IP | 192.168.1.2/24 |
| 派生本地网段 | 192.168.1.0/24 |
| host_id | 2 |
| 组网聚合网络 | 172.28.0.0/16 |
| 节点组网子网 | 172.28.2.0/24 |
| 本机组网访问地址 | 172.28.2.2 |
| 本地终端192.168.1.1的映射 | 172.28.2.1 |

地址派生在主机字节序计算，接口和配置结构仍保存网络字节序：

```c
local_network = ntohl(ethernet_ip.s_addr) & 0xFFFFFF00U;
host_id       = ntohl(ethernet_ip.s_addr) & 0xFFU;
virtual_ip    = (ntohl(virtual_network.s_addr) & 0xFFFF0000U) | ((uint32_t)node_id << 8U) | host_id;
```

当前 Config 只允许 RFC1918 私有网段，并拒绝与系统保留网络的不合法重叠。本报告保留该现有校验边界；主机号放开并不隐含放开公网网段。

## 3 板端补测结果

补测时间为 2026-12-04 19:07～19:11 CST。通过 root SSH 连接 172.28.1.1，只读取进程、文件、路由及查询接口，另发送两次单包 ICMP；没有写地址、发送 DHCP 申请、重启服务或运行驱动无线统计命令。

### 3.1 实际程序与 SDK 来源

| 项目 | 观测结果 |
| --- | --- |
| LinkG PID | 18587 |
| LinkG运行文件 | /app/releases/v1/bin/linkg |
| 当前Release | /app/current → /app/releases/v1 |
| DHCP PID | 18672 |
| DHCP argv | udhcpd -f /var/run/linkg/udhcp/udhcpd.conf |
| DHCP入口 | /usr/sbin/udhcpd → ../../bin/busybox |
| DHCP实际exe | /proc/18672/exe → /bin/busybox |
| 实际版本 | BusyBox v1.33.2 (2025-03-15 06:53:27 UTC) |
| DHCP程序大小 | 460448 bytes |

运行中 DHCP 二进制 SHA-256：

```text
3c5e3d44950e85b1fec0e4bf077c3bd114624f499afee4fd982e6a189920b275
```

SDK 构建产物和 staging 产物均为 820556 bytes，其 SHA-256 为：

```text
8f1b076c9890886b92340bc182fa6ae9b85322741743bb423219bdd06f9f3744
```

比对采用 ELF32 段解析：板端与 SDK 的全部 22 个 SHF_ALLOC section 在类型、运行地址、大小和有效文件内容上完全一致，包含 `.text`（354592 bytes）、`.rodata`（80286 bytes）、`.data`（321 bytes）。NOBITS section 比较类型、地址与大小。该结果将运行代码和数据对应到 SDK 的 BusyBox 1.33.2 构建。

整文件 SHA-256 不同；使用现有工具链 `--strip-all` 或 `--strip-unneeded` 复现后也没有得到完全相同的整文件哈希。因此不把两份 ELF 描述为整文件一致，差异的具体生成步骤未进一步追查。

对应源码：

`/home/dawn/t113_tina5.0_v1.2/out/t113_i/evb1_auto_nor/openwrt/build_dir/target/busybox-default/busybox-1.33.2/networking/udhcp/dhcpd.c`

该 `dhcpd.c`、`arpping.c` 与 SDK 的 BusyBox 1.33.2 源码归档逐字节相同。构建 `.config` 包含 `CONFIG_UDHCPD=y`；SDK 包 Makefile 也声明 1.33.2。

板端 LinkG 程序与当前工程 `output/bin/arm/linkg` 整文件哈希一致：

```text
15fc6e1c31aafdd02c57843941bdcff32f061cc4cd436199b65c81437048127d
```

板端 `/app/current/modules/linkg_fast_nat.ko` 与工程 `output/lib/arm/linkg_fast_nat.ko` 文件哈希一致：

```text
209ed86ff0142a2bd80715138cad50c4dcfb2eff98734ccadb7bf2a5dcfb76f7
```

这是磁盘模块文件比对，不替代已加载内核文本的逐字节验证。`/proc/modules` 已确认 `linkg_fast_nat` 正在加载。

### 3.2 网络与源地址

| 接口或路由 | 当前值 |
| --- | --- |
| eth0 | 192.168.1.1/24 |
| lo组网管理地址 | 172.28.1.1/32 |
| linkg0 | 172.31.8.1/24 |
| wlan0内部地址 | 11.21.191.1/24 |
| 当前节点 | AP，节点1，1个直接Peer |
| 节点1与节点2子网 | 172.28.1.0/24、172.28.2.0/24，均由静态路由指向linkg0 |
| 本机管理地址路由 | local 172.28.1.1 dev lo table local |

`ip route get 172.28.2.1` 和 `ip route get 172.28.2.2` 均选择 `linkg0`，默认源为 **172.31.8.1**。因此不能要求所有本机未绑定连接都自动使用组网管理地址。

`ip route get 172.28.2.1 from 172.28.1.1` 确认显式组网源地址也有对应路由。

| 基线测试 | 结果 |
| --- | --- |
| HTTP GET http://172.28.1.1/ | 200，17208 bytes |
| HTTP GET http://192.168.1.1/ | 200，17208 bytes |
| Web cmd1001 | AP，node_id=1，peer_count=1 |
| Web cmd1015 | running与saved地址一致，pending_restart=false |
| ping -c 1 -W 2 -I 172.28.1.1 172.28.2.1 | 1发1收，约2.47ms |
| ping -c 1 -W 2 172.28.2.1 | 1发1收，约2.43ms |

以上证明当前地址布局下两种本机发起方式均可通信。未进行包捕获，默认源地址的结论来自路由查询；这些结果不代表任意主机号功能已实现或通过验收。

补测结束时 LinkG、udhcpd PID仍为18587、18672，进程启动时刻字段仍为3308456、3308514。

### 3.3 当前 DHCP 配置和真实租约

```text
start 192.168.1.2
end 192.168.1.254
interface eth0
max_leases 253
option subnet 255.255.255.0
option lease 60
option staticroutes 172.28.0.0/16 192.168.1.1
option msstaticroutes 172.28.0.0/16 192.168.1.1
```

当前 `default_gateway=false`，因此没有 Option 3；Option 121和249的下一跳均为实际Ethernet地址。

`/var/run/linkg/udhcp/lease-pool-v1`：

```text
linkg-lease-pool-v1 c0a80100 ffffff00 c0a80101 c0a80102 c0a801fe
```

读取到一条动态租约 **192.168.1.2**。这直接说明：如果把该节点网关改成 `.2`，必须处理该终端的地址占用。清空服务器租约文件不会使终端立即放弃现有地址。报告未记录租约MAC等无关信息。

## 4 Config结构与公共接口

### 4.1 配置结构

文件：`/home/dawn/project/linkg_v1/include/linkg/config/linkg_network_config.h`。

持久配置将 `struct in_addr ethernet_network` 替换为 `struct in_addr ethernet_ip`。节点编号、虚拟网络、Direct SNAT、DHCP和业务规则保持现有职责。网段和host_id只派生，不再保存互相可能矛盾的多份地址参数。

配置JSON表示实际IP，例如：

```json
{"node_id":2,"virtual_network":"172.28.0.0","ethernet_ip":"192.168.1.2"}
```

此片段仅展示地址字段，完整配置仍保留其他必要对象。

### 4.2 必须调整的函数

文件：`/home/dawn/project/linkg_v1/infra/config/linkg_network_config.c`。

| 函数 | 调整原因 |
| --- | --- |
| `_network_ethernet_network_validate` | 改实际IP校验，主机号1～254 |
| `_network_subnet_conflict_validate` | 由实际IP计算规范化/24再校验 |
| `linkg_network_config_validate` | 接入新的实际IP校验 |
| `linkg_network_config_parse` | 解析ethernet_ip |
| `linkg_network_config_to_json` | 序列化ethernet_ip |
| `linkg_network_config_get_ethernet` | 返回实际IP与固定/24 |
| `linkg_network_config_get_ethernet_network` | 返回IP按/24掩码派生的网段 |
| `linkg_network_config_is_direct_mode` | 派生网段与本节点虚拟子网比较 |
| `linkg_network_config_get_node_address` | 取消固定主机号，显式区分本机与对端 |

`_network_ipv4_network_parse`和`_network_ipv4_network_to_json`继续供网络基地址使用，不直接用于实际IP。默认地址由两份默认配置模板提供；`set_default`不应成为隐含固定网关来源。

接口建议，函数签名保持单行：

```c
int linkg_network_config_get_ethernet(const linkg_network_config_t *config, linkg_network_ipv4_config_t *ethernet);
int linkg_network_config_get_ethernet_network(const linkg_network_config_t *config, linkg_network_ipv4_config_t *network);
int linkg_network_config_get_local_virtual_address(const linkg_network_config_t *config, struct in_addr *address);
int linkg_network_config_get_node_address(const linkg_network_config_t *config, uint8_t node_id, uint8_t host_id, struct in_addr *address);
```

本机主机编号由运行配置派生；远端主机编号由该远端Node或拓扑快照提供。getter不回调整份配置校验，避免与冲突校验递归。

### 4.3 get_node_address全部调用点

现有6个生产调用点和1个单测调用点：

| 文件 | 函数与用途 | 处理 |
| --- | --- | --- |
| `/home/dawn/project/linkg_v1/service/network/linkg_network.c` | `_linkg_network_node_address_start`，本机lo地址 | 本机地址接口 |
| 同上 | `_linkg_network_node_address_stop`，删除本机lo地址 | 本机地址接口 |
| `/home/dawn/project/linkg_v1/service/web/handlers/web_handler_network_basic.c` | `_linkg_web_network_json`，本机状态 | 本机地址接口 |
| `/home/dawn/project/linkg_v1/service/web/handlers/web_handler_overview.c` | `_linkg_web_overview_append_node`，本机及远端 | 使用各节点真实host_id |
| `/home/dawn/project/linkg_v1/service/web/handlers/web_handler_uart.c` | `_uart_web_network_addresses`第一次调用 | 本机地址接口 |
| 同上 | 同函数第二次调用，假定节点示例 | 明确示例或使用实际对端，不能借用本机host_id |
| `/home/dawn/project/linkg_v1/test/unit/test_config.c` | `test_network_addresses_and_rules` | 修改接口并补多主机编号 |

`get_node_virtual_subnet`与`get_virtual_node_id`继续按节点编号工作，无需引入host_id约束。

### 4.4 直接访问配置ethernet_network的位置

| 文件 | 直接访问的函数或位置 |
| --- | --- |
| `/home/dawn/project/linkg_v1/include/linkg/config/linkg_network_config.h` | 结构定义 |
| `/home/dawn/project/linkg_v1/infra/config/linkg_network_config.c` | 冲突校验、validate、parse、to_json、get_ethernet、get_ethernet_network、is_direct_mode |
| `/home/dawn/project/linkg_v1/service/web/handlers/web_handler_network_basic.c` | `_linkg_web_network_addresses_equal`、`_linkg_web_network_json`、`_linkg_web_network_parse` |
| `/home/dawn/project/linkg_v1/www/js/pages/network_basic.js` | configOnly、readForm、writeForm、validateData、render、changeNotice、restart |
| `/home/dawn/project/linkg_v1/config/default_config_ap.json` | 默认网络对象 |
| `/home/dawn/project/linkg_v1/config/default_config_sta.json` | 默认网络对象 |
| `/home/dawn/project/linkg_v1/test/unit/test_config.c` | test_network_addresses_and_rules |
| `/home/dawn/project/linkg_v1/test/unit/test_config_transfer.c` | fixture |

### 4.5 同名派生网段字段保留

以下字段仍表示真正的网络基地址，不应随配置字段机械重命名：

| 文件 | 使用位置 |
| --- | --- |
| `/home/dawn/project/linkg_v1/core/nat/linkg_nat.c` | `_linkg_nat_build_context`、`_linkg_nat_build_driver_config` |
| `/home/dawn/project/linkg_v1/core/udhcp/linkg_udhcp.c` | `_linkg_udhcp_build_runtime_config`、`_linkg_udhcp_runtime_config_equal`、`_linkg_udhcp_ethernet_pool_changed`、`_linkg_udhcp_build_pool`、`_linkg_udhcp_lease_pool_prepare` |
| `/home/dawn/project/linkg_v1/core/nat/linkg_fast_nat_uapi.h` | Fast NAT子网参数 |
| `/home/dawn/project/linkg_v1/kernel/linkg_fast_nat/linkg_fast_nat_uapi.h` | 同上 |
| `/home/dawn/project/linkg_v1/kernel/linkg_fast_nat/linkg_fast_nat_config.c` | linkg_fast_nat_config_validate |
| `/home/dawn/project/linkg_v1/kernel/linkg_fast_nat/linkg_fast_nat_rules_common.c` | related_flow_create、uplink_fragment_requires_snat、ethernet_rx_reverse_snat、uplink_rx_reverse_snat、uplink_tx_source_snat |
| `/home/dawn/project/linkg_v1/kernel/linkg_fast_nat/linkg_fast_nat_rules_direct.c` | ethernet_rx_record_flow、ethernet_tx_source_translate |
| `/home/dawn/project/linkg_v1/kernel/linkg_fast_nat/linkg_fast_nat_rules_nat.c` | Ethernet RX、Hairpin、TUN RX、LOCAL_OUT、Ethernet TX、TUN TX的网段检查和NETMAP |

Config聚合、Route、NAT、DHCP、TUN、Network上下文中按值复制整个network结构的代码，编译后可继承新字段；不需要为结构透传新增另一套配置逻辑。`service/web/handlers/web_handler_network_traffic.c`继续通过统一序列化和解析保留地址字段。

### 4.6 工厂配置和配置事务

出厂配置路径为 `/app/current/config/linkgDefault.json`，用户配置路径为 `/app/linkgUser.json`。两份默认模板和实际部署的工厂配置统一使用目标结构。

`infra/config/config_codec.c`继续委托Network Config；`infra/config/linkg_config.c`的原子写入、读取、恢复出厂事务继续复用。`service/web/handlers/web_handler_config.c`通过统一getter取得导入后的管理地址，相关应答和测试同步更新。

升级安装及Supervisor确认事务没有网关末段算法，不需要因本功能改变其事务顺序。

## 5 固定主机编号清单

| 文件位置 | 现状 | 必须调整 |
| --- | --- | --- |
| `infra/config/linkg_network_config.c:27` | ETHERNET_GATEWAY_HOST_ID=1 | Ethernet采用实际IP |
| 同文件:28 | VIRTUAL_NODE_HOST_ID=1 | 本机组网地址使用派生host_id |
| 同文件get_ethernet/get_node_address | 按位OR固定1 | 统一地址接口 |
| `core/udhcp/linkg_udhcp.c:252` | 网关必须network+1 | 接受任意合法本机地址 |
| 同文件地址池 | 从2起、网关不能在池内 | 完整1～254，服务端排除自身 |
| `kernel/linkg_fast_nat/linkg_fast_nat_config.c:54` | host!=1 | 排除实际网关主机号 |
| `service/web/speedtest/web_speedtest.c:633` | 节点地址OR 1 | 本机运行态地址getter |
| `www/js/pages/network_basic.js:223` | concat([1]) | 使用输入主机号 |
| `www/js/pages/serial.js:158` | 无配置时172.28.1.1示例 | 通用提示或真实对端信息 |

路由示例终端固定`.10`时，在网关主机号也是10的场景会与网关相同，应选择另一个合法示例值。

`include/linkg/platform/linkg_system_resources.h`中的TUN网络172.31.8.0/24、Wi-Fi内部网络11.21.191.0/24保留。普通计数、Hash探测、状态枚举、序号与协议样例中的1不纳入修改。

## 6 Network Ethernet Route TUN

`service/network/linkg_network.c`在init缓存网络配置，通过get_ethernet向Ethernet传入实际IP。`modules/ethernet/linkg_ethernet.c`的init接收IP和掩码，未固定第四段，模块生命周期可复用。

NAT模式继续把本机组网访问地址按/32加到lo；Direct模式Ethernet已有该地址，继续不额外配置lo。启动、停止与错误清理均使用同一份运行快照。

`core/route/linkg_route.c`按节点建立/24静态路由，Netlink只使用目标和输出接口，没有固定`.1`下一跳，也未设置RTA_PREFSRC。Direct本地子网仍由Ethernet直连路由管理；NAT本地子网保留现有到TUN的路由。

`core/tun/linkg_tun.c::_linkg_tun_resolve_destination_node_id`按虚拟地址第三段取节点编号，第四段只拒绝0和255；无需为新主机号新增转发规则。

| 模块 | 处理边界 |
| --- | --- |
| Ethernet | 既有实际IP配置与生命周期，验证 |
| Route | 节点/24，不改算法 |
| TUN | 按第三段路由，不改算法 |
| Transport/Scheduler | 节点、Path、序列和调度，不引入host_id判决 |
| Probe/Switch | 承载端点、质量和计划，不改切换条件 |
| Wi-Fi/Cellular内部地址 | 保留，不与Ethernet主机号耦合 |

本机未绑定连接的源选择已由实板证明可能为内部TUN地址，现有SNAT支持该来源。需要精确监听组网管理地址的服务使用统一getter显式绑定，不因本功能顺带增加路由首选源策略。

## 7 Fast NAT全路径

### 7.1 本机地址识别

文件：`kernel/linkg_fast_nat/linkg_fast_nat_config.c`，函数`linkg_fast_nat_local_virtual_endpoint`。

```c
return host != (ntohl(config->ethernet_ip) & host_mask);
```

在两侧固定同一/24掩码、实际Ethernet IP通过主机地址校验的条件下，这个调整正确。当前主机号留给Linux本机协议栈，其他合法主机号进入普通终端映射，包括主机号1。

该函数前面的host_usable继续排除网络和广播地址。本机组网地址还必须实际配置在lo或Direct Ethernet上；仅改判断不能替代地址配置。

### 7.2 逐方向结论

| 路径 | 现有函数或机制 | 结论 |
| --- | --- | --- |
| Ethernet RX | reverse_snat、related、record_flow、hairpin | Hairpin使用本机地址识别；其他使用实际元组 |
| TUN RX | protocol_helper、tun_rx_destination_netmap | 管理地址排除，普通终端保留主机位映射 |
| LOCAL_OUT | local_out_destination_netmap、ip_route_me_harder | 排除本机新地址后保留本地访问；终端映射继续重路由 |
| Ethernet TX | ethernet_tx_source_translate | SNAT目标已使用config->ethernet_ip |
| TUN TX | source_netmap、MSS clamp | 保留主机位，无固定1 |
| Uplink TX | uplink_tx_source_snat | 使用实际Ethernet IP及上行接口地址 |
| Uplink RX | uplink_rx_reverse_snat | 既有Mapping恢复，无固定1 |

NAT模式访问管理地址时，Destination NETMAP跳过本机地址，Linux local路由将原目的地址交给本地协议栈。Direct模式直接使用Ethernet本地地址，无需建立另一套映射。

### 7.3 Flow Related RTSP与UAPI

已检查 `kernel/linkg_fast_nat/` 的config、main、rules_nat、rules_direct、rules_common、flow、mapping、related、rtsp、utils及头文件中的地址语义。除本机主机号判断外，没有发现第二处用固定1表示网关的逻辑。

Flow/Mapping使用完整地址与端口；Related收包接收实际gateway_ip；related_flow_create复用local_virtual_endpoint。RTSP的RTP/RTCP状态来自实际包和端口。Direct SNAT开关保留现有机制。无需新增映射表。

用户态和内核UAPI已有ethernet_network、local_virtual_subnet与完整ethernet_ip，参数充分，结构与IOCTL版本可保持不变。两份UAPI定义保持一致。内核源码修改后重新编译对应模块。

## 8 DHCP实际源码与最小修改

目标地址池固定覆盖`.1～.254`，排除当前LinkG地址，`max_leases=253`，不按网关位置切割地址池。

实际源码位于第3.1节的BusyBox 1.33.2构建树，主要实现集中在`networking/udhcp/dhcpd.c`。

| 路径 | 源码位置或函数 | 当前行为 |
| --- | --- | --- |
| 自动空闲分配 | find_free_or_expired_nip，约270～336行 | 跳过服务器IP、网络/广播和静态保留地址 |
| 自动过期候选 | 同函数 | 来自已排除服务器IP的遍历，并做ARP检查 |
| 已有动态租约 | send_offer，约723行 | 直接复用，即使过期；未再次排除服务器IP |
| 客户端指定IP | send_offer的requested_nip分支 | 检查池范围和占用；未排除服务器IP |
| 静态租约 | get_static_nip_by_mac、send_offer | 直接返回/使用，无自身IP保护 |
| REQUEST续租重绑定 | dhcpd_main的DHCPREQUEST分支，约1172行 | 请求匹配租约即ACK |
| ACK | send_ACK，约802行 | 未最终拒绝服务器自身地址 |
| 文件租约 | read_leases，约505行 | 检查范围和静态关系，未排除服务器IP |
| ARP | nobody_responds_to_arp、arpping | 不是全部请求路径的统一保护 |

可达问题路径：完整池内的网关地址被客户端以Option50请求；没有对应动态租约时，send_offer可选择该地址并创建临时租约；随后的REQUEST匹配租约，send_ACK可确认。因此只修改LinkG地址池生成不够。

最小修改保持同一udhcpd服务：

1. LinkG `_linkg_udhcp_build_pool`接受合法实际网关，生成完整1～254和253个租约槽。
2. `send_offer`的已有租约、指定请求、静态候选均排除服务器自身地址。
3. `read_leases`不载入服务器地址；确保读租约前服务器IP已确定。
4. DHCPREQUEST/`send_ACK`最终地址检查，阻止续租和静态伪租约确认服务器地址。
5. 对把服务器地址配置成静态租约的情况明确拒绝，不用伪造MAC或租约占位。

当前初始化顺序为`read_leases`在`udhcp_read_interface`之前；LinkG启动参数没有-I。在过滤读入租约前，应先取得服务器IP，不能仅增加一次与尚未初始化server_nip的比较。

补丁放入实际使用的BusyBox源码包补丁目录，不只改临时build_dir。服务端ARP分配逻辑与客户端`CONFIG_UDHCPC_ARPING`是不同配置语义。

LinkG `_linkg_udhcp_lease_pool_prepare`的持久标识包含实际Ethernet IP，主机号改变会触发租约清理；`_linkg_udhcp_ethernet_pool_changed`也比较实际IP。Option3、121、249已从实际Ethernet地址生成，复用即可。仅开关DHCP/默认网关时仍使用当前已生效的地址快照。

## 9 Node Discovery与拓扑

### 9.1 必须涉及的文件

| 文件 | 调整 |
| --- | --- |
| `/home/dawn/project/linkg_v1/include/linkg/core/node/linkg_node.h` | Node信息增加uint8_t host_id |
| `/home/dawn/project/linkg_v1/app/linkg_main.c` | _linkg_app_build_local_node调用地址helper派生host_id |
| `/home/dawn/project/linkg_v1/core/node/linkg_node.c` | _linkg_node_info_valid校验1～254；注册/快照复用完整结构复制 |
| `/home/dawn/project/linkg_v1/core/discovery/discovery_types.h` | Report继承Node字段，拓扑条目扩展 |
| `/home/dawn/project/linkg_v1/core/discovery/discovery_internal.h` | 内部拓扑存Node ID+Host ID |
| `/home/dawn/project/linkg_v1/include/linkg/core/discovery/linkg_discovery.h` | 对外拓扑快照同步扩展 |
| `/home/dawn/project/linkg_v1/core/discovery/discovery_wire.c`及.h | 编解码、长度、偏移、版本 |
| `/home/dawn/project/linkg_v1/core/discovery/discovery_validate.c` | Report和拓扑host_id校验 |
| `/home/dawn/project/linkg_v1/core/discovery/discovery_peer.c` | 新Session提交前更新Node元数据 |
| `/home/dawn/project/linkg_v1/core/discovery/discovery_peer_runtime.c` | 注册/更新/离线过程保持地址信息一致 |
| `/home/dawn/project/linkg_v1/core/discovery/discovery_topology.c` | AP构造、STA应用、版本与失效 |
| `/home/dawn/project/linkg_v1/core/discovery/linkg_discovery.c` | 快照复制新增字段 |
| `/home/dawn/project/linkg_v1/core/discovery/discovery_wifi.c`、discovery_cellular.c | 宏控制的报文缓冲区和收发长度核对 |

`linkg_node_register_peer`已能在角色一致且slot有效时执行`slot->info = *info`，可复用，不增加元数据专用线程。

### 9.2 同编号修改地址后重启

当前 `_linkg_discovery_restart_peer_locked`重置Path、Switch和Transport后替换Report，Node对象保留。该路径不会自然调用Node重注册，也不因地址改变推进AP拓扑版本。

必须在接受新Session时：更新Node完整信息，处理返回错误，提交Report；AP发现host_id变化后递增Topology Revision。节点数量不变也要让其他STA收到新地址。

同Session内host_id按本轮生命周期保持不变；相同或更小Revision不得替换为其他主机号。新Session按既有过滤接受新信息。被替代会话迟到包、节点离线、AP会话变化继续使用已有Session和拓扑机制，不新增状态机。

离线时撤销可展示地址有效性；为路由清理重试而保留的内部条目不能被当作在线节点继续展示。

### 9.3 报文布局

Report增加1字节host_id。AP拓扑条目由1字节node_id变为2字节node_id+host_id；逐字段编码，不发送C结构体内存。

| 报文组成 | 目标长度 |
| --- | ---: |
| Report payload | 58B |
| STA Report含8B头与6B MAC | 72B |
| AP Sync固定payload | 70B |
| 单拓扑成员 | 2B |
| AP Sync最多16个STA总长 | 110B |
| Peer Leave | 25B，可保持 |

Discovery统一使用明确的新Wire版本。Wi-Fi/Cellular的缓冲区多使用长度宏，宏更新后同时核对严格长度检查、MAC偏移、最大节点数和截断处理。成员统一使用同一协议版本。

## 10 Web AT串口测速与运行态

| 文件或功能 | 必须处理 |
| --- | --- |
| service/web/handlers/web_handler_network_basic.c | addresses_equal比较实际IP；parse/json统一字段；只改第四段也判完整重启 |
| www/view/network_basic.html及www/js/pages/network_basic.js | 四段输入、校验、Direct/NAT、预览、dirty、请求与跳转 |
| service/web/handlers/web_handler_overview.c | 本机取运行配置，直接Peer取Node快照，间接节点取拓扑host_id |
| service/web/speedtest/web_speedtest.c | _linkg_web_speedtest_local_overlay去掉自行OR 1，使用运行配置helper |
| service/web/handlers/web_handler_uart.c | 本机提示地址更新；对端不得用本机主机号猜测 |
| www/js/pages/serial.js | 真实地址与示例提示语义一致 |

`service/uart/uart_route.c::_uart_route_wait_for_peer`已从运行网络解析第三段判断节点上线；转发目的IP由用户规则提供，保持原值。主机号1可以是普通终端，不自动批量改写用户的转发目标。

当前AT Handler未提供独立的Ethernet地址配置命令，无需增加新AT命令。集成脚本board_short_check、rf_manual_scan_monitor、rf_scan_observation、rk_video_dhcp_test、switch_t0_baseline、uart0_loopback_test中的板端固定IP属于测试环境，应参数化或按测试配置使用。

`linkg_network_get_running_config`已提供本轮运行地址。概览、测速、串口在线判断保留该来源；Route/NAT/DHCP继续用本轮缓存。地址保存后、完整重启前，停止清理、监听和状态查询仍使用正在生效的地址。基础网络现有动态DHCP分支从运行快照复制地址，这个边界应保留。

## 11 实施顺序与验收

### 11.1 分阶段顺序

1. Config实际IP结构、校验、默认文件、派生接口和调用方。
2. Ethernet/lo地址生命周期、fastnat本机地址识别、完整DHCP池及BusyBox排除补丁。
3. Node host_id、Discovery报文、拓扑快照、新Session更新和版本推进。
4. Web输入预览、概览、串口提示、测速绑定与重启重连。
5. 主机回归、应用及内核模块编译、板端端到端验收。

### 11.2 回归清单

- 主机号1、2、10、127、254；拒绝0、255；地址/网段字节序、重叠与保留网络校验。
- NAT与Direct；保存后运行地址不变；完整重启生效；停止和启动失败清理。
- 网关为2时，终端1可映射；网关为254时完整池仍可用；不同节点使用不同主机号。
- DHCP自动分配、Option50请求网关、已有/过期租约、REQUEST、续租、重绑定、静态租约、ARP冲突、253个租约槽及Option3/121/249。
- 网关改变后的租约标识清理；终端已占用目标地址的处理。
- 远端访问管理地址、远端访问普通终端、本机发起、终端发起、Hairpin、LOCAL_OUT、反向SNAT、Uplink。
- TCP、UDP、ICMP、RTSP TCP/UDP与RTP/RTCP；Direct SNAT开关。
- 同编号新Session改变host_id、Node缓存更新、AP拓扑版本推进、STA经AP访问另一STA。
- 重复/乱序/过期Report、AP重启、节点离线、拓扑清理失败后重试。
- 0、1、16个STA的编解码，非法主机号、重复节点、报文截断和版本检查。
- 概览三类节点地址、串口目标保持、测速服务端监听、页面新地址链接、路由示例避免与网关重合。

优先扩展现有test_config、test_config_transfer、test_wire_protocols、test_node_path、test_web_speedtest；新增Discovery生命周期和DHCP全分配路径覆盖。Transport、Scheduler、Probe和Switch执行回归，不改变其算法。

## 12 已补齐结论与实现后待验证项

| 项目 | 当前证据 |
| --- | --- |
| 板端实际DHCP版本与入口 | 已定位1.33.2、PID、exe和argv |
| 对应SDK源码 | 22个运行时分配section一致；版本、构建配置一致 |
| 当前实际DHCP池及选项 | 已读取运行文件 |
| 当前租约中目标地址占用 | 已发现192.168.1.2租约 |
| Linux本机管理local路由 | 已确认 |
| 默认与显式源的基线路由和通信 | 已确认；各1次单包成功 |
| 实际LinkG和fastnat磁盘文件来源 | 与工程产物整文件哈希一致 |
| 任意主机号的端到端功能 | 待实现后验证，未修改板端地址 |
| DHCP指定请求网关的运行复现 | 本轮未向生产DHCP发送伪请求；当前判断来自已定位的实际运行代码 |
| NAT/Direct、RTSP、Hairpin新地址测试 | 待实现后的专项验收 |
| 全部未绑定业务的实际源地址 | 依业务和路由，不作统一管理源地址假设 |
| 目标地址已被静态或动态终端占用 | 需现场释放或调整终端，不能把清租约等同于回收客户端地址 |

本轮仅新增本报告。主工程功能代码、SDK源码、板端配置、地址和服务生命周期均未改变；没有Git提交。
