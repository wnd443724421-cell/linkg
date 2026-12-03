(function () {
    "use strict";

    let root = null;
    let generation = 0;
    let refreshBusy = false;
    let connected = false;
    let unsubscribeRestart = null;

    function field(name) { return root.querySelector("#systemReboot" + name); }
    function valid(serial) { return root !== null && generation === serial; }

    function status(message, kind)
    {
        const element = field("Status");
        element.textContent = message;
        element.classList.toggle("is-error", kind === "error");
        element.classList.toggle("is-success", kind === "success");
        element.classList.toggle("is-warning", kind === "warning");
    }

    function controls()
    {
        if (!root) { return; }
        const restarting = LinkGSystemApi.getRestartState().busy;
        field("Services").disabled = refreshBusy || restarting || !connected;
        field("System").disabled   = refreshBusy || restarting || !connected;
        field("Reload").disabled   = refreshBusy || restarting;
    }

    function renderRestartState(state)
    {
        if (!root) { return; }
        if (typeof state.connected === "boolean") { connected = state.connected; }
        if (state.message) { status(state.message, state.kind); }
        else if (!state.busy && connected) { status("设备已连接，可选择重启 LinkG 服务或整机。"); }
        controls();
    }

    async function refresh()
    {
        if (refreshBusy || LinkGSystemApi.getRestartState().busy) { return; }
        const serial = generation;
        refreshBusy = true;
        controls();
        status("正在查询 LinkG 运行状态…");
        try
        {
            const result = await LinkGDeviceApi.get();
            if (!valid(serial)) { return; }
            if (!result.data || typeof result.data.instance !== "string" || !result.data.instance)
            {
                throw new Error("设备返回的服务实例无效");
            }
            connected = true;
            if (!LinkGSystemApi.getRestartState().busy)
            {
                status("设备已连接，可选择重启 LinkG 服务或整机。");
            }
        }
        catch (error)
        {
            if (!valid(serial)) { return; }
            connected = false;
            if (!LinkGSystemApi.getRestartState().busy)
            {
                status("连接设备失败：" + error.message, "error");
            }
        }
        finally
        {
            if (valid(serial)) { refreshBusy = false; controls(); }
        }
    }

    function restart(scope)
    {
        if (!refreshBusy && connected) { LinkGSystemApi.restart(scope); }
    }

    window.LinkGPages = window.LinkGPages || {};
    window.LinkGPages["system/reboot"] = {
        mount: function () {
            root = document.getElementById("systemReboot");
            if (!root) { return; }
            generation++;
            refreshBusy = false;
            connected = false;
            unsubscribeRestart = LinkGSystemApi.subscribeRestart(renderRestartState);
            field("Services").addEventListener("click", function () { restart("services"); });
            field("System").addEventListener("click", function () { restart("system"); });
            field("Reload").addEventListener("click", refresh);
            controls();
            refresh();
        },
        unmount: function () {
            generation++;
            if (unsubscribeRestart != null) { unsubscribeRestart(); }
            unsubscribeRestart = null;
            root = null;
            refreshBusy = false;
            connected = false;
        }
    };
})();
