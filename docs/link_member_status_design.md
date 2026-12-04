# LinkG 成员链路信息归集设计

本次调整把 AP 和 STA 的逐对端链路信息集中到“链路切换”。AP 支持按节点查看或全部平铺；STA 继续显示直接 AP 的一套详情。Wi-Fi 页删除对端详情，5G 页删除逐节点探测时延。用户界面不显示 PHY、累计收发计数、累计失败次数，也不增加这些指标的展开入口。

设计基线：2026-12-04，/home/dawn/project/linkg_v1，提交 d325487。本文是待实现设计；当前不改功能代码，不部署设备。工作区已有 output/bin/arm/linkg 改动，实施时必须保留并明确其归属。

## 1 已确认的展示规则

| 内容 | 最终规则 |
| --- | --- |
| AP 成员范围 | 当前 AP 已注册的直接 STA，不含 AP 自己，最多 16 个；不展示任意 STA 两两之间的链路 |
| STA 成员范围 | 当前直接 AP，最多一个 |
| 节点排序 | 数字降序，例如 12、9、3，不按字符串排序 |
| 默认方式 | AP 默认“收起”，使用节点页签，只显示选中节点 |
| 平铺方式 | “平铺”显示全部成员，每个成员独立一张完整卡片，仍按节点编号降序 |
| 配置位置 | 既有配置区在最上方；现有实时业务保护仍仅适用于 STA，不扩大 AP 配置权限 |
| 双链路布局 | 每个成员内部 Wi-Fi 在左、5G 在右，概况、质量、探测分别对齐 |
| Wi-Fi 信号 | 本机接收到当前对端的信号；AP 按所选 STA 匹配 RSSI |
| 5G 信号 | 对端模组自身的 RSRP；AP 看对应 STA 的，STA 看直接 AP 的 |
| 发送与接收速率 | 当前打开页面设备的本机视角；包括当前 Path 统计覆盖的 LinkG 帧，不冒称仅用户业务载荷 |
| 上行丢包 | 固定为 STA 到 AP |
| 下行丢包 | 固定为 AP 到 STA |
| 业务标签 | 表示本机向所选节点发送时生效的业务分配；冗余业务在两个链路均标记“冗余” |
| 本机 5G 信息 | 仍可在 5G 配置页查看，不用它代替链路切换中的对端信号 |
| 需要删除的显示 | PHY、驱动累计收发字节、累计包数、累计失败次数、对端 MAC、连接时长、最近活动；不迁移到隐藏面板或浮层 |
| 需要保留的底层数据 | 原有累计计数、物理速率采集及质量观测，保留供计算、诊断和既有逻辑使用 |

每条链路主区域保持五项：信号、发送速率、接收速率、上行丢包率、下行丢包率。下面保留实时、视频、普通数据三类业务的可达状态和往返时延。界面不显示采集周期、探测周期、统计样本数等实现细节。

5G 信号表示对端接入蜂窝基站时的无线条件，不是 AP 与 STA 之间的直接无线信号。它只用于本次状态展示，不增加新的切换判决条件。

## 2 最新源码已有能力

| 已有位置 | 当前事实 | 本次复用方式 |
| --- | --- | --- |
| core/switch/switch_observation.c | STA 每 250 ms 采集观测；已有流量差分、接收端真实丢包和三类 Probe | 保留原有采样及 Policy 输入；展示模块独立读取已有 Path/RX 累计快照 |
| core/switch/switch_report.c | AP 每 250 ms 按 STA 采集质量并向 STA 发送 QUALITY_REPORT | 保留策略必需的报文内容和发送频率；展示模块独立读取 Path/RX 累计快照 |
| core/switch/switch_internal.h | Peer 已有 used、peer_node_id、generation；AP/STA 有各自运行状态 | 新增展示专用缓存，按成员与 Path 实例隔离 |
| include/linkg/modules/wifi/linkg_wifi_status.h | AP 保存逐 STA 的 MAC、RSSI、PHY 和累计驱动统计 | 从现有无线状态快照匹配 RSSI，不触发驱动重采样 |
| include/linkg/modules/wifi/linkg_wifi_link.h | 有逐成员 received_packets 和 confirmed_lost_packets | 复用真实接收计数 |
| include/linkg/modules/cellular/linkg_cellular_link.h | 有同语义的蜂窝接收计数 | 与 Wi-Fi 使用同一展示计算规则 |
| include/linkg/core/probe/linkg_path_probe.h | linkg_path_probe_get_peer_snapshot 可按成员取得两条 Path 的三类探测 | 补 AP 展示，复用已有探测，不新增主动 Probe |
| include/linkg/modules/cellular/linkg_cellular_status.h | serving_cell 有 rsrp_valid、rsrp_dbm、updated_ms | 只读本机信号快照，生成对端上报 |
| modules/cellular/control/cellular_status.c | CELLULAR_STATUS_RADIO_INTERVAL_MS 当前为 5000 ms | 信号过期阈值必须覆盖正常五秒采样周期 |
| core/discovery/discovery_types.h | 已有双方 Discovery session_id，表示运行会话 | 增加受控只读查询，校验新增报文来源与目标会话 |
| core/discovery/discovery_peer_runtime.c | 远端会话变更时移除 Switch Plan、注销 Path 并重置 Transport Peer | 在既有生命周期中清理展示缓存，不另建重连系统 |
| include/linkg/core/discovery/linkg_discovery.h | 已有按节点查询授权 Wi-Fi MAC 的接口 | 用节点身份匹配 AP 驱动对端，避免按数组下标或猜 IP 归属 |
| service/web/handlers/web_handler_switch_status.c | cmd 1003 当前按 sta/ap 两种不同 JSON 输出，AP 信息较少 | 改为统一 members 列表 |
| www/js/pages/switch_status.js | STA 有完整双列详情，AP 为简表；已有业务分配和冗余标签处理 | 提取共用成员详情渲染，保持已有语义 |
| www/js/pages/link_cellular.js | 当前校验强制要求 data.path.peers，并调用 renderPeers | 删除页面时同时修改校验和调用，不能只删 HTML |
| www/js/pages/switch_status.js | 当前 renderLoss 把所有无效状态显示为 0.0%，title 写死约 250 ms | 区分“正常无业务”和“尚未取得数据”，删除周期和包数提示 |

