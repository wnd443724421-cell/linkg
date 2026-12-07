# LinkG RG255AA-CN QDloader

基于 Quectel QDloader Linux Android V1.2.0 的独立 Linux 升级程序。使用移远发布的 RG255AA-CN 全量 `*_fbf.bin`。源码中的原厂版权和保密声明随文件保留。

## 编译

在 LinkG Linux SDK 构建机执行，产物位于指定目录下的 `qdloader`。

```sh
third_party/qdloader/build.sh third_party/qdloader/out/arm
```

脚本复用 `toolchains/arm.cmake`。SDK 安装路径不同时，可设置仓库已有的 `LICHEE_TOP_DIR` 或 `T113_TOOLCHAIN_DIR`。LinkG 业务程序和 A/B 打包均不依赖此目标。

| 指标 | 原厂全平台 `-O1 -s` | LinkG RG255AA-CN |
| --- | ---: | ---: |
| ELF 文件，字节 | 120,944 | 26,128 |
| TEXT，字节 | 117,893 | 23,198 |
| DATA，字节 | 1,040 | 464 |
| BSS，字节 | 1,541,832 | 17,280 |

测量使用同一套 Tina ARM GCC 8.3.0 工具链及 ARMv7-A hard-float 目标参数。当前候选产物为 ARM EABI5 hard-float，解释器为 `/lib/ld-linux-armhf.so.3`，唯一的动态库依赖是 `libc.so.6`，最高符号版本为 GLIBC_2.17。LinkG 测试板为 glibc 2.29，已实机启动。产物经 strip，没有 `.symtab` 和调试段。两个独立输出目录构建结果字节一致。

## 使用

先按移远 `md5.txt` 核对 FBF 文件并确认目标机型和版本兼容性。停止会占用模组串口、触发复位或重新拨号的蜂窝功能，检查供电和救援条件。本机升级互斥锁为 `/var/lock/linkg-qdloader.lock`。

```sh
./qdloader -V
./qdloader -c -f RG255AACNAAR02A06M16_fbf.bin
./qdloader -q -s 1-1
./qdloader -f RG255AACNAAR02A06M16_fbf.bin -t RG255AACNAAR02A06M16
```

`-c` 校验容器结构、型号、平台和整片擦除标志，不访问 USB。`-q` 通过正常态 AT 接口查询 ATI，结束时释放接口并恢复之前的驱动。烧录时传入 `-t` 可要求重启后的 `ATI Revision` 字段精确匹配预期。运行日志以单调时钟标注阶段。

| 退出码 | 含义 |
| --- | --- |
| 0 | 操作成功。升级流程指定目标版本时已通过精确 ATI 校验 |
| 1 | 普通失败。本次操作尚未开始 Flash 阶段，无法据此判断此前写入是否完整 |
| 2 | 命令行参数错误 |
| 3 | Flash 结果未知。保留蜂窝独占，禁止自动复位、恢复蜂窝或重刷，直到人工确认或受控救援 |
| 4 | 已收到 Flash 完成通知，后续 USB、AT 恢复或目标版本校验失败 |

Flash 状态在接受首个 bootloader 镜像前进入未知状态。此后发生设备错误报告、传输失败或完成超时，都按退出码 3 处理。LinkG 的正式调用需传目标版本，并在启动工具前取得蜂窝独占。

实板在 Flash 写入约 20% 时断电后，重新上电枚举 `2ecc:3002`，GETVERSION 返回 `LAPW / 5002 / 04252024`。该特征进入现有 ROM TIM/DKB 接力路径，不作为 Flash Loader 识别；其他未知处理器仍拒绝。新增模拟握手测试，完整掉电救援链路仍需实板复验。

升级命令默认自动发现唯一的正常态或下载态目标。正常态要求 `2c7c:600b` 且 USB product 为 `RG255AA-CN`。下载态的 `2ecc:3002` 可由其他 ASR 设备共用，自动选中后还要验证目标接在 LinkG 的 T113 USB1 控制器根端口 1 上，USB 总线号可以变化。发现多个候选时拒绝升级。`-q` 只查正常态。`-s` 可用来显式指定已核实的物理端口名或完整的 `/sys/bus/usb/devices/...` 路径。烧录过程中锁定已选的物理端口。
若操作开始时已经处于下载态，退出码 1 同样不证明旧固件完整。上层应维持蜂窝独占，直到同一物理端口恢复正常 USB、AT 驱动及 ATI 回读，或转入人工救援。

## 原厂路径与裁剪差异

