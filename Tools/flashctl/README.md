# LinkG Flash 写保护诊断与解除

适用于 LinkG T113 搭配 Winbond W25Q256JVEIQ 的维护场景。板上只需一个 `linkg_wp.ko`。每次加载执行一次，结果输出到内核日志。卸载后可以换参数再次加载。无需运行板端脚本、重启 LinkG 或配置开机自启。

**新版不带参数时只读。旧版 `flash_unlock.ko` 不带参数会写入，不能混用。**

## 1. 先诊断

先根据板卡物料和固件归档核对 Flash 型号、内核构建和模块摘要。JEDEC ID 相同的芯片可能有不同的寄存器定义。使用 root 登录维护终端，将匹配的模块传到 `/tmp/linkg_wp.ko`。

```sh
uname -a
sha256sum /tmp/linkg_wp.ko
insmod /tmp/linkg_wp.ko action=status && rmmod linkg_wp
dmesg | grep 'linkg_wp:' | tail -6
```

省略 `action=status` 也只读。只看本次加载对应的时间和 `action`。如果模块已加载，先确认占用情况。若加载失败，不要把旧日志当作此次结果。

典型整片保护示例

```text
linkg_wp: action=status
linkg_wp: before JEDEC=EF4019 SR1=FC SR2=02 SR3=61
linkg_wp: BP=F CMP=0 WPS=0 SRP=1 SRL=0 protection=FULL
linkg_wp: status only, eligible=yes, no write
```

| 输出 | 含义和处理 |
| --- | --- |
| `NONE` | 当前无范围保护。无需解锁，若仍不能保存文件，排查文件系统和介质 |
| `FULL` | 整片范围保护。仅 `eligible=yes` 对应已适配的读数 |
| `PARTIAL` | 部分区域受保护，保留原设置 |
| `INDIVIDUAL` | 独立块保护模式，无法由 BP 判断实际锁定范围 |
| `eligible=no` | 不符合本工具的写入条件，停止操作 |

`eligible=yes` 只表示寄存器匹配。仍需确认该板的保护是异常设置，且允许取消。BP、CMP、WPS 用于判断保护区域，SRP、SRL 影响状态寄存器能否修改。

## 2. 持久解除

**只有明确需要恢复时才执行。** 先备份原始 Flash、生产信息及当前可见配置。保持稳定供电，停止升级和业务写入。系统挂载的 JFFS2 可能在解锁后立即写入。工具不会自动检查挂载或暂停文件系统，存在积压写入或文件系统异常时优先使用隔离的维护环境。

核实型号后，在同一台设备上执行以下命令。必须同时指定操作和型号，缺少确认或型号错误会拒绝写入。

```sh
insmod /tmp/linkg_wp.ko action=unlock-persistent confirm=W25Q256JVEIQ && rmmod linkg_wp
dmesg | grep 'linkg_wp:' | tail -8
```

本次加载会在现有 SPI NOR 驱动锁内重新读取三次 ID 和状态，不依赖上一次的日志。仅对 `EF4019` 且三次一致的 `FC 02 61` 执行一次非易失性写入。只清除 SR1 的 BP[3:0]，保留 SRP 与 TB。不会直接写 SR2、SR3、操作 PC6 或擦除数据分区。没有临时解锁功能。

| 输出 | 处理 |
| --- | --- |
| `after JEDEC=EF4019 SR1=C0 SR2=02 SR3=61` 和 `BP cleared, SR1/SR2/SR3 verified` | 写后已连续三次读回并验证 |
| `already unprotected, no write` | 已无范围保护，跳过写入 |
| `stopped`、写入失败或读回不符 | 立即停止，保留日志及供电，重新只读诊断。写入报错时也可能已改变状态 |

卸载模块不会恢复旧保护位。按第 1 节复查 `protection=NONE`，再按维护计划验证真实文件保存、断电保持或烧录结果。寄存器读回成功不能证明文件系统已经修复。若仍保持原值，可检查写状态寄存器期间的 WP# 条件，禁止在运行中强制改变 PC6 复用。

## 3. 独立编译

在 LinkG 仓库根目录执行以下命令。编译脚本使用已构建的 ARM Linux 内核和 Kbuild，默认 SDK 位于 `$HOME/t113_tina5.0_v1.2`。

```sh
./Tools/flashctl/build.sh
```

使用其他已构建内核时，可设置 `SDK`，或直接指定内核构建目录与交叉编译器前缀。

```sh
KDIR=/path/to/kernel/build CROSS_COMPILE=/path/to/bin/arm-linux-gnueabi- ./Tools/flashctl/build.sh
```

脚本输出内核版本、模块 SHA-256 和 `Tools/output/flashctl/linkg_wp.ko`。仅在编译成功后使用新产物。脚本不调用 CGI、LinkG 主程序或固件构建。现有 `Tools/build.sh` 会清理整个 `Tools/output`，请按固件版本独立归档模块。

模块依赖内核私有结构。请使用对应的内核源码、配置、Module.symvers 和工具链。仅内核版本或 vermagic 一致不足以保证兼容，禁止强制加载。寄存器定义参见 [Winbond W25Q256JV 手册](https://www.mouser.com/catalog/specsheets/Winbond%20Electronics%20Corporation_08-25-2025_W25Q256JV.pdf#page=31) 第 7.1、8.2.5 节。
