# LinkG AT 串口动态识别与 USB 重枚举恢复记录

日期为 2026-12-01，时间采用 Asia/Shanghai。

## 源码和部署

源码在开发机 t113-linux 的 /home/dawn/project/linkg_v1，基于 main 的 ecf2025。
交付 ARM 应用位于 /tmp/linkg-at-dynamic-build-qwrruito/output/bin/arm/linkg。
SHA-256 为 494f2e81fdff21db2ab399d5cb2e6623ea513cc83e293e14d155cf1b79f45b6e。
测试设备为 172.28.2.1，实际运行路径为 /app/releases/v2/bin/linkg。
应用和原 RF 页面备份位于设备 /tmp/linkg-at-dynamic-backup-20261201-110022。
当前已部署本次应用和 RF 页面状态提示，验证使用现有 Supervisor 拉起应用。
原工作区已有的 output/bin/arm/linkg、upgrade/app/bin/linkg 和升级包属于任务前的修改，本次构建使用隔离目录。
源码修改保留在工作区。

## 源码分析与调用链

正常路径由 Network Manager 创建 network-cell Owner，调用 cellular_modem_start 创建 AT 通道，再启动 Monitor、Status、SIM/注册/PDP/USB 数据接口状态机及公网探测。
RF 路径先停止和 join 正常 Owner，销毁其 AT 通道，再创建独立 AT 通道执行 FTM，最后关闭独立通道并按原配置重建正常 Owner。
原 AT RX 检测到 POLLHUP/POLLERR/POLLNVAL 后退出，但正常 Owner 未消费此故障，旧 fd 可持续指向 deleted 节点。
原 RF 恢复以 Owner 启动作为结束条件，早于实际网络就绪。

新路径采用以下顺序。

1. 根据 VID 2c7c、PID 600b、USB 接口号 03 查找当前 AT 字符设备。
2. 正常蜂窝和 RF 每次打开前均重新识别，设备缺失和多候选分别返回 ENODEV、ENOTUNIQ，属性不完整返回 ENODATA。
3. RX 故障把通道 started 状态清除，Owner 最长每秒检查一次。
4. Owner 退出后沿用原有 stop、join、destroy 和 close 流程，Manager 在旧资源回收后重建。
5. 无设备时本轮就绪等待有 30 秒上限。设备后续出现时重新给予启动机会，首轮 AT 握手超时也允许重试。
6. 新通道复用原有模组初始化、SIM、注册、PDP、主机地址路由和健康检测流程。
7. RF 等待实际网络就绪后结束任务，并上报 restore_stage 和 restore_error。

通道同步执行继续使用 exec_lock，生命周期操作继续使用 lifecycle_lock。
RX 线程的回调禁止自行 stop/destroy，线程回收由外部 Owner 和 Manager 完成。
RF 与正常蜂窝的串口交接继续由独占任务状态机串行调度。

## 修改文件

- platform/cellular/rg255/rg255_at_device.c
- platform/cellular/rg255/rg255_at_device.h
- platform/cellular/at/at_channel.c
- platform/cellular/at/at_channel.h
- modules/cellular/control/cellular_modem.c
- modules/cellular/linkg_cellular.c
- service/network/network_internal.h
- service/network/network_manager.c
- service/network/network_rf_test.c
- include/linkg/service/network/linkg_rf_test.h
- service/web/handlers/web_handler_rf_test.c
- www/js/pages/diagnostics_rf_test.js
- upgrade/www/js/pages/diagnostics_rf_test.js
- test/CMakeLists.txt
- test/unit/test_rg255_at_device.c
- test/unit/test_network_rf.c
- test/unit/test_network_task.c

## 编译与主机回归

ARM 应用完整编译通过。最终构建日志没有编译 warning/error。
git diff --check 通过。
以下三个测试开启 ASan/UBSan 并全部通过，最后一轮总耗时 18.78 秒。

- test_rg255_at_device，覆盖编号变化、错误身份、缺失属性、多候选、设备消失和输出边界。
- test_network_rf，覆盖 RTOS FTM 收尾、动态节点调用、连续就绪及恢复超时。
- test_network_task，使用真实线程覆盖旧 Owner 回收、多次断线、长缺失后再出现、AT 首轮超时重试及 RF 恢复等待。

## 实机验收

