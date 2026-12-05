# 本地补丁

构建脚本按文件名顺序将本目录中的 .patch 应用到临时解包的 BusyBox 1.37.0 源码树。

001-udhcpd-exclude-server-ip.patch 在 OFFER、ACK 和租约加载路径中排除服务器地址。启动时发现静态租约占用服务器地址会拒绝启动。针对服务器地址的 DHCPREQUEST 根据请求状态决定回复 NAK 或保持静默。
