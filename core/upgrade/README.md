# OTA 后端与 Web 快速参考

入口：`#/system/upgrade`。上传接口为 `POST /cgi-bin/upgrade` 原始文件字节流，Content-Length 最大 64 MiB，不能使用 multipart/form-data。CGI 成功只表示上传到 `/tmp/upgrade.tar.gz`。

WebCmd 1021 需参数 `{"confirm":true}`，返回 accepted 只表示任务已接收。1022 每次读取 `/app/version/version_state.json` 的 upgrade_state；文件损坏或不可读返回明确错误，不使用内存 idle 冒充结果。

## 后台顺序

```text
CGI锁下接管文件 → 持久化verifying → eventfd唤醒linkg_thread_t
  → archive_extract → manifest_verify
  → 持久化installing → 备用App/Web安装并同步
  → 比较kernel/boot.img的SHA-256
  → 确有差异时持久化flashing → 写备用分区 → 重新打开读回校验
  → 持久化installing → 可选system_install
  → 重新核对完整状态和实际Kernel
  → JSON候选及rebooting → ENV批处理/读回 → 请求应用清理和整机重启
  → Supervisor testing → completed或rolling_back / rolled_back
```

空闲 worker 使用 poll(-1) 等待 eventfd。已接受任务在停止时等待完成，不因普通清理中断 Flash/ENV 写工具。拒绝请求不消费上传包；单任务租约与状态文件 CAS 防止跨进程覆盖。

安装期间不修改稳定 App/Web 或两条 current。压缩包与解压 Kernel 始终在 tmpfs，Kernel 不复制到 `/app`。App-only 或相同 Kernel 复用稳定槽位，ENV已匹配时不重复擦写。

失败先恢复稳定 JSON 目标，再修复 ENV。无法确定的结果保留给启动恢复，不请求依赖成功的 reboot，也不虚假确认稳定版本。共享系统文件不随 App/Web 回滚。

## 文件地图

| 文件 | 职责 |
|---|---|
| linkg_upgrade.c | 线程生命周期、单任务互斥、上传包接管及流水线 |
| upgrade_archive.c / upgrade_manifest.c | 归档目录及 FILES.txt 校验 |
| upgrade_install.c | 只安装非稳定 Release 的 App/Web |
| upgrade_kernel.c | 活动槽位保护、比较、备用 NOR 写入及读回 |
| upgrade_system.c | 可选系统声明预检查、临时文件和原子替换 |
| upgrade_commit.c | 安装租约、阶段 CAS、JSON→ENV 事务及失败恢复 |
| infra/base/linkg_release_state.c | 共用严格状态格式及跨进程锁 |
| infra/base/linkg_atomic_file.c | 有界读取及 fsync/rename 持久化 |
| infra/base/linkg_boot_env.c | 共用 ENV 锁、读写工具生命周期及读回 |
| service/web/handlers/web_handler_upgrade.c | 1021/1022 |
| www/js/pages/system_upgrade.js | 上传、确认、状态、重启重连和退出清理 |

## 发布

先构建本版 LinkG、Supervisor 和 QDloader，将对应 ARM 程序与最新 www 放入 `upgrade/app/bin/linkg`、`upgrade/app/usr/sbin/linkg-supervisor`、`upgrade/app/bin/qdloader`、`upgrade/www`。更新管理程序时保留 `upgrade/system_install.json` 固定路径声明。不更新 Kernel 时从待打包目录移除 kernel/boot.img；保留时按需比较和刷写。

```bash
./upgrade/build.sh
```

包名读取仓库 VERSION。打包脚本在临时 staging 中生成 Web 缓存指纹，指纹不是软件版本；最终包顶层只有 upgrade/。首次必须先部署兼容的 Supervisor 并让它实际启动，再用新 LinkG 执行 OTA。详见 `supervisor/README.md` 和 `upgrade/SUPERVISOR_UPDATE.md`。

## 隔离测试

```bash
python3 test/upgrade/build_tests.py
python3 test/upgrade/test_ota.py
python3 test/upgrade/test_system_install.py
```

