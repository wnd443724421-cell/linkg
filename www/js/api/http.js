(function () {
    "use strict";

    const LINKG_HTTP_URL = "/cgi-bin/cmain";
    const LINKG_HTTP_TIMEOUT_MS = 5000;

    /**
     * 兼容旧设备的顶层提示。配置、热点名称和升级阶段等 data 字段保持原样。
     */
    function formatDeviceMessage(message)
    {
        return message
            .replace(/wi[\s\-‐‑‒–—−﹣－]*fi\s*(模块|路径|链路|(?=配置|正在|重启|通信|尚未|服务|信息|状态|恢复|扫描))/gi, function (match, kind) {
                if (kind === "模块") { return "无线模块"; }
                return kind ? "直连链路" : "无线直连";
            })
            .replace("中断无线直连通信", "中断本机无线直连通信")
            .replace("请求无线直连重启失败", "请求重启无线直连失败")
            .replace("蜂窝路径", "蜂窝链路")
            .replace(/^更新Network\s*(无线直连|蜂窝网络)配置失败$/, "更新网络服务的$1配置失败");
    }

    /**
     * 向LinkG后台发送JSON请求。
     *
     * @param {number} cmd 命令编号。
     * @param {object|null} param 可选请求参数。
     * @returns {Promise<object>} LinkG完整JSON响应。
     */
    async function request(cmd, param, options)
    {
        const requestBody = {
            cmd: cmd
        };

        let controller;
        let timeoutId;
        let httpResponse;
        let responseText;
        let responseJson;

        if (!Number.isInteger(cmd) || cmd <= 0)
        {
            throw new Error("无效的请求命令");
        }

        if (param !== undefined && param !== null)
        {
            requestBody.param = param;
        }

        controller = new AbortController();
        const signal = options && options.signal;
        const abort = function () { controller.abort(); };
        if (signal)
        {
            if (signal.aborted) { controller.abort(); }
            else { signal.addEventListener("abort", abort, {once: true}); }
        }

        timeoutId = setTimeout(function () {
            controller.abort();
        }, LINKG_HTTP_TIMEOUT_MS);

        try
        {
            httpResponse = await fetch(LINKG_HTTP_URL, {
                method: "POST",
                headers: {
                    "Content-Type": "application/json"
                },
                body: JSON.stringify(requestBody),
                cache: "no-store",
                signal: controller.signal
            });
            responseText = await httpResponse.text();
        }
        catch (error)
        {
            if (error.name === "AbortError")
            {
                throw new Error("请求超时");
            }

            throw new Error("无法连接设备");
        }
        finally
        {
            clearTimeout(timeoutId);
            if (signal) { signal.removeEventListener("abort", abort); }
        }

        if (!httpResponse.ok)
        {
            throw new Error("HTTP请求失败：" + httpResponse.status);
        }

        if (responseText.length === 0)
        {
            throw new Error("设备返回空响应");
        }

        try
        {
            responseJson = JSON.parse(responseText);
        }
        catch (error)
        {
            throw new Error("设备返回的数据格式无效");
        }

        if (!Number.isInteger(responseJson.cmd))
        {
            throw new Error("设备响应缺少有效cmd");
        }

        if (responseJson.cmd !== cmd)
        {
            throw new Error("设备响应cmd不匹配");
        }

        if (responseJson.code !== "ok" && responseJson.code !== "error")
        {
            throw new Error("设备响应缺少有效code");
        }

        if (typeof responseJson.msg === "string")
        {
            responseJson.msg = formatDeviceMessage(responseJson.msg);
        }

        if (responseJson.code === "error")
        {
            const error = new Error(responseJson.msg || "设备处理请求失败");

            error.confirmed = true;
            throw error;
        }

        return responseJson;
    }

    window.LinkGHttp = {
        request: request
    };
})();
