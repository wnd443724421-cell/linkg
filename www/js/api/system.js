(function () {
    "use strict";

    const RECONNECT_INTERVAL_MS = 1500;
    const SERVICE_WAIT_MS       = 75000;
    const SYSTEM_WAIT_MS        = 120000;

    let restartState = {
        busy: false,
        connected: false,
        scope: null,
        phase: "idle",
        message: "",
        kind: ""
    };
    const restartListeners = new Set();

    function getRestartState()
    {
        return Object.assign({}, restartState);
    }

    function publishRestartState(update)
    {
        restartState = Object.assign({}, restartState, update);
        restartListeners.forEach(function (listener) {
            try
            {
                listener(getRestartState());
            }
            catch (error)
            {
                console.warn("系统重启状态监听失败：", error.message);
            }
        });
    }

    function subscribeRestart(listener)
    {
        if (typeof listener !== "function") { return function () {}; }
        restartListeners.add(listener);
        listener(getRestartState());
        return function () { restartListeners.delete(listener); };
    }

    function wait(ms)
    {
        return new Promise(function (resolve) { setTimeout(resolve, ms); });
    }

    /**
     * 统一执行服务或整机重启，并通过服务实例变化确认恢复。
     * 任务独立于页面生命周期，切换页面不会中断恢复检测。
     */
    async function restart(scope)
    {
        const isSystem = scope === "system";
        const label = isSystem ? "Linux 整机" : "LinkG 全部服务";
        const expectedAction = isSystem ? "reboot_system" : "restart_services";
        const timeout = isSystem ? SYSTEM_WAIT_MS : SERVICE_WAIT_MS;
        let oldInstance;
        let requestUncertain = false;
        let deadline;

        if ((!isSystem && scope !== "services") || restartState.busy) { return false; }

        publishRestartState({
            busy: true,
            connected: false,
            scope: scope,
            phase: "checking",
            message: "正在检查设备连接…",
            kind: "info"
        });

        try
        {
            const result = await LinkGDeviceApi.get();
            if (!result.data || typeof result.data.instance !== "string" || !result.data.instance)
            {
                throw new Error("设备返回的服务实例无效");
            }
            oldInstance = result.data.instance;
        }
        catch (error)
        {
            publishRestartState({
                busy: false,
                connected: false,
                scope: null,
                phase: "idle",
                message: "连接设备失败：" + error.message,
                kind: "error"
            });
            return false;
        }

        publishRestartState({
            busy: true,
            connected: true,
            phase: "confirming",
            message: "",
            kind: ""
        });

        if (isSystem && !window.confirm("确定要重启" + label + "吗？\n业务与管理连接会暂时中断。"))
        {
            publishRestartState({
                busy: false,
                connected: true,
                scope: null,
                phase: "idle",
                message: "",
                kind: ""
            });
            return false;
        }

        publishRestartState({
            busy: true,
            connected: true,
            phase: "requesting",
            message: "正在请求重启" + label + "…",
            kind: "warning"
        });

        try
        {
            const result = await window.LinkGSystemApi.reboot(scope);
            if (!result.data || result.data.accepted !== true || result.data.action !== expectedAction)
            {
                throw new Error("设备未确认接受重启请求");
            }
        }
        catch (error)
        {
            if (error.confirmed)
            {
                publishRestartState({
                    busy: false,
                    connected: true,
                    scope: null,
                    phase: "idle",
                    message: "重启请求被拒绝：" + error.message,
                    kind: "error"
                });
                return false;
            }
            requestUncertain = true;
        }

        publishRestartState({
            busy: true,
            connected: false,
            phase: "waiting",
            message: requestUncertain ?
                "请求连接中断，正在确认重启结果…" :
                "已发出重启请求，正在等待设备重新连接；请勿重复操作。",
            kind: "warning"
        });

        deadline = Date.now() + timeout;
        while (Date.now() < deadline)
        {
            await wait(RECONNECT_INTERVAL_MS);
            try
            {
                const result = await LinkGDeviceApi.get();
                if (result.data && typeof result.data.instance === "string" &&
                    result.data.instance && result.data.instance !== oldInstance)
                {
                    publishRestartState({
                        busy: false,
                        connected: true,
                        scope: null,
                        phase: "idle",
                        message: isSystem ?
                            "检测到整机重启后的新 LinkG 实例，管理连接已恢复。" :
                            "检测到 LinkG 服务已重新启动，管理连接已恢复。",
                        kind: "success"
                    });
                    return true;
                }
            }
            catch (ignored)
            {
                // 重启期间管理接口暂时不可达属于正常现象。
            }
        }

        publishRestartState({
            busy: false,
            connected: false,
            scope: null,
            phase: "idle",
            message: "未能在预期时间内确认重启完成。请检查设备连接状态后手动刷新。",
            kind: "warning"
        });
        return false;
    }

    window.LinkGSystemApi = {
        reboot: function (scope) {
            return LinkGHttp.request(1023, {confirm: true, scope: scope});
        },
        factoryReset: function () {
            return LinkGHttp.request(1024, {confirm: true});
        },
        restart: restart,
        getRestartState: getRestartState,
        subscribeRestart: subscribeRestart
    };
})();