AP 已有上行真实丢包和逐节点累计计数，但当前 Switch 对外状态没有完整发布这些指标。AP 缺少 STA 接收端的下行真实丢包回报，以及 STA 自身的 5G 信号。STA 当前 5G 信号直接取本机快照，也需要改为对端来源。

## 3 模块结构

新增 core/switch/switch_member_status.c 和 switch_member_status.h，专门管理展示统计、对端状态回报及其生命周期。它不负责 AT、不创建线程、不产生新 Probe、不修改 Plan，也不把新增对端信号写进 Policy Observation。

数据流为：

1. 蜂窝模块维护本机信号快照，Wi-Fi 模块维护本机无线快照。
2. 新增 switch_member_status 模块从 Switch Worker 每秒独立读取已有 Path/RX 累计快照，并自行维护展示差分、接收统计 epoch 和失效时间。STA Observation、AP Report、Policy、Verify 的采样基线和算法不被推进或修改。读取既有累计计数不触发驱动采样、AT 查询或新 Probe。
3. Member Status 在既有 Switch Worker 内到期运行，形成显示统计，并发送本机信号与接收计数。
4. 对端收到 MEMBER_STATUS 后校验身份、会话、序号和字段，保存为远端显示缓存。
5. switch_status.c 把本机显示缓存、对端显示缓存、最新 Plan 和 Path 状态复制为统一成员快照。
6. Web cmd 1003 只序列化快照，前端一次请求取得成员列表。

建议内部函数签名如下，实施时沿用项目命名与错误码约定：

    int linkg_switch_member_status_process(uint64_t now_us);
    uint64_t linkg_switch_member_status_next_deadline_locked(void);
    int linkg_switch_member_status_receive(uint8_t peer_node_id, uint32_t message_id, const linkg_switch_wire_member_status_t *report);
    void linkg_switch_member_status_reset_locked(uint8_t peer_node_id, linkg_link_access_t access);

Discovery 新增只读会话快照接口，同时返回本机和指定直接 Peer 的 session_id；不公开内部 Peer 指针，不依靠远端绝对时钟。只有当前在线、会话未关闭的直接 Peer 才能查询成功。

新增 linkg_discovery_session_snapshot_t 保存 local_session_id 和 peer_session_id 两个 uint64_t，接口签名保持单行：

    int linkg_discovery_get_session_snapshot(uint8_t peer_node_id, linkg_discovery_session_snapshot_t *snapshot);


### 3.1 保持既有判决不变

现有 QUALITY_REPORT 继续承载 AP 到 STA 的质量反馈，供 STA 切换使用。其 148 字节 Payload、156 字节总长及 250 ms 周期保持不变。新增 MEMBER_STATUS 双向复用，专门为展示传递信息。

这与“给 QUALITY_REPORT 再加信号字段”相比，多一个独立消息类型，但避免修改现有策略报文的格式和输入。STA、AP 都可用同一收发处理和数据有效性逻辑。

新的展示采样器不得复用并推进 Policy、Verify 或原 QUALITY_REPORT 的差分基线。即使 Web 不打开，已有切换仍按原方式运行。

### 3.2 Worker 调度与锁

Member Status 默认每 1000 ms 运行一次，加入 switch_runtime.c 的 due 处理和 poll deadline；不补跑错过的历史周期。AP 按成员发送，STA 只向直接 AP 发送。页面切换节点、收起、平铺均不改变后台频率。

