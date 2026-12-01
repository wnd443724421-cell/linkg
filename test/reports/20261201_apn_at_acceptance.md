# LinkG APN AT 指令专项验收报告

日期：2026-12-01（Asia/Shanghai）

## 结论与当前设备状态

原始完整任务口径：PARTIAL。142ab64 原始测试入口存在确定编译缺陷，已最小修复；其余未覆盖项见末尾。
用户随后明确收敛为“不要过度防御性测试，验证真实使用、用户误操作会不会死机”。这一实际使用范围已通过。

在 172.28.2.1 测试板上，通过真实 UDP AT 服务完成添加、查询、重复添加、SET、清空、未列入白名单 APN 默认回退、常见错误输入、容量、快速重复重启、进程重启后配置恢复。
未发现上述使用过程中进程崩溃、指令失去响应、Owner 重复存活或无法恢复网络。
这不是对所有异常和无限期运行的无死锁证明。

原始 /app/linkgUser.json 已逐字节恢复，SHA-256：
0717d5b434b7ff02601525f1ca96b59d7e200537a1de6d26e7e8bf41744ed6ea

最终 SIM ready，registered / 5g_sa，PDP ctnet，IPv4/IPv6 和两类公网探测均正常。
最终 PID 13857，25 线程、65 fd，仅一个有效 /dev/ttyUSB1 AT fd，没有 deleted AT fd。
板端保留本次验收的 142ab64 生产程序，原程序已备份。

## 源码与准备

- 权威源码：/home/dawn/project/linkg_v1。
- 分支：main。
- 验收基线 HEAD：142ab64ada3d97d5fb839549128c91f4d44f40fc。
- git merge-base --is-ancestor 142ab64 HEAD 返回 0。
- 开始时工作区不干净：上一项 RF 任务留下 docs/cellular_rf_test_20261127.md 修改与 test/reports/20261201_rg255_cn_profile.md 未跟踪文件。这些文件原样保留。
- 已读取 LinkG_C_Code_Style_Guide.md、用户指定的所有实现文件及 network_cellular.c、AT 响应与 SSH 生命周期相关实现。
- 精确 git archive 142ab64 创建隔离源码 /tmp/linkg-apn-142ab64-usjptgln；未覆盖原工作区构建产物。
- 用户已确认设备是无实际业务的测试设备，允许配置修改、Cellular 和 LinkG 进程重启，完成后恢复配置。
- 程序及原始用户配置备份：开发机 /tmp/linkg-apn-board-backup-wdavjlzy，目录权限 0700。
- 验收未修改默认 APN 数组、IMSI 规则、CID 1、回退策略、AT 对外语义或其他业务模块。

## 实际调用链

### ADD / SET

UDP 29610 → at_dispatch 严格规范化及形式识别 → APN Handler 双引号参数解析 → 运营商与 APN 校验 → 当前线程 transaction_begin → create_snapshot → 副本上修改 → cellular_config_validate → config_save → config_replace → 同线程 transaction_end。

save 使用真实 JSON 序列化及临时文件、文件同步、rename、父目录同步。重复 ADD 与未改变的 SET 提前返回，不调用保存。
ADD / SET 不调用 Network 配置更新或模组重启，已通过替身调用计数及实际运行 PDP 未变化两种方式确认。

### CELLULAR=RESTART

AT Handler 同线程获取配置事务与快照 → 检查 enabled → linkg_network_set_cellular_config → linkg_network_restart_cellular → network_cellular_restart → Manager 设置重启标记并唤醒 → 旧 Owner Stop / Deinit、线程退出及 join → 创建新 Owner → network_cellular_init 重新调用 linkg_config_get_cellular → 模组、SIM、注册、PDP 和数据网络初始化。

配置事务没有交给异步线程释放。Manager 的 Owner 停止及 join 在调用方 AT 线程之外完成，Owner 不 join 自身。
快速请求可被标记合并；本轮两个请求均 accepted，日志实际发生一轮重新建立通道，不能把两个 accepted 解读为必须执行两次重启。
accepted 只表示提交成功，最终网络另行通过 Web 状态和双栈公网探测确认。

### PDP 选择

读取 IMSI → 匹配现有运营商前缀 → 取该运营商固件默认 APN → 空用户 APN 使用默认 → 非空用户 APN 在该运营商默认和动态列表中不区分大小写匹配 → 未匹配回退该运营商默认 → 无法识别返回错误。
动态列表按 operator_id 索引，没有跨运营商选择用户 APN。

