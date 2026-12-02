(function () {
    "use strict";

    /****************************** 页面状态 ******************************/

    const LINKG_DEVICE_RESTART_WAIT_MS = 75000;
    const LINKG_DEVICE_RESTART_POLL_MS = 1500;

    let root = null;
    let state = null;
    let busy = false;
    let connected = false;
    let generation = 0;
    let timer = null;

    /****************************** 页面辅助 ******************************/

    function field(name)
    {
        return root.querySelector("#deviceBasic" + name);
    }

    function text(name, value)
    {
        field(name).textContent = String(value);
    }

    function status(message, kind)
    {
        const element = field("Status");
        element.textContent = message;
        element.hidden = message.length === 0;
        element.classList.toggle("is-warning", kind === "warning");
        element.classList.toggle("is-error", kind === "error");
        element.classList.toggle("is-success", kind === "success");
    }

    function roleName(role)
    {
        if (role === "ap") { return "AP · 管理节点"; }
        if (role === "sta") { return "STA · 接入节点"; }
        return "未知";
    }

    function validate(next)
    {
        const validRole = function (role) { return role === "ap" || role === "sta"; };
        const validState = function (value) { return value === "valid" || value === "missing" || value === "error"; };
        const device = next && next.device;

        if (!device || !validRole(next.running_role) || !validRole(next.saved_role) ||
            typeof next.instance !== "string" || next.instance.length === 0 ||
            typeof next.pending_restart !== "boolean" ||
            typeof next.persistence_confirmed !== "boolean" ||
            typeof next.restart_failed !== "boolean")
        {
            throw new Error("设备角色状态数据无效");
        }

        ["model", "software_version", "build_date", "wifi_hardware", "role"].forEach(function (key) {
            if (typeof device[key] !== "string") { throw new Error("设备信息字段无效：" + key); }
        });

        if (!validState(device.serial_state) || !validState(device.hardware_state))
        {
            throw new Error("设备出厂信息状态无效");
        }

        if ((device.serial_state === "valid" && typeof device.serial_number !== "string") ||
            (device.hardware_state === "valid" && typeof device.hardware_version !== "string"))
        {
            throw new Error("设备出厂信息内容无效");
        }

        if (device.role !== next.running_role || next.pending_restart !== (next.running_role !== next.saved_role))
        {
            throw new Error("设备运行角色状态不一致");
        }
    }

    function dirty()
    {
        return Boolean(state && field("Role").value !== state.saved_role);
    }

    function controls()
    {
        if (!root) { return; }

        field("Reload").disabled = busy;
        field("Role").disabled = busy || !connected || !state;
        field("Reset").hidden = !state || !dirty();
        field("Reset").disabled = busy || !state || !dirty();
        field("Save").disabled = busy || !connected || !state || (!dirty() && state.persistence_confirmed);
        field("Restart").hidden = !state || !state.pending_restart;
        field("Restart").disabled = busy || !connected || !state || !state.pending_restart || !state.persistence_confirmed || dirty();
    }

    function render(next, replaceForm)
    {
        validate(next);

        state = next;
        connected = true;

        const note = field("RoleNote");
        const noteKind = !next.persistence_confirmed ? "error" : next.pending_restart ? "warning" : "success";

        text("RunningRole", roleName(next.running_role));
        text("SavedRole", roleName(next.saved_role));
        text("RoleNote", !next.persistence_confirmed ? "配置异常" : next.pending_restart ? "待重启" : "已生效");
        note.classList.toggle("is-warning", noteKind === "warning");
        note.classList.toggle("is-error", noteKind === "error");
        note.classList.toggle("is-success", noteKind === "success");

        if (replaceForm) { field("Role").value = next.saved_role; }
        controls();
    }

    async function fetchState(replaceForm)
    {
        const serial = generation;
        const result = await LinkGDeviceApi.get();
        if (!root || serial !== generation) { return false; }
        render(result.data, replaceForm);
        return true;
    }

    /****************************** 配置读取 ******************************/

    async function load()
    {
        if (busy) { return; }
        if (dirty() && !window.confirm("放弃未保存的修改？")) { return; }

        const serial = generation;
        busy = true;
        controls();
        status("正在读取角色状态…");

        try
        {
            if (!await fetchState(true)) { return; }

            if (!state.persistence_confirmed)
            {
                status("配置状态异常", "error");
            }
            else if (state.restart_failed)
            {
                status("重启失败，请重试", "error");
            }
            else
            {
                status("");
            }
        }
        catch (error)
        {
            if (root && serial === generation)
            {
                connected = false;
                status("读取失败，请检查连接后刷新", "error");
            }
        }
        finally
        {
            if (root && serial === generation) { busy = false; controls(); }
        }
    }

    /****************************** 角色保存 ******************************/

    async function save()
    {
        if (busy || !connected || !state || (!dirty() && state.persistence_confirmed)) { return; }

        const role = field("Role").value;
        if (role !== "ap" && role !== "sta")
        {
            status("请选择有效的 AP 或 STA 角色。", "error");
            return;
        }

        const serial = generation;
        const request = {instance: state.instance, expected_role: state.saved_role, role: role};
        let offerRestart = false;

        busy = true;
        controls();
        status("保存中…");

        try
        {
            const result = await LinkGDeviceApi.setRole(request);
            if (!root || serial !== generation) { return; }

            if (!result.data || (result.data.apply !== "restart_required" && result.data.apply !== "none"))
            {
                throw new Error("设备返回的保存状态无效");
            }

            if (!await fetchState(true)) { return; }

            if (!state.persistence_confirmed)
            {
                status("配置状态异常", "error");
            }
            else if (state.saved_role !== role)
            {
                status("保存结果异常，请刷新确认", "error");
            }
            else if (state.pending_restart)
            {
                status("");
                offerRestart = true;
            }
            else
            {
                status("已保存", "success");
            }
        }
        catch (error)
        {
            if (!root || serial !== generation) { return; }
            const message = error.confirmed ? "保存失败" : "保存结果未知，请刷新确认";
            try { await fetchState(false); } catch (ignored) { connected = false; }
            if (root && serial === generation) { status(message, "error"); }
        }
        finally
        {
            if (root && serial === generation) { busy = false; controls(); }
        }

        if (offerRestart && root && serial === generation) { await restart(); }
    }

    /****************************** 确认重启 ******************************/

    async function restart()
    {
        if (busy || !connected || !state || !state.pending_restart || !state.persistence_confirmed || dirty()) { return; }

        const targetRole = state.saved_role;
        const oldInstance = state.instance;
        const message = "切换角色需要重启 LinkG 服务。\n" +
                        "当前：" + roleName(state.running_role) + "\n" +
                        "目标：" + roleName(targetRole) + "\n\n现在重启？";

        if (!window.confirm(message))
        {
            status("");
            return;
        }

        const serial = generation;
        busy = true;
        controls();
        status("正在重启…");

        try
        {
            const result = await LinkGDeviceApi.restart({instance: oldInstance, role: targetRole});
            if (!root || serial !== generation) { return; }

            if (!result.data || (result.data.apply !== "restarting" && result.data.apply !== "none"))
            {
                throw new Error("设备返回的重启状态无效");
            }

            if (result.data.apply === "none")
            {
                try
                {
                    if (await fetchState(true)) { status(""); }
                }
                catch (error)
                {
                    status("重启状态读取失败：" + error.message, "error");
                }
                busy = false;
                controls();
                return;
            }
        }
        catch (error)
        {
            if (!root || serial !== generation) { return; }
            if (error.confirmed)
            {
                busy = false;
                controls();
                status("重启失败，请重试", "error");
                return;
            }
            // HTTP应答丢失不代表没有重启，仍要查询服务实例。
        }
        if (!root || serial !== generation) { return; }
        status("等待设备重连…");

        const deadline = Date.now() + LINKG_DEVICE_RESTART_WAIT_MS;

        async function poll()
        {
            timer = null;
            if (!root || serial !== generation) { return; }

            try
            {
                const result = await LinkGDeviceApi.get();
                if (!root || serial !== generation) { return; }
                validate(result.data);

                if (result.data.instance !== oldInstance)
                {
                    render(result.data, true);
                    busy = false;
                    controls();

                    if (state.running_role === targetRole && state.saved_role === targetRole && !state.pending_restart && state.persistence_confirmed)
                    {
                        status("角色已生效", "success");
                    }
                    else
                    {
                        status("角色未生效，请检查配置", "error");
                    }
                    return;
                }

                if (result.data.restart_failed)
                {
                    render(result.data, true);
                    busy = false;
                    status("重启失败，请重试", "error");
                    controls();
                    return;
                }
            }
            catch (ignored)
            {
                // 重启期间Web服务暂时不可达属于预期，不据此判断重启失败。
            }

            if (Date.now() >= deadline)
            {
                busy = false;
                connected = false;
                status("重启超时，请检查设备", "error");
                controls();
                return;
            }

            timer = setTimeout(poll, LINKG_DEVICE_RESTART_POLL_MS);
        }

        timer = setTimeout(poll, LINKG_DEVICE_RESTART_POLL_MS);
    }

    /****************************** 页面生命周期 ******************************/

    window.LinkGPages = window.LinkGPages || {};
    window.LinkGPages["device/role"] = {
        mount: function () {
            root = document.querySelector(".device-basic-page");
            if (!root) { return; }

            generation++;
            state = null;
            busy = false;
            connected = false;
            clearTimeout(timer);
            timer = null;

            field("Reload").addEventListener("click", load);
            field("Save").addEventListener("click", save);
            field("Restart").addEventListener("click", restart);
            field("Reset").addEventListener("click", function () {
                if (!state) { return; }
                field("Role").value = state.saved_role;
                controls();
                status("");
            });
            field("Role").addEventListener("change", function () {
                controls();
                status(dirty() ? "未保存" : "", dirty() ? "warning" : null);
            });

            controls();
            load();
        },
        unmount: function () {
            generation++;
            clearTimeout(timer);
            timer = null;
            root = null;
            state = null;
            busy = false;
            connected = false;
        }
    };
})();