处理步骤遵循“锁内复制身份与代际，锁外读取外部快照或发送，锁内核对代际后提交”。持有 g_switch.lock 时禁止查询 Discovery、Cellular、Wi-Fi、Node、Link Manager 或执行 Scheduler 提交。

Discovery 已存在持有自身锁后调用 Switch 的路径，不能形成 Switch 锁到 Discovery 锁的反向嵌套。状态查询只按值复制缓存，不调用 AT、驱动采样或等待报告。

AP 本机蜂窝快照每轮只取一次，复用于所有目的 STA。Wi-Fi 状态每轮也只取一次快照；通过节点授权 MAC 匹配各 STA，不重复读驱动。

## 4 新增成员状态报文

### 4.1 传输选择

在现有 Switch Wire 中新增类型 MEMBER_STATUS，建议值为 6，TYPE_COUNT 变为 7。现有五类消息布局和 Wire version 1 保持不变；这是新增消息，不重新定义旧消息。新报文长度为 104 字节，小于现有 WIRE_MAX_SIZE 156 字节，补充静态断言即可。

复用现有 Switch 控制报文发送路径：REALTIME 类、冗余提交到当前可用 Path。当前 switch_rx.c 只接收 REALTIME 控制报文，保持该约束，不为显示放宽通用接收条件。重复到达的 MEMBER_STATUS 用消息序号消重。

不新增端口、Socket、服务进程、请求响应事务或每个浏览器的采集任务。应用层 Payload 每成员每方向每秒 104 字节；双 Path 都可用时可发送两份，预算需另计 Transport、UDP、IP 等头部。AP 16 个成员时，每方向的应用层发送量上限约 3.25 KiB/s，实施测试确认实际开销。

### 4.2 精确布局

所有整数显式按网络字节序编解码，不 memcpy 本机结构体到 Wire。公共头沿用 8 字节 version、type、length、message_id，message_id 非零。

| 偏移 | 长度 | 字段 |
| --- | --- | --- |
| 0 | 8 | 既有 Switch 公共头 |
| 8 | 8 | sender_session_id，发送方当前 Discovery 会话 |
| 16 | 8 | receiver_session_id，目标当前 Discovery 会话 |
| 24 | 4 | signal_flags，bit 0 为信号样本有效，其余位为零 |
| 28 | 4 | rsrp_dbm，有符号补码整数 |
| 32 | 4 | signal_age_ms，原始蜂窝信号样本年龄 |
| 36 | 4 | reserved，固定为零 |
| 40 | 32 | Wi-Fi RX 统计块 |
| 72 | 32 | Cellular RX 统计块 |

每个 RX 统计块如下：

| 块内偏移 | 长度 | 字段 |
| --- | --- | --- |
| 0 | 4 | flags，bit 0 为该 RX 累计统计有效 |
| 4 | 4 | counter_epoch，接收统计实例编号，零为无效 |
| 8 | 4 | sample_age_ms，本次接收统计快照年龄 |
| 12 | 4 | reserved，固定为零 |
| 16 | 8 | received_packets，累计成功接收帧数 |
| 24 | 8 | confirmed_lost_packets，累计确认丢失帧数 |

没有总采样数在线字段；接收总样本由 received 和 confirmed_lost 相加得出。不能把 confirmed_lost 错当成 received 的子集。

信号无效时发送 flags=0、rsrp_dbm=0、age=UINT32_MAX。RX 无效时 flags=0、epoch=0、计数为零、age=UINT32_MAX。发送端编码为规范值，接收端校验长度、保留位、标志和规范无效表示；有效 RSRP 必须处于设计允许的负 dBm 范围，实施统一定义 -200 至 0，仅作报文数值检查，不作质量阈值。

### 4.3 身份与序号

接收方仅接受当前注册的直接 Peer 发来的合法 SWITCH 报文，保留现有 source_node_id 必须等于 peer_node_id 的检查。

sender_session_id 必须等于 Discovery 当前保存的对端会话；receiver_session_id 必须等于本机当前会话。接收后在提交缓存前再次核对 Peer generation。这样同编号设备重启、AP 重启和旧 UDP 延迟到达不会复活旧状态。

每个 Peer 保存 MEMBER_STATUS 最近接收序号。按现有 32 位半区间规则处理递增和回绕，拒绝重复及旧序号；Discovery 会话或 Peer generation 改变时清空序号基线。现有质量报告和控制事务的接收序号不被新报文覆盖。

## 5 统计与时间规则

### 5.1 实例与累计计数

counter_epoch 属于发送端“当前 Peer 的当前接收 Path”展示统计实例。以下事件增加实例号并清理本地及远端差分基线：

- Peer 创建、注销或 Discovery 会话改变。
- Path 关闭、退役、重新建立或 Link 运行实例改变。
- 接收统计模块重新初始化。
- 发现累计计数回退。

实例号零保留为无效。不能只用 Link ID 区分实例，因为同一 Link 上的单个 Peer RX 统计也可能重置。Path 生命周期回调必须显式使实例失效；计数回退仅作补充检测，不能取代该回调。

