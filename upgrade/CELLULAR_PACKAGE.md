# 5G 固件打包（第一阶段）

当前已支持主机打包及设备端包校验，尚未接入实际5G烧录，包含 cellular 目录的包不得用于正式设备升级。

- QDloader 是所有系统升级包的必需文件，放入 app/bin/qdloader，必须为非空普通文件（打包权限 0755），纳入 FILES.txt 并随 App Release A/B 安装。不携带5G固件时也不能省略。旧包缺少该工具时，新版后端拒绝安装。
- 可选的 cellular 目录与 app、www、kernel 同级，BIN 仅供设备端临时升级使用，不安装到持久化目录。
- 不携带 5G 固件时，删除（或移出）整个 cellular 目录；空目录或只存在一个文件均为错误。
- 携带 5G 固件时，目录只允许 firmware_fbf.bin 和 firmware.json 两个非空普通文件，禁止符号链接。
- FILES.txt 自动记录两个文件的大小、权限及 SHA-256。型号和版本字段只是发布元数据，FBF 结构及实际版本校验由后续设备端实现。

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

不要将未经授权分发的模组镜像或包含该镜像的归档提交到公开仓库。此阶段不要覆盖或发布正式 OTA 产物；先在独立工作区执行打包测试。

```bash
python3 test/upgrade/test_cellular_package.py
```