测试目标固定放在 build-native/ota。使用普通文件模拟 Flash，链接包装限制系统安装根目录，原有 ENV 替身及重启标记模拟持久化与复位；不触及真实开发板。

## 5G 固件接入

所有升级包必须携带 app/bin/qdloader，必须为非空、权限 0755 的普通文件，并通过 FILES.txt 完整性校验。缺少该工具的旧包不再接受。可选 cellular 目录只允许 firmware_fbf.bin 和 firmware.json，二者必须同时出现并通过 FILES.txt 完整性校验。设备端读取型号和目标 ATI 版本，不将 BIN 复制到 App Release。普通不带 cellular 的包在通过校验后走原有升级流程。

携带固件时先执行包内 app/bin/qdloader -c -f 进行 FBF 预检，然后取得蜂窝独占权限。检测唯一匹配的 USB 设备：2c7c:600b 且 product 为 RG255AA-CN 时执行 -q 读取实时 ATI Revision（不使用持久化版本缓存），版本完全相同则不烧录；2ecc:3002 下载态不查询版本，直接进入烧录。正常态版本不同与下载态共用 app/bin/qdloader -f firmware_fbf.bin -t <目标版本>，不传 -s，不硬编码 USB 总线号。此自动选择基于产品仅有一个板载目标模组的约束，多个候选或身份异常拒绝升级。包内工具必须支持无 -s 下载态自动识别；该能力须由 QDloader 另行验证。

版本查询通过独占维护避免与正常 AT Owner 竞争，版本一致也会短暂停止并恢复蜂窝。-q 必须正常退出且输出唯一有效的 ATI Revision 行。只有烧录返回 0 才继续 App/Web/Kernel 更新。错误退出、信号终止和未知返回码均不重刷、不自动复位；烧录失败保持蜂窝保护，用户断电重新上电后再上传完整升级包。无固件包不进入该流程。

### 5G 掉电恢复和蜂窝独占接入约定

5G 固件处理必须发生在备用 App/Web 安装和 Kernel 写入之前。若此阶段整机掉电，Supervisor 将中断的 verifying 状态恢复为 failed，仍以原稳定 Release/Kernel 启动；/tmp 中的升级包随 tmpfs 清空。用户使用原有 Web 重新上传完整升级包即可，不要求新增救援页面。前提是原稳定版本已经支持5G升级接入，且可通过以太网或Wi-Fi访问。

通用蜂窝维护使用 linkg_network_cellular_task_start_ex，复用 Owner 停止、反初始化和恢复流程，不调用 RF 专属的驻网、公网就绪检查或遗留 FTM 恢复；未确认安全恢复时保持故障保护。RF 旧接口行为保留。升级线程等待维护完成回调，烧录子进程不经过 shell、同步 waitpid 回收，不因取消请求强制终止烧录。工作区及任务包仅在任务结束后清理。整机掉电与应用进程单独被强制杀死不同：后者可能遗留子进程和 /tmp 工作区，本阶段不提供同一次开机内的自动接管或续传，异常时应断电后重新上传，正式发布前仍需验证该边界。

主机回归：python3 test/upgrade/test_cellular_install.py。真实正常升级、降级、掉电救援及目标工具无 -s 自动识别须在实板验证后才可发布。


### 升级进度反馈

1022返回当前任务progress和progress_indeterminate；后者表示正在执行无法精确计量的操作。总进度按解包/校验0–15、5G 15–50、App/Web 50–70、Kernel 70–94、系统安装及提交94–99分配，百分比是阶段权重而不是总字节比例。无可选镜像或版本一致直接跳过。5G接收QDloader标准输出的Flash progress（工具估算）并保留原日志；App/Web保持cp -a和syncfs，按完成的子操作更新里程碑，不伪造文件复制比例。Kernel按实际NOR擦除批次、写入及SHA-256读回字节数上报，仍完整擦除备用分区，原事务写入前检查与失败处理不变。Web在重启验证前最多显示99%，仅Supervisor确认completed显示升级成功100%。