两端使用各自的实例号；AP 不把 STA 的 counter_epoch 与 AP 本地 Link ID 比较。

### 5.2 显示窗口

新的展示管理使用独立基线，默认约 1000 ms 形成一次结果：

    received_delta = received_now - received_previous
    lost_delta = lost_now - lost_previous
    sample_delta = received_delta + lost_delta
    loss_permille = lost_delta * 1000 / sample_delta

仅在同一有效实例、计数单调且 elapsed 为正时计算。第一次快照、实例改变或计数回退只建立基线，显示 pending，不把历史累计量算入当前窗口。比例和速率计算使用安全乘除及饱和处理，避免 64 位中间乘法溢出。

丢失回报不会漏掉其间接收计数，下一条累计报告形成较长的实际窗口。基线跨越回报失效期限时重新建立，不把很久以前的差分冒充当前速率或丢包。

AP 上行真实丢包取 AP 本地 RX，AP 下行真实丢包取 STA 回报 RX。STA 上行取 AP 回报 RX，STA 下行取 STA 本地 RX。发送队列溢出始终不能替代接收端真实丢包。

当前收发速率均使用本机对应 Path 的累计 tx_bytes/rx_bytes 差分，不能用物理速率、驱动总吞吐或两个接入相加的 Peer 总速率代替。展示差分不能推进已有策略采样器。

### 5.3 有效期

| 项目 | 设计初值 | 规则 |
| --- | --- | --- |
| 展示回报周期 | 1000 ms | 加入既有 Switch Worker，界面不展示周期 |
| MEMBER_STATUS 接收有效期 | 3000 ms | 到期后远端展示信息失效，不影响当前 Policy 输入 |
| RX 原始快照有效期 | 3000 ms | 只转发当前实例内的新鲜快照 |
| 对端 5G 信号样本有效期 | 15000 ms | 覆盖正常 5000 ms 采样周期；同时受回报接收有效期约束 |
| Wi-Fi RSSI | 沿用无线状态现有有效性和新鲜度常量 | 每节点匹配后判定，不刷新驱动源时间 |
| Probe | 沿用 Path Probe 和现有 Web 的有效性、新鲜度规则 | 超时为不可达，尚未采集与本地提交失败不能伪装成不可达 |

发送方使用与源 updated_ms 相同的时钟计算 signal_age_ms。接收方用本机单调时钟记录收到回报的时刻，再计算“上报时样本年龄 + 本机接收后经过时间”。禁止直接比较两台设备的绝对单调时间。该年龄不校正网络在途时间，不是严格的跨机同步采样时间。

同一信号值可以多次上报，但其样本年龄必须继续增加；不得每发一次就重新记作新采样。

### 5.4 无业务与未知

API 对丢包明确输出 state：

| state | 含义 | 页面 |
| --- | --- | --- |
| sampled | 当前实例有新鲜窗口且有样本 | 按 loss_permille 显示，例如 0.0% |
| idle | 统计正常、窗口有效，但没有接收或确认丢失的新包 | 0.0% |
| pending | 尚未收到回报或正在建立基线 | -- |
| stale | 数据过期 | -- |
| unavailable | Path 或采集模块当前不可用 | -- |

这保留已确认的“正常无业务显示 0.0%”要求。不能把“对端从未上报”也当成“正常无业务”。信号缺失显示 --，绝不回退成本机信号。真实 RTT 不可达显示“不可达”和 --；未取得结果显示“待观测”和 --。

## 6 统一成员快照与接口

保留 cmd 1003 和既有 HTTP envelope。重构其 data 为 schema_version=2 的统一 members 列表，不保留旧 sta/ap 双结构的前端兼容分支。两种角色使用同一成员详情结构。

- role 来自实际运行 Switch 角色。
- local_node_id 来自 Network 当前运行配置，而非尚未应用的已保存配置。
- AP 返回当前已注册直接 STA；STA 返回当前直接 AP。
- members 按 node_id 数字降序；member_count 必须等于数组长度。
- Plan 从当前 Peer 生效计划复制，不使用一秒前的显示缓存替代最新计划。
- 不暴露驱动累计计数、PHY、诊断事务编号或采集周期。
- 接收累计计数留在 Switch 内部和 Wire，避免让前端处理 64 位计数精度与重置。
- linkg_switch_get_status 继续只复制缓存；GET 不采样、不发送上报、不执行 AT。
- 既有策略接口 1039/1040 保持职责和行为。

下面为单成员成功响应示例，数值仅为结构示例：

