# RG255AA-CN QDloader 兼容性审核

## 审核基线

- 移远原厂 `QDloader_Linux_Android_V1.2.0.tar.gz`，SHA-256 `ca1c589949e7c4fda6c4a63d55f0104ed7bc9b359284e9be5fe55b7f04ac40b6`。从原始压缩包独立展开。构建机既有同名目录的 `main.c`、`usbfs/usbfs.c`、`FBFDownloader/asr1.c`、`dloader/test.c` 存在历史修改，因此只用于解释既有构建，不作为原厂依据。
- LinkG 审核基线为 `edc941081a06a0e30acc7eabb83126b59baefe6e`。之后的未提交修改单列验证。使用 `LinkG_C_Code_Style_Guide.md`。
- 两份移远发放的 FBF 与包内 MD5 清单相符。正式版 7,076,044 字节，MD5 `e0bd567039af1e3c3c9f2aecd62fb7dd`。Beta 7,076,036 字节，MD5 `8d8e138aac7b2047a42695653b5721bb`。两份均包含一个 ROM TIM、一个 DKB、一个 Flash TIM 和一个三段 Flash 镜像。
- 审核关注 RG255AA-CN 可达链路。原厂目录中的其他平台代码按入口调用关系审核。

## 源码对照

| 原厂位置和函数 | LinkG 对应实现 | 差异及处置 |
| --- | --- | --- |
| `main.c` 的 `find_quectel_modem`、`strStartsWith`、`q_strrstr`、`get_port_from_cmd`、`qusb_read_speed_atime`、`ctimespec` | `usbfs.c` 的 `qd_usb_read`、`qd_usb_scan`，`main.c` 的端口参数 | 已验证正常态为 `2c7c:600b`、产品描述为 RG255AA-CN、AT 接口 3。已验证救援与 Loader 模式为 `2ecc:3002`、接口 0。原厂 `2ecc:3001` 归到 EC200A，尚无 RG255AA-CN 实板证据。下载态 ID 可共用，直接救援应固定已经确认的物理端口，保留型号及端口检查。 |
| `main.c` 的 `switch_to_download`、`query_firmware_version`、`main` 的 `_scan_modem` 和 `_repair_modem` | `qd_switch_download`、`qd_read_revision`、`qd_run`、`qd_wait_post_flash` | 原厂命令顺序保留。为 AT 接收的持续回包设绝对截止时间。ROM 返回 10 后需要在原端口等待新 USB 实例，原有实现遇到旧实例立即失败。升级后主动检查 USB、完整 ATI 和 AT 字符设备，保留最长 165 秒预算。 |
| `main.c` 的 `is_EG912YEMAB_upgrade`、其他机型路由、`usage`、`get_time` | `main.c` 的单机 CLI、`upgrade.c` 的 `qd_log` | EG912Y 专有版本检查和其他机型分派不进入 RG255AA-CN 的 FBF 链路。保留单调时间、固件预检、版本查询、明确端口和退出码。 |
| `usbfs.c` 的 `usbfs_decode`、`usbfs_open`、`usbfs_close`、`quectel_get_sysinfo_by_uevent`、扫描和 USB 查找函数 | `qd_usb_decode`、`qd_usb_open`、`qd_usb_close`、`qd_usb_read`、`qd_usb_at_ready` | 仍解析实际描述符并选择目标接口的 Bulk IN/OUT。正常 AT 接口已解绑的情况下，后续查询会尝试重绑。版本查询及烧录后的成功均检查同一实例的 AT 字符设备。进程被强杀时无法承诺执行用户态清理，下一次受控查询可尝试恢复。 |
| `usbfs.c` 的 `sendSync`、`recvSync`、`dump_data`、`connect_tcp_server`、`setInterface`、`sciu2sMessage*`、`set_line_state*` 和 usbmon 日志函数 | `qd_usb_send`、`sendSync`、`recvSync` | 保留 RG255AA-CN 的 Bulk 帧和超时，诊断截断和收发错误。原厂 ASR FBF 调用的 `need_zlp` 为 0。EC200S、Unisoc USB 控制请求、EC200T 特定 TCP 模式和 usbmon 属于其他产品分支或辅助调试。 |
| `WtptpDownloader.c` 的 `WriteUSB`、`WriteUSBWithNoRsp`、`ReadUSB`、`SendWtpMessage`、`SendPreamble` | 同名函数 | 命令长度、PREAMBLE 短回包及失败后继续探测保留。普通响应校验实际头长、DLEN、命令和 ACK。MESSAGE 可接受 NACK。 |
| `GetWtpMessage`、`GetVersion`、`WtptpDownLoad_GetDeviceType`、`WtptpDownLoad_GetDeviceBootType` | 同名协议处理及内联识别 | 严格校验 `NZA3/3311/06012014` 的已知 Loader 和实板采到的 `LAPW/5002/04252024` ROM 签名。保留既有 NZA3 ROM 分支。原厂把平台表中非 Loader 响应分到 ROM，尚未测得其他 RG255AA-CN ROM 签名。设备错误必须向上传播，持续 Busy 受 300 秒 Flash 状态预算约束。 |
| `SelectImage`、`VerifyImage`、`DataHeader`、`Data`、`Done`、`Disconnect`、`GetPacketSize`、`WtptpDownLoad_DownloadImage` | 同名函数和已完成镜像记录 | 保留 TIM 全量发送、DKB 与普通 Flash 镜像跳过四字节镜像标识、ROM 带头分包及 Loader 快速原始数据。完成条件要求必要镜像覆盖和 Ready/Disconnect。异常缓冲限制采用主机预算，保持实际正常分包。原厂按 GETVERSION 的 DDR 数据和镜像 ID 选取 FBF，基线固定两种镜像，属于需恢复的兼容范围。 |
| `asr1.c` 的 `my_fseek`、`my_fread`、`BinFileWtp_InitParameter2`、`fbfdownloader_read_map`、`InitInstanceParams` | `qd_fbf_read_entry`、`qd_fbf_check_layout`、`qd_fbf_check_headers`、`fbfdownloader_read_map` | 保留尾部索引并强化文件、偏移、长度、型号、平台、EraseAll 检查。基线额外限制确切名称、固定四项和固定物理顺序。原厂的 TIM 名称变体、连续/分段镜像和合法设备匹配应恢复，不因放宽格式而放宽字节边界或擦除限制。 |
| `BinFileWtp_FseekBin`、`BinFileWtp_ReadBinFile`、`BinFileWtp_GetFileSize` | `qd_fbf_read` | 按逻辑顺序拼接物理区段，保留间隙跳过与短读失败；不复制或修改固件中的分区数据。 |
| `EndianConvertMasterBlockHeader`、`EndianConvertDeviceHeader_V11`、`WtptpDownLoad_ParseTim`、`WtptpDownLoad_InitializeBL`、`fbfdownloader_main`，以及 `BinFile.h`、`wtp.h` | FBF 读头、`fbfdownloader_main` 和 WTP 定义 | 保留参与传输的字段、目标平台号和小端语义。原厂 ParseTim 描述 TIM 版本和条目，其返回值未用于终止，Flash 参数和校准相关数据由原封不动的目标端镜像处理。 |
| `dloader/pac.c`、`dloader/test.c`、`dloader/nv.c`、`dloader/crc.c`、`dloader/j_queue.c`、`dloader/xml.c`、对应头文件 | 不构建 | 只从 PAC/Unisoc 的 `dloader_main` 分派可达，包括 NV 备份合并、CRC、XML、分区。RG255AA-CN 的原厂 FBF 路径不调用它们。删除 PAC NV 合并不会删掉 FBF 包中的 `ReliableData` 或 RF 镜像。实际 NV/RF 完整性需要独立实板证据。 |
| `aboot/aboot.c`、`aboot/ethos.c`、`aboot/uip.c`、`aboot/ethos.h` | 不构建 | 从 EC200S 的 `aboot_main` 可达。ETHOS、SMUX、UDP 和 sparse 下载都不进入目标 FBF 路径。 |
| `percent.c`、`std_c.h`、`Makefile`、`Android.mk`、`groups`、`ReleaseNote.txt`、`log/` | `qd_log`、进度函数、CMake 和 Tina ARM 交叉编译脚本 | 进度保留原厂统计和估算特点，仅作为过程显示。原厂 Android/其他平台依赖与示例日志不进独立 ARM 工具。 |

