# 5G 固件与加密升级包

在仓库根目录执行 `./upgrade/build.sh`，生成 `upgrade/output/linkg-upgrade-v<版本>.lgu`。打包机需安装 Python cryptography 并配置 `upgrade/upgrade.key`。设备端依次执行认证解密、解压、清单校验、蜂窝固件解析和包内 QDloader 预检。随后按模组身份和实际版本决定是否烧录，完成后再安装 App/Web 和处理 Kernel。详见 [OTA 后端与 Web 快速参考](../core/upgrade/README.md)。

- QDloader 是所有系统升级包的必需文件，放入 app/bin/qdloader，必须为非空普通文件（打包权限 0755），纳入 FILES.txt 并随 App Release A/B 安装。不携带5G固件时也不能省略。旧包缺少该工具时，新版后端拒绝安装。
- 可选的 cellular 目录与 app、www、kernel 同级，BIN 仅供设备端临时升级使用，不安装到持久化目录。
- 不携带 5G 固件时，删除（或移出）整个 cellular 目录；空目录或只存在一个文件均为错误。
- 携带 5G 固件时，目录只允许 firmware_fbf.bin 和 firmware.json 两个非空普通文件，禁止符号链接。
- FILES.txt 自动记录两个文件的大小、权限及 SHA-256。型号和版本字段只是发布元数据，包内 QDloader 通过 `-c -f` 预检 FBF 结构和型号。正常态设备使用实时 ATI Revision 与目标版本比较。

在仓库根目录，使用已经验证的实际 FBF 文件及其准确 ATI Revision（以下为 Beta 示例）：

```bash
third_party/qdloader/build.sh third_party/qdloader/out/arm
install -m 0755 third_party/qdloader/out/arm/qdloader upgrade/app/bin/qdloader
mkdir -p upgrade/cellular
install -m 0644 /mnt/hgfs/share_file_to_ubuntu/RG255AACNAAR02A06M16_BETA261204_001_fbf.bin upgrade/cellular/firmware_fbf.bin
cat > upgrade/cellular/firmware.json <<'JSON'
{
    "model": "RG255AA-CN",
    "version": "RG255AACNAAR02A06M16_BETA261204_001"
}
JSON
./upgrade/build.sh
```

仅分发已获授权的固件。打包脚本识别 `upgrade/cellular/`，备份目录 `upgrade/cellular.bac/` 不参与打包。检查打包输出的 `Cellular: included` 和版本，实测时记录临时空间及 RAM 峰值。FBF 预检只验证固件结构和型号，完整升级验收应覆盖实际烧录、版本复核与重启确认。