~~~json
{
  "cmd": 1003,
  "code": "ok",
  "data": {
    "schema_version": 2,
    "role": "ap",
    "local_node_id": 1,
    "member_count": 1,
    "members": [
      {
        "node_id": 2,
        "role": "sta",
        "plan": {
          "valid": true,
          "services": {
            "realtime": {"mode": "single", "primary": "wifi", "secondary": "cellular"},
            "video": {"mode": "single", "primary": "wifi", "secondary": "cellular"},
            "data": {"mode": "single", "primary": "wifi", "secondary": "cellular"}
          }
        },
        "wifi": {
          "state": "available",
          "signal": {"valid": true, "source": "local_rx", "dbm": -52, "age_ms": 300},
          "traffic": {"valid": true, "tx_bps": 2300, "rx_bps": 7800, "age_ms": 100},
          "loss": {
            "uplink": {"state": "sampled", "loss_permille": 0, "age_ms": 100},
            "downlink": {"state": "idle", "loss_permille": 0, "age_ms": 100}
          },
          "probes": {
            "realtime": {"state": "reachable", "rtt_us": 2030, "age_ms": 300},
            "video": {"state": "reachable", "rtt_us": 1990, "age_ms": 300},
            "data": {"state": "reachable", "rtt_us": 2150, "age_ms": 300}
          }
        },
        "cellular": {
          "state": "available",
          "signal": {"valid": true, "source": "peer_modem", "dbm": -105, "age_ms": 2200},
          "traffic": {"valid": true, "tx_bps": 766, "rx_bps": 0, "age_ms": 100},
          "loss": {
            "uplink": {"state": "sampled", "loss_permille": 0, "age_ms": 100},
            "downlink": {"state": "sampled", "loss_permille": 0, "age_ms": 100}
          },
          "probes": {
            "realtime": {"state": "reachable", "rtt_us": 146900, "age_ms": 300},
            "video": {"state": "reachable", "rtt_us": 89800, "age_ms": 300},
            "data": {"state": "reachable", "rtt_us": 75500, "age_ms": 300}
          }
        }
      }
    ]
  }
}
~~~

link.state 为 available、unavailable、disabled、pending。disabled 表示配置关闭；available 仍按真实 Path 与既有可用性证据判定，不能由“信号存在”推断。有效信号与 Path 是否可用分别表达，例如蜂窝 Path 关闭但对端仍可经 Wi-Fi 回报其模组信号。

无效 signal 的 dbm 为 null；无效 traffic 的数值为 null；未知丢包的 loss_permille 为 null；不可达或未知 Probe 的 rtt_us 为 null。有效零值用数字 0，禁止用零表示未知。

services 中 single 的 secondary 只表示备用，不增加当前承载标签；redundant 才在 primary、secondary 两个接入均展示该业务并标记“冗余”。不根据瞬时速率为零清空业务分配。

## 7 页面最终结构

### 7.1 AP

页面标题、角色摘要和统一右上角刷新保留。原“直连 STA 的链路”简表替换为成员选择与统一详情。

默认结构：

    链路切换                                     刷新
    AP · 已连接 · 3 个 STA

    成员链路状态                             收起  平铺
    节点 12   节点 9   节点 3
    当前节点 9

    Wi-Fi 链路                         5G 链路
    可用状态、业务标签                 可用状态、业务标签

    Wi-Fi 质量                         5G 质量
    信号强度、收发速率、双向丢包       对端信号、收发速率、双向丢包

    Wi-Fi 业务探测                     5G 业务探测
    实时、视频、普通数据               实时、视频、普通数据

每个成员卡片使用完整可用宽度；平铺时是多张完整卡片纵向展开，不把成员卡片再挤成左右两张。成员卡片内部才是 Wi-Fi/5G 双列。

收起时节点页签可水平滚动。点击只切换本地快照和可见卡片，不增加网络请求。当前选择和布局在本次页面挂载期间保持；不写设备配置，不新增持久化配置项。

新成员加入时不抢占当前选择。选中节点离开且不再存在于列表后，提示“节点 N 已离线”，再选择剩余最大编号；没有成员时显示空状态。重复刷新保留选择，不能每轮替换整片 DOM 导致焦点和滚动位置丢失。

平铺时隐藏节点页签，保留布局开关；切回收起时恢复之前仍存在的选中节点。收起和平铺只影响显示数量，不改变数据采样、回报周期或轮询次数。

### 7.2 STA

既有实时业务保护配置保持页面最上方，权限和保存逻辑不变。下方使用同一成员详情组件显示直接 AP。单个对端不显示收起、平铺和节点页签。

5G 质量的信号改取 peer_modem，不再由 Web handler 直接读取 STA 本机 RSRP 填充。没有直接 AP 时显示“等待连接 AP”，不借用历史对端信息。

切换角色时卸载原配置组件和状态事件，取消旧请求会话；不能把 AP 成员选择或 STA 配置草稿套到另一角色。正常状态刷新不重挂配置组件，不覆盖未保存的策略草稿。

### 7.3 对称与字体

桌面成员卡片内部采用按行对齐的双列网格：概况行、质量行、探测行。缺失数据保留字段位置，用 -- 填充，不通过隐藏左侧或右侧整个区块破坏对齐。两列业务标签区域使用同一最小高度。