## 重点风险和验证要求

- 实板已得到 LAPW 回包。旧版在 GETVERSION 后误拒绝，未写入新 Flash。单独使用 `edc9410` 的一次受控尝试则在 PREAMBLE/GETVERSION 收包超时，未到签名判断，也未开始擦写。两次故障点不同。
- 直接从下载态执行时，退出码 1 只说明本次尚未开始 Flash。先前 Flash 的状态仍可能未知。救援进程退出后，调用方应结合入口模式、最终 USB 模式和版本读回，不能依据单个退出码恢复业务。
- USB 掉线、AT 重新绑定、有效签名、ROM 接力和 Flash 完成应分别验证。实板掉电需操作者配合，验证前保留异常现场。
- 当前仅有两份已确认目标 FBF。通用原厂代码支持的多 DDR、指定诸型号和附加镜像不等于这些配置已在 RG255AA-CN 实物上验证。恢复可确认的选取规则，避免通过未知 VID 或平台尝试写入。
- NV/RF 保护通过目录和传输内容审查，未做独立读回时不能写为已验证。旧测试的 IMEI 保持一致仅覆盖身份项。

## 已落地的修改和验证

| 修改 | 实现位置 | 自动化证据 |
| --- | --- | --- |
| 允许实际 LAPW ROM，并保留平台和握手校验 | `FBFDownloader/WtptpDownloader.c` | 实测签名、错误日期及未知处理器分别验证。 |
| ROM 接力等待同端口的新设备实例，最长 11 秒 | `upgrade.c` 的 `qd_wait_rom_loader` | 通过实际 CLI 与真实 WTP 状态机模拟。原 ROM 保持 2.4 秒、端口短暂消失、新 Loader 随后出现。另覆盖超时与再次进入 ROM。 |
| 下载模式切换限制为 50 秒，版本查询等待 AT 驱动恢复 | `upgrade.c` 的 `qd_switch_download` 和 `qd_wait_at_restore` | 不断回包的 AT 模拟仍按总时限退出。AT 不恢复时查询不报告成功。 |
| 调整 AT 接口驱动清理和失败传播 | `usbfs/usbfs.c` 的 `qd_usb_open` 和 `qd_usb_close` | 模拟未绑定驱动、claim 失败、重绑失败和内核已完成绑定。 |
| 按实际数据长度限制单次主机分配和 Bulk 大小 | `FBFDownloader/WtptpDownloader.c` | 过大块在发送前拒绝。维持既有协商和分包。 |
| 恢复 TIM 名称、连续或三段式和 DDR/镜像 ID 选择 | `FBFDownloader/asr1.c` 和 `FBFDownloader/WtptpDownloader.c` | 覆盖精确 DDR、通用回退、无匹配、多个数据镜像、同段共享、错型号、型号头边界、擦除标志和截断。 |
| 退出码仍描述当前调用 | `upgrade.c` 和 `README.md` | 独立测试验证成功、参数错误、早期失败、Flash 未知和写入后验证失败。 |