| 项目 | 实际结果与边界 |
|---|---|
| 正常启动识别 | 应用由 Supervisor 重启后可直接识别 AT 节点，测试前临时 ttyUSB1 软链接已经移除。冷上电未重新验收。 |
| 单次 FTM 后 USB 重枚举 | 多轮实机通过，自动关闭旧 fd 并重新绑定 AT 接口。 |
| 连续三次 FTM | 交付构建 494f2e81 的 job 1、2、3 均通过，同一 PID 15347 完成。参数为 NR5G n41、10 MHz、2593.005 MHz、10 秒。 |
| 物理拔插 | 用户确认模组焊接，硬件条件不适用。软件断连作为独立项目记录。 |
| 短时软件断连 | 断开 3 秒后约 8.1 秒恢复，SIM、5G SA、双栈地址和双栈公网恢复。该项在先前构建 2f0cf908 上执行。 |
| 长期 USB 缺失 | 40 秒驱动解绑时，本轮 AT 就绪等待在约 30.018 秒超时。第 36 秒采样没有 AT fd，线程和 fd 已回落。该项在构建 2f0cf908 上执行。 |
| 多轮线程与 fd | 同一进程的多轮 FTM 后回到 25 线程、65 fd，短时采样见 66 fd 的临时探测波动。长期泄漏和老化未验收。 |
| AT 并发 | 代码生命周期与真实线程测试通过。实机日志显示正常 Owner 释放后独立 RF 通道才建立，独立通道释放后才启动正常 Owner。 |
| 恢复后网络 | 交付构建四次 FTM 均恢复到 SIM ready、5G SA、PDP 数据在线、IPv4/IPv6 地址和双栈公网探测成功。 |

40 秒驱动解绑后，纯 bind 出现节点已恢复但 AT 无响应的情况，直接查询空闲 AT 端口也没有应答。之后额外执行用户态 USBDEVFS_RESET，AT 和蜂窝恢复。此场景没有记为纯重绑自动恢复通过。生产代码包含 AT 超时后的重新识别与重试，USB reset 仅用于本次现场诊断。
RF 恢复总期限 180 秒使用虚拟时钟测试覆盖，未在实机刻意制造完整 180 秒公网故障。

## 交付构建的耗时分布

依据设备 /app/logger/session_15.log 的单调时间戳计算。
job 1、2、3 为最后一组三次验收。job 4 为用户随后手动启动的任务。
单位均为秒。

| 阶段 | job 1 | job 2 | job 3 | 用户 job 4 |
|---|---:|---:|---:|---:|
| 接管原蜂窝资源 | 1.819 | 1.854 | 1.862 | 31.735 |
| AT 查询及进入 FTM | 3.713 | 3.946 | 3.669 | 3.982 |
| 强发 | 10.010 | 10.009 | 10.009 | 10.009 |
| 停止强发、退出 FTM、释放通道 | 1.746 | 1.747 | 1.759 | 1.773 |
| 释放通道至 USB 断开 | 15.209 | 15.203 | 15.204 | 15.201 |
| USB 断开至 AT 重建 | 6.990 | 7.327 | 7.299 | 7.292 |
| AT 重建至数据在线 | 7.285 | 5.656 | 6.853 | 5.704 |
| 数据在线至双栈公网可达 | 0.313 | 0.314 | 0.213 | 1.015 |
| 双栈公网可达至完成确认 | 21.444 | 21.071 | 20.974 | 21.321 |
| 点击至完成 | 68.530 | 67.127 | 67.842 | 98.032 |
| 强发结束至完成 | 52.988 | 51.318 | 52.303 | 52.305 |

前三次点击到完成的平均值为 67.833 秒。
四次强发结束至完成的平均值为 52.228 秒。

用户 job 4 在接管资源阶段多用了约 30 秒。
日志记录为 submit 548.582313、module stopping 549.586262、QNETDEVSTATUS 0 550.235438、AT RX 退出 580.297672、Owner 已释放 580.317352。
因此额外时间定位在正常蜂窝的停止收尾。
现有日志没有对每条停拨命令独立记录耗时，尚未确定其中哪一条占满这约 30 秒。
源码中该路径先停 QNETDEV，再按状态去激活 PDP，再停止 Status、Monitor 和 AT。
PDP 去激活的配置上限为 150 秒，这次 30 秒等待不足以证明触发了命令超时。

恢复中的约 21 秒包含本次新增的连续就绪窗口 20 秒和 Manager 轮询延迟。
这个保守窗口用于覆盖现场退出 FTM 后约 15 秒才发生的 USB 断开，属于本次实施选择。
AT 重建至数据在线一段包含 SIM、注册、PDP 和地址收敛，现有日志精度尚不足以对所有子步骤分别统计。

统计 JSON 位于开发机 /tmp/linkg-at-dynamic-timings.json，原始会话日志副本位于 /tmp/linkg-at-dynamic-session15.log。