节点详情区域可用宽度不足约 960 px 时改为 Wi-Fi/5G 上下排列；使用容器宽度判断，不能只看浏览器宽度而忽略侧栏。质量指标在窄屏改为规则的 3+2 网格，两个接入使用同一规则。

沿用公共字体颜色和字重：页面及区块标题强调；表头、指标名称、业务名称使用常规标签字重；值使用正文颜色；绿色、红色和蓝色只承担状态或交互含义。按钮继续复用基础网络页的刷新样式。

不再出现 PHY 入口、浮层、展开行、累计计数区或为了凑左右高度的空白占位。5G 信号标签写“对端信号”，Wi-Fi 写“信号强度”，含义放进现有帮助说明，不增加一段常驻解释文字。

页签使用按钮与可访问性状态，支持键盘左右键、Home/End 及清晰焦点。无障碍名称含节点编号，平铺区域标题也包含节点编号。动态文本使用 textContent，避免把节点或状态文本作为 HTML 注入。

## 8 Wi-Fi 与 5G 页精简

### 8.1 Wi-Fi 页

保留配置及本机运行状态：SSID、安全、密码、工作模式、协议、模块/链路开关，以及本机 MAC、频率、信道、噪声、温度、带宽等原有本机信息。

删除整个“关联 AP/对端 STA”详情区，删除其中 RSSI、PHY、三类 RTT、累计统计、连接时长和最近活动的重复展示。RSSI 与 RTT 已在成员详情承接，其他已明确不向用户显示。

cmd 1006 不再返回用于该区块的 sta.peer/ap.peers 详细数组；保留页面必要的关联概况，统一为 association.connected、association.peer_count、association.truncated。同步修改 renderStatus、关联数量计算、响应校验、节点引用、格式化函数和 CSS，避免旧代码继续要求已删除字段。

Wi-Fi 驱动快照和其公共统计结构保留，不能随 Web 字段一起删除。

### 8.2 5G 页

保留模块/链路配置、SIM、注册、制式、本机信号、频段、小区、APN、地址和公网可用性。删除逐节点“链路探测”卡片和 RTT。

cmd 1009 删除只用于该卡片的 path.peers；保留 path_enabled。同步删除旧 renderPeers、强制要求 data.path.peers 的校验及仅为这些卡片存在的 CSS 和帮助函数。公网探测和模组状态不被误删。

实施前对所有调用方做一次引用检查：当前切换页使用 cmd 1003，概览使用自身聚合接口。若最新代码还有其他消费者，应同批更新，不能为旧页面保留无主兼容代码。

www 与 upgrade/www 的对应资源必须一致；导航和概览“查看详情”继续指向既有 /switch/status，不新增一个重复详情页。

## 9 修改文件与职责

| 文件或目录 | 设计改动 |
| --- | --- |
| core/switch/switch_member_status.c/.h | 新增展示缓存、独立差分、双向状态上报、过期及实例管理 |
| core/switch/switch_wire.c/.h | 新增 104 字节 MEMBER_STATUS 编解码及校验；旧报文不变 |
| core/switch/switch_tx.c/.h | 新增成员状态发送，复用控制报文创建和提交 |
| core/switch/switch_rx.c | 新消息分发及角色、身份检查 |
| core/switch/switch_internal.h | 成员展示缓存、序号、实例、原始计数及调度时间 |
| core/switch/switch_runtime.c | 到期处理、deadline 及退出清理 |
| core/switch/switch_report.c | 向展示缓存复制 AP 已采集的原始计数，原质量算法保持不变 |
| core/switch/switch_observation.c | 仅保留策略使用的观测与差分；展示统计由 Member Status 独立维护 |
| core/switch/switch_plan.c 及既有成员生命周期落点 | 创建、移除、Path 变化时重置展示缓存和实例 |
| core/switch/switch_status.c | 形成统一成员快照，保持只读 |
| include/linkg/core/switch/linkg_switch_status.h | 统一成员、双链路显示状态类型，剔除 Web 已不再需要的专属展示字段 |
| include/linkg/core/discovery/linkg_discovery.h 与 core/discovery/linkg_discovery.c | 增加受控会话快照 getter；不公开内部指针 |
| service/web/handlers/web_handler_switch_status.c | cmd 1003 新结构，取消本机信号代替对端信号 |
| service/web/handlers/web_handler_wifi.c | cmd 1006 删除重复详情输出，保留关联概况 |
| service/web/handlers/web_handler_cellular.c | cmd 1009 删除重复逐节点探测输出 |
| www/view 与 www/js/pages、www/css/pages 下的 switch_status、link_wifi、link_cellular | 统一组件、节点选择、平铺及重复区域删除 |
| www/js/api/switch_status.js | 保留命令号，校验最新 schema |
| upgrade/www 对应资源 | 与正式网页逐文件一致 |
| 构建清单与 test | 纳入新增模块及相应单元测试 |