- 原生测试 63 项，通过 63 项。Tina ARM GCC 8.3.0 编译 26,120 字节，为 ARMv7-A hard-float、动态链接 `libc.so.6`。两次独立构建字节一致，SHA-256 `e7313f9f3062574aca7d2767966073d3b0d41d639dafc7bba6170361aa6d15ca`。TEXT 22,669，DATA 456，BSS 17,280 字节。
- 两个实际 FBF 的主机 `-c` 预检均成功。逐字节对比原始目录区段的逻辑拼接规则，两个包的 ROM TIM、DKB、Flash TIM 和 FBFD 的八份输出内容均一致。两份 FBF 的内容没有被改写。
- 以上仅验证当前实现、模拟边界和提供的固件样本。DDR 变体及额外镜像保持模拟验证状态。

## 实板实测与验收台账

| 项目 | 状态 | 记录 |
| --- | --- | --- |
| 历史正常升级、降级 | 既有版本已通过 | 历史数据见 BOARD_VALIDATION.md。当前候选版本尚未完成正常往返实板复验。 |
| 当前故障的 LAPW 识别 | 通过 | 用户完成空闲状态掉电上电后，候选程序实机识别 LAPW 并通过 SELECTIMAGE、VERIFYIMAGE，传完 ROM TIM。 |
| 当前故障的完整 BootROM 恢复 | 未通过 | ROM TIM 后 DONE 收包超时，约 5.1 秒退出 1。仍枚举 `2ecc:3002`。没有传输 DKB 或进入 Flash。 |
| 三轮正常升级及降级 | 待执行 | 需要先恢复现有救援态。 |
| 写入早期、中期、后期掉电救援 | 尚未完成 | 物理断电由操作者配合。 |
| 恢复后 ATI、IMEI、SIM、网络和数据 | 尚未完成 | 当前故障状态下没有可用的正常 AT 端口。 |
| NV 和 RF 校准完整性 | 尚未验证 | FBF 输入与输出字节对照不能代替实板数据读回。 |

当前候选版未达到定版条件。

### 原始归档工具实板对照

用户在上一轮程序已退出后执行空闲掉电上电。随后使用原始归档源码构建的 Tina ARM 工具对同一物理端口和同一 Beta FBF 做一次测试。原厂构建仅对 Unisoc 源码的格式告警放宽编译选项，源码未改。对照产物 SHA-256 为 `fcf5d751d12ef890ef7cf7356998346ce41836fade8ec4d95d64332ed3b0d66c`。

两种工具均识别 `LAPW / 5002 / 04252024`、发送同一份 7,628 字节 ROM TIM、成功到达 DONE 命令。候选版 5.068 秒失败，原厂 5.070 秒失败。两次均在等待 `0x30` 回包时超时，未发送 DKB 或开始 Flash 擦写。试后模组保持 `2ecc:3002`。把原厂未修改的 FBF 索引、seek 和 read 函数直接用于两份正式镜像，各四个传输流与候选实现逐字节一致。

原厂也要求 DONE 成功才继续，因此当前缺少该 BootROM 接受 TIM 的依据。需移远确认此款模组、ROM 版本和 FBF 的救援 Loader 或给出经验证的原厂恢复方法。文档列出的 QFlash 是待核实的厂商入口，尚未在这块板上运行。正常往返和写入中断电验收仍被当前无法恢复正常 USB 的状态阻塞。

### 延长 DONE 等待的隔离诊断

操作者重启后，在同一端口运行独立诊断工具。该工具仅接受已经枚举的 LAPW 下载态，只向 ROM 发送 TIM，随后等待 DONE，未发送 DKB 或启动 Flash 擦写。原本 5 秒的 DONE 等待单独延长到 30 秒，仍在 30.392 秒超时，退出码为 1，USB 仍为 2ecc:3002。此结果说明本次等待窗口内没有收到确认。诊断工具的改动未进入正式 QDloader。
