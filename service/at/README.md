# LinkG AT临时维护

- UDP 29610，允许以太网、LinkG虚拟接口和回环入口。
- 指令名称不区分大小写；密码和on/off参数区分大小写。
- 使用与LQ10相同形式的固定随机工厂密码：32字节随机数，以64个十六进制字符表示。两产品不要复用同一密码。
- 工厂密码不编译进固件或提交仓库。设备从 /etc/linkg/factory_password 读取，要求root所有、普通文件且组/其他用户无权限。缺失或无效时拒绝授权；不影响基础AT服务。

## 指令

| 指令 | 功能 | 权限 |
| --- | --- | --- |
| AT | 连通性检测 | 普通 |
| AT+FACTORY=<password> | 获取60秒临时工厂权限 | 普通 |
| AT+SSH=on | 开启60分钟SSH维护 | 工厂 |
| AT+SSH=off | 关闭SSH | 工厂 |
| AT+SSH? | 查询Dropbear进程状态 | 工厂 |
| AT+SSH=? | 查询支持的参数 | 工厂 |
| AT+RFTEST | 使用固定参数启动20秒射频强发测试 | 工厂 |
| AT+RFTEST=<seconds> | 使用固定参数启动指定时长测试，范围10至120秒 | 工厂 |

使用同一个UDP socket发送认证和后续指令。工厂授权绑定客户端源IP、源端口、本机目的地址和入口接口；只保留一个授权会话。认证失败限频1秒。会话到期后须重新认证；SSH维护期限独立计时，重复on不延长。LinkG服务停止会清理临时授权和本模块启动的SSH。

## 密码配置

在可信研发电脑上执行一次（已有密码文件时不要覆盖）：

    umask 077
    mkdir -p ~/.config/linkg
    if [ ! -e ~/.config/linkg/factory_password ]; then
        python3 -c 'import secrets; print(secrets.token_hex(32))' > ~/.config/linkg/factory_password
    fi

在设备仍可通过SSH登录时，将密码文件安全传入设备：

    ssh root@192.168.1.1 'umask 077; mkdir -p /etc/linkg && chmod 700 /etc/linkg && cat > /etc/linkg/factory_password && chmod 600 /etc/linkg/factory_password' < ~/.config/linkg/factory_password

也可在生产阶段通过可信烧录流程写入该文件。需验证目标系统的/etc持久化策略。不要将密码放入公开发布包、用户配置导出或Git。升级前先确认密码已配置，保留串口控制台等恢复手段。

## 验证和限制

默认编译配置关闭SSH。维护状态仅保存在内存。SSH启停复用/etc/init.d/dropbear，进程状态通过procfs确认，与LQ10的pidof语义相近；该状态不等价于端口可达性。关闭失败时重试并报告ERROR。现有系统root密码和Dropbear认证配置保持不变。

固定密码是明文UDP凭据，客户端绑定不是加密认证，不能防止抓包、重放或来源伪造。仅在可信维护网络中使用。正式发布前必须验证设备开机自启动、SSH监听范围、登录认证及停止脚本能否回收已建立会话。超时由AT服务线程管理，进程被SIGKILL时依赖Supervisor重新启动LinkG并执行默认关闭策略；此版本不包含独立的SSH守护进程或Supervisor维护协议。不得将其视为已完成独立故障安全验证的远程维护系统。


## APN用户配置

APN配置指令属于普通用户功能，不需要执行AT+FACTORY。工厂授权仍仅用于SSH等研发维护指令。

| 指令 | 功能 | 权限 |
| --- | --- | --- |
| AT+APN=ADD,"operator","apn" | 添加指定运营商的动态APN | 普通 |
| AT+APN=SET,"apn" | 设置用户指定APN | 普通 |
| AT+APN=SET,"" | 清除用户指定APN，恢复自动选择 | 普通 |
| AT+APN? | 查询用户指定APN | 普通 |
| AT+APN=LIST,"operator" | 查询指定运营商的动态APN列表 | 普通 |
| AT+APN=? | 查询APN指令格式 | 普通 |
| AT+CELLULAR=RESTART | 请求Cellular完整重启并应用最新配置 | 普通 |
| AT+CELLULAR=? | 查询Cellular支持的操作 | 普通 |

operator支持mobile、unicom、telecom和broadnet。APN长度不超过100个字符，仅允许字母、数字、点和连字符。LIST仅返回AT添加的动态APN，不包含固件内置默认APN。

ADD和SET只更新/app/linkgUser.json及全局内存配置，不更新当前Network配置副本、不直接操作Modem，也不自动重启Cellular。SET允许保存语法有效但尚未加入当前运营商列表的APN；PDP选择时若当前SIM运营商的默认及动态列表均不包含该APN，则回退到运营商默认APN。

完成配置后，由用户主动执行AT+CELLULAR=RESTART。该指令只向Network Manager提交异步重启请求，返回restart=accepted表示请求已接受，不代表模组已经完成注册或PDP已经上线。Cellular Owner重新初始化时重新读取全局配置并应用APN。蜂窝模块未启用、Network未运行或Cellular独占维护冲突时返回ERROR，原配置仍然保留。


## 工厂射频测试

射频测试必须先通过同一UDP客户端执行 `AT+FACTORY=<password>` 获取工厂授权。授权有效期为60秒，绑定客户端源IP、源端口、本机目的地址和入口接口。

- `AT+RFTEST`：启动默认20秒测试。
- `AT+RFTEST=30`：启动30秒测试，允许范围为10至120秒。
- 测试配置固定为LTE B41、20MHz、2593.000MHz、20dBm，不接受用户修改频段、带宽、频率或功率。
- 指令返回 `accepted` 和任务编号仅表示后台任务已受理，不代表强发已完成或测试结果合格。
- 测试期间由射频测试模块独占蜂窝资源，自动关闭强发、退出FTM并恢复原蜂窝服务。升级、测速、串口诊断、信道扫描及配置事务冲突时拒绝启动。
- 不提供Web入口、状态查询或独立停止指令；测试时长到期后由后台任务自动收尾。