新类型放在各自拥有模块：Wire 结构放 switch_wire.h；内部缓存放 switch_internal.h 或新模块私有类型；Web 返回类型放公共状态头。不能把视图状态、浏览器选择或采集配置放入 main，也不引入新的用户配置键。

## 10 代码格式要求

遵循仓库 LinkG_C_Code_Style_Guide.md，并执行本次明确要求：

- 函数声明和定义的签名必须单行，包括长参数列表。
- 类型、变量和字段后的注释按同组统一列对齐。
- 单行说明使用 //，函数和多行说明使用项目统一的文档注释。
- 四空格缩进、Allman 大括号，不引入新的文件级风格。
- 普通表达式和函数调用在清晰可读时尽量单行；不为减少行数压缩控制流程或堆叠多个操作。
- 常量、枚举、结构体、私有辅助、公共接口按既有分区组织。
- 不另设硬编码节点容量，使用 LINKG_RESOURCE_NETWORK_STA_MAX 和现有节点编号范围。
- 周期和年龄常量集中在新模块，避免 C、Web 各维护一套过期判定。

## 11 验证计划

### 11.1 报文与缓存

扩展 test_switch_wire：104 字节往返、64 位边界、负 RSRP、无效样本、长度截断、未知标志、保留位、大小端和序号回绕。原有五类消息的金样本长度及解码结果不变。

新增 test_switch_member_status：AP/STA 两种角色、双向信号来源、每方向接收计数映射、零流量、已知丢失、丢回报后的累计差分、首次基线、计数回退、epoch 改变、Path 重建和超时。明确检验 AP 下行不会使用 TX 队列丢弃数。

验证重复冗余包只更新一次；同编号旧 session、目标旧 session 和迟到回调不更新新 Peer。会话查询发生在 Switch 锁外，代际变化后的提交被拒绝。

验证信号每秒转发但采样五秒才更新时，age 仍增加；报告连续但源采样停止时，信号按 15 秒失效，不能无限“保鲜”。

### 11.2 现有逻辑回归

运行现有 switch_wire、switch_verify 及相关 Switch/调度测试。对比固定输入下改动前后的 Plan、Policy 状态、QUALITY_REPORT 内容和发送节拍；新增 MEMBER_STATUS 之外的控制帧不应变化。

使用模拟时钟和累计计数验证展示刷新不会消耗原策略差分基线。GET 多次调用与不打开网页的运行结果一致。

### 11.3 Web 与页面

校验 1003 在 AP 的 0、1、4、16 个成员，以及 STA 的 0、1 个对端场景。成员编号降序、无效值为 null、单点缺失不使整个响应失败，member_count 与数组一致。

验证选中节点与布局在自动/手动刷新后保持；新节点加入不抢选中项；成员移除有提示；收起与平铺不增加请求；配置草稿和保存行为不受状态刷新影响。

检查桌面双列行对齐、窄容器上下排列、页签滚动和键盘操作。失败、未采集、禁用和数据过期时仍保留对应字段位置。

全量检查新页面、Wi-Fi 页、5G 页均没有 PHY、累计计数和重复 RTT；也没有遗留不存在的 DOM 引用或旧响应必填校验。错误请求不能以本机 RSRP 回填对端信号。

www 与 upgrade/www 对应文件逐一比对。检查其他页面和概览跳转不被删除字段影响。

### 11.4 构建与实板

完成 x86 逻辑测试、ARM 构建，并记录新增上下文和快照大小，避免把大数组放到临时 Worker 栈上；目标是新增展示运行状态不超过 16 KiB，实际数值由 sizeof 检查与构建记录确定。

随后在明确授权的 AP/STA 上验证双向信号、路径切换、关闭蜂窝 Path 但继续经 Wi-Fi 收到对端信号、模块关闭、节点重启、AP 重启和同编号重连。用可控的接收计数或受控丢包确认两个方向的统计，不用“发出成功”代替远端接收证明。

多成员 UI 可先用 16 节点模拟快照验收。单对实板通过不能写成 16 台实板全部通过，模拟、构建与实板结果分别记录。

## 12 实施顺序与完成条件

1. 完成新消息、会话 getter 和编解码测试；现有质量报告保持金样本一致。
2. 完成新展示模块、只读计数采集、实例及失效管理，验证对端信号和双向丢包。
3. 完成统一只读快照和 cmd 1003，使用多成员模拟输入验证数据契约。
4. 完成 AP/STA 共用详情与收起/平铺。
5. 新详情承接完成后，删除 Wi-Fi、5G 页面及接口的重复数据输出。
6. 同步升级资源，执行回归、构建及分层验收。

完成条件是 AP 和 STA 均显示真实对端 5G 信号，AP 可稳定选择全部当前成员，双向丢包来自各自接收端，PHY 与累计统计退出普通界面，旧页重复区域全部移除，现有切换决策及配置保存不变。

