# BusyBox udhcpd

LinkG 固件使用的独立 DHCPv4 服务端组件。构建产物输出至 `output/bin/arm/udhcpd`，运行时 LinkG 使用 `/usr/bin/udhcpd`。

## 源码

- BusyBox 1.37.0。选定时上游 `1_37_stable` 和 `1_37_0` 均指向 `be7d1b7b1701d225379bc1665487ed0871b592a5`。
- [官方源码归档](https://busybox.net/downloads/busybox-1.37.0.tar.bz2)及[官方 SHA256](https://busybox.net/downloads/busybox-1.37.0.tar.bz2.sha256)。
- 固定 SHA256 为 `3311dff32e746499f4df0d5df04d7eb396382d7e108bb9250e7b519b837043a4`。
- 完整原版源码和校验文件位于 `upstream/`。`LICENSE` 和 `AUTHORS` 保留上游内容。

## 构建

默认使用 Tina SDK 的 GCC 8.3 ARM 工具链并构建动态链接版本。`LICHEE_TOP_DIR` 和 `T113_TOOLCHAIN_DIR` 可指定 SDK 与工具链目录。

```sh
cd /home/dawn/project/linkg-v2
third_party/busybox/build.sh output/bin/arm
```

`config/udhcpd.config` 以 BusyBox 最小配置为基底启用 `udhcpd`、帮助、pidfile、syslog 和 DHCP 域名搜索选项。构建时检查 applet 表仅包含 `udhcpd`。动态版通过 Tina 已有的 `/lib/ld-linux-armhf.so.3` 加载，仅直接依赖 `libc.so.6`。使用 `LINKG_UDHCPD_LINKAGE=static` 可编译静态版。

构建在临时目录解包、校验并应用 `patches/` 中的本地补丁。服务器自身 IP 排除由 `001-udhcpd-exclude-server-ip.patch` 实现。LinkG 配置完整的 /24 地址池（.1～.254），以实际网关地址为保留项，最多分配 253 个租约。