## 环境

- 主机：Ubuntu x86_64，Linux 7.0.0-44-generic。
- 主机编译器：GCC 13.3.0。
- CMake 3.28.3，Ninja 1.11.1。
- ARM：arm-openwrt-linux-gnueabi-gcc，OpenWrt/CodeSourcery GCC 8.3.0 2021.08。
- 工具链：/home/dawn/t113_tina5.0_v1.2/prebuilt/rootfsbuilt/arm/toolchain-sunxi-glibc-gcc-830/toolchain。
- 目标：ARMv7，TinaLinux 5.4.61，Quectel RG255AA-CN；实际 SIM 是电信，PLMN 46011。
- AT：Windows Python UDP socket → 172.28.2.1:29610；辅助状态查询 POST /cgi-bin/cmain cmd=1009。
- 配置备份及文件检查通过 SFTP；部署保持 Supervisor 运行，仅 SIGTERM 子应用。

## 基线错误与最小修改

### P2：test_at_apn.c 文件头损坏，阻止全量主机测试编译（已修复）

142ab64 原始 test/unit/test_at_apn.c 第 1–16 行在 include 前重复定义测试全局变量；第 16 行把文件头的 /** 拼入 // 注释，导致后续 @file 等成为 C 代码。

原始命令：

```sh
cd /tmp/linkg-apn-142ab64-usjptgln
./test/run_logic_tests.sh /tmp/linkg-apn-verify
```

实际：退出 1，Ninja 停止，CTest 未执行。原始错误摘录：

```text
test/unit/test_at_apn.c:1:8: error: unknown type name ‘linkg_config_t’
test/unit/test_at_apn.c:17:4: error: stray ‘@’ in program
test/unit/test_at_apn.c:37:32: error: conflicting types for ‘g_test_config’
cc1: all warnings being treated as errors
ninja: build stopped: subcommand failed.
```

修复仅删除重复前缀，恢复正常文件头，不改变测试断言或生产业务代码。

本次源码修改：

| 文件 | 变化 |
|---|---|
| test/unit/test_at_apn.c | 修复损坏文件头与重复变量前缀 |
| test/unit/test_cellular_apn_select.c | 新增真实生产 PDP 选择测试，仅替换 IMSI 查询 |
| test/CMakeLists.txt | 注册真实 PDP 选择测试，沿用严格告警与 sanitizers |
| test/reports/20261201_apn_at_acceptance.md | 本报告 |

生产 APN、配置、Network 和 Cellular 实现没有修改。本次未执行 commit/push。

## 主机测试

修正文件头后第一次全量：18/18 通过，26.31 秒。
增加实际 PDP 选择测试后的最终全量：

```sh
cd /tmp/linkg-apn-142ab64-usjptgln
./test/run_logic_tests.sh /tmp/linkg-apn-verify
```

结果：19/19 通过，26.92 秒。

| 测试 | 结果 |
|---|---|
| test_base | PASS |
| test_packet_pool | PASS |
| test_node_path | PASS |
| test_transport | PASS |
| test_wire_protocols | PASS |
| test_switch_wire | PASS |
| test_switch_verify | PASS |
| test_config | PASS |
| test_web_speedtest | PASS |
| test_config_transfer | PASS |
| test_wifi_scan | PASS |
| test_network_task | PASS |
| test_lifecycle_wakeup | PASS |
| test_scan_bss_iteration | PASS |
| test_scan_state | PASS |
| test_network_rf | PASS |
| test_rg255_at_device | PASS |
| test_at_apn | PASS |
| test_cellular_apn_select | PASS |

配置使用 -Wall -Wextra -Wpedantic -Werror，-fsanitize=address,undefined，ASAN_OPTIONS=detect_leaks=1:halt_on_error=1，UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1。
本次已执行的测试没有 ASan、UBSan 或泄漏报告；不推及未执行路径和长期运行。

新增 PDP 测试直接 include 生产 cellular_fsm_pdp.c，按现有测试习惯使静态选择函数可测试；只替换 rg255_cmd_get_imsi，不复制选择算法、不改生产接口。
2 个测试函数、41 条断言，通过如下实际选择组合：

| SIM | 用户 APN | 结果 |
|---|---|---|
| 电信 | 空 | ctnet |
| 电信 | ctnet | ctnet |
| 电信 | drone.private，已加电信列表 | drone.private |
| 电信 | unknown.private | ctnet |
| 电信 | mobile.private，只加移动列表 | ctnet |
| 移动 | mobile.private | mobile.private |
| 联通 | unicom.private | unicom.private |
| 广电 | broadnet.private | broadnet.private |
| 电信 | DRONE.PRIVATE | 匹配 drone.private |
| 移动 | drone.private，只加电信列表 | cmnet |
| 联通 | 空 | 3gnet |
| 广电 | 空 | cbnet |

未知 IMSI 返回 -EOPNOTSUPP，过短 IMSI 返回 -EBADMSG，查询超时保持 -ETIMEDOUT。

## 实机正常使用

时间为 Asia/Shanghai。2026-12-01 14:22–14:35 执行。

| 操作 | 预期 | 实际 |
|---|---|---|
| AT、APN=?、CELLULAR=?、APN? | 格式正确，可查询 | PASS |
| 四家运营商 LIST 空列表 | 各 count=0 | PASS |
| 四家分别 ADD 一个动态 APN | 仅目标列表 count=1 | PASS |
| 重复及不同大小写 ADD | EXISTS，不增加数量 | PASS |
| SET drone.private 后 APN? | SAVED，查询该值 | PASS |
| SET 后不执行重启 | 当前 PDP 仍 ctnet，网络不中断 | PASS |
| SET 空字符串 | AUTO | PASS |
| SET unknown.private | 允许保存 | PASS |
| unknown.private 后重启 Cellular | 电信默认回退 ctnet | PASS，日志及网络均确认 |
| LinkG 进程重启 | APN 和四家列表保留 | PASS |
| 清空并再重启 LinkG | AUTO 保留，列表保留 | PASS |
| 恢复最初旧版配置并重启 | AUTO、四家空列表、正常联网 | PASS，原文件逐字节一致 |

真实命令示例：

```text
AT+APN=ADD,"telecom","drone.private"
AT+APN=SET,"drone.private"
AT+APN?
AT+APN=SET,""
AT+APN=SET,"unknown.private"
AT+CELLULAR=RESTART
```

关键实际返回：

```text
AT+APN:operator=telecom,apn=drone.private,status=ADDED,restart_required=YES
OK
AT+APN:operator=telecom,apn=DRONE.PRIVATE,status=EXISTS,restart_required=YES
OK
AT+APN:apn=unknown.private,status=SAVED,restart_required=YES
OK
AT+CELLULAR:restart=accepted
OK
```

板端实际读取 /app/linkgUser.json：unknown.private 被保存；mobile/unicom/broadnet 各一条，telecom 在容量测试后八条。
进程重启前 PID 12384，重启后 12884；清空再次重启及原配置恢复最终 PID 13857，均重新上线。

板端日志证据：

```text
CELLULAR: configured APN not allowed for SIM operator, operator=telecom, apn=unknown.private, fallback=ctnet
CELLULAR: PDP context selected, operator=telecom, cid=1, apn=ctnet, source=existing
```

私有 APN 的实际运营商开户和专网连通性没有可用条件，不将主机选择测试等同于这些 APN 的实网连接成功。

## 常见误操作与生命周期

17 条实际错误输入覆盖未知运营商、空 ADD、下划线、缺少引号、多余参数、错误逗号、引号不完整、尾随字符、空格、长度 101、不完整 SET、错误 LIST、错误 RESTART、裸 APN、未知命令。
全部返回 ERROR；每条之后发送 AT，全部返回 OK。
用户 APN 仍是 unknown.private，没有被错误指令修改。

电信列表实际添加至 8 条；第 9 条返回 ERROR；LIST 保留原 8 条。满列表重复添加已有 APN 仍返回 EXISTS。
其余三家列表仍各一条，没有交叉污染。

快速连续发送两个 AT+CELLULAR=RESTART，两个都返回 accepted。单调时钟实测约：
- 2.016 秒：已注册，公网未就绪，尚无完整双栈地址。
- 6.125 秒：IPv4、IPv6 地址已恢复，公网探测尚未确认。
- 9.188 秒：5G SA、PDP ctnet、双栈地址和公网全部正常。
- 后续 AT、APN? 均正常。此次是同一应用进程，没有崩溃后自动拉起的情况。

正常运行与测试结束快照都是 25 线程 / 65 fd，一条有效 AT fd。本轮短期观察没有资源增长，但不作为长期泄漏压力结论。
配置事务在 AT Handler 同线程 begin/end；真实 Manager 测试通过既有停止、join、维护互斥和断线重建回归。

已有 test_at_apn 还通过 disabled、配置事务冲突、Network 配置更新失败、重启提交失败和配置替换回滚等替身测试。
这些仅是主机替身覆盖，不标为对应硬件异常测试。


### 补充真实动态 APN 应用及切回 AUTO

在恢复配置之后，为回答用户对格式合法但填错 APN 的疑问，另执行：
ADD telecom / linkg.invalid.private → SET 该 APN → CELLULAR=RESTART → 期间每 4 秒发送 AT → SET 空字符串 → CELLULAR=RESTART。

实际结果：
- 生产 PDP 选择和状态显示 linkg.invalid.private，证明动态列表实际参与模组配置；约 8.0 秒时双栈公网就绪。
- 四次 AT 均立即 OK，没有进程崩溃、失去响应或应用重启。
- 切回 AUTO 后 6.125 秒恢复 ctnet、IPv4、IPv6 和公网。
- 当前电信网络接受了该测试 APN。测试名包含 invalid 不代表已证明其未开户；本轮没有复现运营商明确拒绝 APN 的场景，不能将其报告为拒绝场景已验证。
- 这不证明用户专网端点连通。补测结束再次逐字节恢复原始配置并重启 LinkG，最终实例为 13857-7294-83355435，AUTO 与空列表、5G 双栈公网正常。

## ARM 交叉编译

命令：

```sh
cd /tmp/linkg-apn-142ab64-usjptgln
./build.sh arm
```

结果：PASS，正式脚本完整构建 linkg、linkg-supervisor 及其既定依赖；新增两个生产 Handler 均参与编译，无未定义符号或链接错误。构建日志中 warning: 数量为 0。

二进制：/tmp/linkg-apn-142ab64-usjptgln/output/bin/arm/linkg
SHA-256：2ab9ea780a8a7267f68a95cd312ae9088b5106a5797cada49257303d63140f9a
板端 /app/releases/v2/bin/linkg 读回 SHA-256 完全一致。

仅测试代码发生修复，不影响本次生产二进制。未用 x86 构建代替 ARM 结果。

## 代码审阅与未完成项

未发现本轮真实使用路径上的确定生产功能缺陷；文件头测试构建问题已修复。
APN 的长度和字符由真实校验器限制，ADD 容量在写数组前检查，重复按大小写不敏感处理；本轮未发现越界或未终止字符串读取。
普通 APN/CELLULAR 命令没有要求工厂权限；原 FACTORY/SSH 映射和权限语义未修改。有效工厂凭据认证及 SSH 启停没有在本次重新验收。

依据用户后续收敛要求，以下不宣称通过：
- 没有完成文件系统损坏、目录 fsync 等额外故障注入。曾搭建临时落盘主机测试，但其 fixture 校验失败，未形成产品结论，未加入最终源码或最终 19 项测试。
- 未对每家运营商分别做 8 条容量硬件重复测试；实机验证电信容量及另外三家隔离。
- 未对四家真实 SIM 分别连接专用 APN；当前只有电信 SIM。
- 未做长时间随机/洪泛/反复重启压力，也未宣称任意误操作绝不会死锁。
- Network 未初始化、禁用、维护冲突、提交失败等按原有替身/源码验证边界记录；没有逐项制造硬件异常。
- 没有断电、物理 USB 拔插或改变 Supervisor 架构。

## 原始证据位置

开发机：
- /tmp/linkg-apn-host-baseline.log：原始编译失败。
- /tmp/linkg-apn-host-prologue-fixed.log：修正文件头后 18 项测试。
- /tmp/linkg-apn-final-host.log：最终 19 项测试。
- /tmp/linkg-apn-arm-baseline.log：完整 ARM 构建。
- /tmp/linkg-apn-device-lifecycle.log：实际 PDP 回退和生命周期日志摘录。
- /tmp/linkg-apn-final-device.json：最终版本、资源和原配置精确恢复核验。
- /tmp/linkg-apn-board-backup-wdavjlzy：原程序和原用户配置、落盘检查点。

Windows：
- C:/Users/wnd17/AppData/Local/Temp/linkg-apn-device-20261201.jsonl：真实 AT 请求、响应与状态采样。
- C:/Users/wnd17/AppData/Local/Temp/linkg-apn-at-acceptance-20261201.md：本报告副本。