当前只新增设计文档和离线示例。后续实施沿用已确认的最新代码方案，不增加旧版协议数据映射或旧前端 fallback；AP 与 STA 的新固件和网页按同一批次更新。未更新设备导致的 pending 是未完成部署，不应被本机信号或假零值掩盖。


## 实现记录（2026-12-04）

已在 /home/dawn/project/linkg_v1 的 180103b 基础上实现；未提交、未推送，未部署到实板。

- 新增 core/switch/switch_member_status.c/.h，复用 Switch Worker；每秒读已有缓存及 Path/RX 计数，发送 104 字节 MEMBER_STATUS。新任务在原策略调度之后独立检查自身截止时间，避免纯展示唤醒推进 Policy/Verify，或在原 Fast 分支返回后遗留过期 poll 截止时间。
- Discovery 提供按值复制的本机与对端会话标识；消息接收验证双方会话、成员 generation/revision 和回报序号。Path 变化时清除展示基线。
- linkg_switch_get_status 复制成员展示缓存；cmd 1003 输出 schema_version=2 的降序 members。Web 请求不触发采样或 AT。
- AP 默认单节点页签，支持平铺；STA 保留上方策略面板和单个 AP 详情。5G 只显示 peer_modem 信号；Wi-Fi RSSI 按授权 MAC 匹配。
- cmd 1006 删除旧逐对端详情，保留 association；cmd 1009 删除 path.peers。本机模组参数、公网检测和配置表单保留。
- www 和 upgrade/www 同步。Wi-Fi PHY、累计驱动统计、连接时长等不进入普通 Web，也不增加隐藏入口。

### 已执行验证

1. 启用 ASan/UBSan 的主机测试：test_switch_wire、test_switch_member_status、test_switch_verify、test_web_member_status。
2. 成员测试包含真实采集流程的模拟依赖：RSSI 按 MAC 匹配、原始信号年龄持续增长、过期信号失效、蜂窝关闭后的接收统计无效，以及差分、上下行映射、会话和序号校验。新增展示运行缓存有不超过 16 KiB 的编译期约束。
3. Chrome 离线执行实际页面脚本及实际策略组件：27 项成员交互检查，覆盖 0/1/多节点/16 节点、选择和焦点保留、成员增删、平铺、STA 配置草稿、冗余标签、信号来源、失效和卸载。另有 10 项 Wi-Fi/5G 原页面检查，确认删除旧响应字段后仍可渲染本机状态和公网记录。
4. ARM 交叉编译完整 linkg，页面镜像逐文件核对，git diff --check。

这些是源码、模拟依赖和离线浏览器验证；未宣称实板、多设备端到端流量或无线驱动故障恢复验收通过。实板拷贝时 AP/STA 均需换成包含 MEMBER_STATUS 的新版程序，并同步更新网页。


## 后端旧展示结构清理（2026-12-04）

统一成员页面完成后，删除内部遗留的 STA/AP 双状态结构、角色 union、接入状态转换及整套复制函数。linkg_switch_get_status 只复制 members、最新 Plan、角色和本机编号，所有成员使用同一次单调时钟读取形成快照；查询不会采样或推进展示及策略基线，不保留旧接口兼容层。

STA Observation 删除仅供旧页面使用的 PHY、最近无线活动间隔、噪声、温度、工作模式、带宽和速率档位副本；保留参与可用性及策略判决的基础状态有效性、统计有效性和 RSSI，并保留原有源时间校验。Wi-Fi 状态页仍从模块快照读取本机无线参数。观测采集不再为旧展示额外读取 Wi-Fi 配置。

删除无消费者的蜂窝流量差分、蜂窝可用性独立时间戳、Wi-Fi 包速率及其报文计数基线。Wi-Fi 收发比特率继续用于低负载判定和 Verify。AP 删除旧展示专用的上行丢包副本和 Path 时间戳；维护流程使用的 Path 可用性标志保留。

跨设备只保留当前机制需要的数据：QUALITY_REPORT 服务于切换策略；MEMBER_STATUS 的对端信号、双方会话、统计实例、样本年龄和接收成功/丢失累计数服务于展示及真实双向丢包计算。展示用累计数不是被删除的驱动累计字节统计，仍有消费者。两类报文不包含 PHY 或驱动累计字节；此次清理不改变其有效格式和周期，也不增加旧协议映射。

底层 Wi-Fi 驱动统计与模块快照保留，逐对端驱动统计一致性检查仍依赖这些数据，不属于无消费者副本。

本次清理验证：完整 ARM linkg 编译通过；ASan/UBSan 下 5 组主机测试全部通过，共 24 个用例、5308 项断言。新增真实状态查询测试覆盖 AP 满容量、STA 单成员、角色方向、重复读取、缓存失效、未初始化与非法角色；新增 Observation 测试覆盖 RSSI 来源时效、关联可用性和比特率基线重建。未进行实板部署或多设备验收。