1. `main.c` 处理参数并打开镜像。`upgrade.c` 调用 `fbfdownloader_read_map`，按文件末尾索引检查镜像类型和物理区段，读取 Flash 逻辑设备块之后的 `RG255AACN_AA` 和设备头中的 `PLAT_NEZHA3`，拒绝 `EraseAll`。历史板测复现过截断镜像使原厂解析器越界并段错误，预检必须先于 USB 和模式切换。
2. `qd_usb_scan → qd_usb_open → qd_switch_download` 验证正常态型号，从 USBFS 接口 3 发送原厂 `ATI`、两条 `AT+EGMR=0,...` 读取和 `AT+QDownLOAD=1`。进入下载态后通过同一物理端口枚举 `2ecc:3002`，打开接口 0。原厂表中的 `RG225A` 正常态标签与板上 RG255AA-CN 描述符不一致，下载态原先以 EC200A 路由到 FBF。以本板枚举和既有升级证据收敛这两个入口。
3. `fbfdownloader_main → WtptpDownLoad_GetDeviceBootType → WtptpDownLoad_DownloadImage` 保留 PREAMBLE、MESSAGE、GETVERSION、SELECTIMAGE、VERIFYIMAGE、DATAHEADER、DATA、DONE 和 DISCONNECT。若进入 ROM，按请求发送 DKB TIM 与 DKB，再重新枚举。正常软件切入的下载态实测直接报告 `NZA3 / 3311 / 06012014`，发送 Flash TIM 和三段式 FBFD。USB Bulk 发送超时 3000 ms、WTP 接收超时 5000 ms、协商数据块、原厂普通包大小及 500 ms Flash 轮询间隔保留。
4. 原厂 `PlatformReady` 或 `PlatformDisconnect` 结束写入轮询。旧下载节点退出后，工具在同一物理 USB 端口等待正常态和 AT 字符设备。每次 ATI 只在收到完整版本行及终止 OK 后才判为有效，指定 `-t` 时还要求版本完全一致。释放 USBFS 并确认同一 USB 实例的 AT 字符设备恢复后退出成功。USB 和 ATI 共用约 165 秒的慢启动轮询预算。超时报告错误，烧录操作不重试。
5. 移除 Unisoc PAC/FDL/NV 读写与合并、Aboot、MTK ADB、其他 USB 模组表、Android/厂商诊断开关及闲置接口。现有 RG255AA-CN FBF 容器已自带目标端的擦写配置与数据，主机原流程没有 NV 备份或重写命令。保留 FBF 内容原样及量产/校准相关区段的原厂处理，检查量产身份时以板测 IMEI 前后摘要为准。包里包含 `ReliableData`、RF 镜像等，主机没有把这些区段改写、跳过或改为全片擦除。

ROM 镜像发送完成后，在同一物理端口最多等待 11 秒识别新下载实例。旧 USB 设备继续存在期间保持等待。下载模式切换的 AT 阶段有 50 秒总预算，持续 URC 不会延长它。版本查询退出前确认 AT 字符设备恢复，正常态 USB 接口此前未绑定驱动时也会在退出时尝试重新绑定。

WTP 单次主机分配和 Bulk 请求预算为 1 MiB。按镜像剩余长度计算后的实际块超过预算时报告错误，正常协商块与 ROM 分包保持原样。

普通 WTP 回包校验实际头部长度、声明的载荷长度和响应命令。PREAMBLE 握手保留短回包格式，DATA 在 ROM 和 bootloader 路径都检查 ACK。收到设备 WTP 错误报告时记录原始错误码并停止，主机无法据此确认固件写入成功。

Flash 完成轮询使用独立的 300 秒单调时钟截止时间。这是 LinkG 的主机侧异常上限，参考原厂代码中 12 MB/120 秒的进度估算注释和本板约 45 秒的写入实测留出余量。截止时间约束轮询及剩余 USB 收发时间，正常收到完成通知后立即继续。到期报告 Flash 最终状态未知，不发出复位或自动重刷命令。烧录成功后的 USB 与 ATI 仍共用原有的 165 秒就绪预算。

ROM 与 bootloader 均按设备请求传输镜像。在进入下一阶段之前，分别确认 ROM TIM 与 DKB、Flash TIM 与 Flash 固件均已收到 DONE 确认。镜像确认以类型为准。

原厂将 PREAMBLE 用作兼容握手探测。保留其失败后继续查询的行为，后续 MESSAGE 与 GETVERSION 必须有效，且设备标识需匹配。

实板基线和最新往返记录见 [BOARD_VALIDATION.md](BOARD_VALIDATION.md)。

## 工程测试

在 Linux 构建机用本机编译器执行。CTest 使用模拟的 USB、Flash 状态及单调时钟，覆盖 WTP 正常路径、错误回包、Flash 截止时间、镜像成对完成与实际命令入口的退出码。ARM 交叉构建只生成升级工具。

```sh
cmake -S third_party/qdloader -B third_party/qdloader/out/host-test -DCMAKE_BUILD_TYPE=Release
cmake --build third_party/qdloader/out/host-test
(cd third_party/qdloader/out/host-test && ctest --output-on-failure)
```

## 源和固件记录

新版 FBF 应先使用 -c 校验。支持原厂 TIM 命名变体、连续或三段式 Flash、按设备 DDR 和镜像 ID 选择。新增格式的模拟覆盖与两份已实测固件的验证范围见 COMPATIBILITY_AUDIT.md。进度包含原厂根据 Flash 轮询估算的部分，不能作为精确的写入百分比。

原厂归档 SHA-256 为 `ca1c589949e7c4fda6c4a63d55f0104ed7bc9b359284e9be5fe55b7f04ac40b6`。针对原厂源码的体积基线重新构建，既有带调试信息的静态救援程序另行保留。

| 固件 | FBF 字节 | FBF SHA-256 |
| --- | ---: | --- |
| RG255AACNAAR02A06M16 | 7,076,044 | `af0585e2ff0d9943190716745c0876c029efb287e5c0ff01a1b8b24e0fa7367c` |
| RG255AACNAAR02A06M16_BETA261204_001 | 7,076,036 | `a5fd0f419d20a7006dd9b32053013b08579bf1b8f10ba50cb2d3acabbd7ccc02` |

对应的 FBF 文件均匹配移远随包 MD5。正式版归档未包含清单中的五个 `DBG/` 调试文件，烧录路径使用的 FBF 文件完整。Beta 随附说明将该构建限定于功能验证。本阶段板测用于这两个构建的可重复升级验收。
