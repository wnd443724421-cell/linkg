(function () {
    "use strict";

    let root = null;
    let data = null;
    let busy = false;
    let connected = false;
    let generation = 0;
    let timer = null;

    function field(name) { return root.querySelector("#networkBasic" + name); }
    function handleHelpOutsideClick(event)
    {
        if (!root) { return; }

        root.querySelectorAll(".network-basic-help[open]").forEach(function (help) {
            if (!help.contains(event.target)) { help.open = false; }
        });
    }
    function handleAccessChoiceClick(event)
    {
        const choice = event.currentTarget;
        const input = choice.querySelector("input[name=networkBasicAccessMode]");

        if (!choice || !input || input.disabled || event.target === input || input.checked ||
            event.target.closest("label") || event.target.closest(".network-basic-help"))
        {
            return;
        }

        input.checked = true;
        input.dispatchEvent(new Event("input", {bubbles: true}));
        input.dispatchEvent(new Event("change", {bubbles: true}));
    }
    function text(name, value) { field(name).textContent = value; }
    function status(message, error)
    {
        text("Status", message);
        field("Status").classList.toggle("is-error", Boolean(error));
    }
    function configOnly(config)
    {
        return {
            role: config.role,
            node_id: config.node_id,
            virtual_network: config.virtual_network,
            ethernet_ip: config.ethernet_ip,
            mode: config.mode,
            direct_snat_enabled: config.direct_snat_enabled,
            dhcp: {enabled: config.dhcp.enabled, default_gateway: config.dhcp.default_gateway}
        };
    }
    function equal(left, right)
    {
        return JSON.stringify(configOnly(left)) === JSON.stringify(configOnly(right));
    }
    function octet(value)
    {
        if (!/^\d{1,3}$/.test(value) || Number(value) > 255)
        {
            throw new Error("IPv4 每段必须为 0–255 的整数");
        }
        return Number(value);
    }
    function ipv4(value)
    {
        const parts = value.split(".");
        if (parts.length !== 4) { throw new Error("请输入完整的 IPv4 地址"); }
        return parts.map(octet);
    }
    function validatePrivateNetwork(parts)
    {
        if (parts[0] === 10 || (parts[0] === 172 && parts[1] >= 16 && parts[1] <= 31) ||
            (parts[0] === 192 && parts[1] === 168))
        {
            return;
        }
        throw new Error("请填写 10.x.x.x、172.16.x.x 至 172.31.x.x，或 192.168.x.x 范围内的私有网段。");
    }
    function virtualPrefix(config)
    {
        return config.virtual_network.split(".").slice(0, 2).map(Number).concat(config.node_id);
    }
    function ethernetPrefix()
    {
        return [1, 2, 3].map(function (n) { return octet(field("EthernetOctet" + n).value); });
    }
    function ethernetHost()
    {
        const host = octet(field("EthernetOctet4").value);
        if (host < 1 || host > 254) { throw new Error("本机接口地址 的最后一段必须为 1–254。"); }
        return host;
    }
    function readNodeId()
    {
        const node = field("NodeId").value;
        if (!/^\d{1,3}$/.test(node) || Number(node) < 1 || Number(node) > 254)
        {
            throw new Error("节点编号必须为 1–254 的整数");
        }
        return Number(node);
    }
    function readVirtualForm()
    {
        const node = readNodeId();
        const virtual = [1, 2].map(function (n) { return octet(field("VirtualOctet" + n).value); }).concat([0, 0]);
        validatePrivateNetwork(virtual);
        return {node_id: node, virtual_network: virtual.join(".")};
    }
    function readForm()
    {
        const config = readVirtualForm();
        config.role = field("Role").value;
        if (config.role !== "ap" && config.role !== "sta") { throw new Error("请选择 AP 或 STA 角色"); }
        const direct = field("DirectMode").checked;
        const ethernet = (direct ? virtualPrefix(config) : ethernetPrefix()).concat(ethernetHost());
        validatePrivateNetwork(ethernet);
        if (!direct && ethernet.slice(0, 2).join(".") === config.virtual_network.split(".").slice(0, 2).join("."))
        {
            throw new Error("NAT 模式下，本机接口网段不能与组网地址前缀重叠，请修改网段或选择路由模式。");
        }
        config.ethernet_ip = ethernet.join(".");
        config.mode = direct ? "direct" : "nat";
        config.direct_snat_enabled = field("DirectSnatEnabled").checked;
        config.dhcp = {enabled: field("DhcpEnabled").checked, default_gateway: field("DefaultGateway").checked};
        return config;
    }
    function bindNumericInput()
    {
        const inputs = [field("NodeId")].concat(Array.from(root.querySelectorAll(
            "#networkBasicConfig input.network-basic-octet")));
        inputs.forEach(function (input) {
            function sanitize()
            {
                const value = input.value;
                const digits = value.replace(/[^0-9]/g, "");
                if (value === digits) { return false; }

                const start = value.slice(0, input.selectionStart).replace(/[^0-9]/g, "").length;
                const end = value.slice(0, input.selectionEnd).replace(/[^0-9]/g, "").length;
                input.value = digits;
                input.setSelectionRange(start, end);
                return true;
            }

            input.addEventListener("beforeinput", function (event) {
                if (!event.isComposing && typeof event.data === "string" && /[^0-9]/.test(event.data))
                {
                    event.preventDefault();
                }
            });
            input.addEventListener("paste", function (event) {
                // 拒绝混合字符粘贴，避免将完整 IP 地址误转换为单段数字。
                if (event.clipboardData && /[^0-9]/.test(event.clipboardData.getData("text/plain")))
                {
                    event.preventDefault();
                }
            });
            input.addEventListener("input", function (event) {
                if (!event.isComposing) { sanitize(); }
            });
            input.addEventListener("compositionend", function () {
                if (sanitize()) { input.dispatchEvent(new Event("input", {bubbles: true})); }
            });
        });
    }
    function bindOctetNavigation()
    {
        root.querySelectorAll("#networkBasicConfig .network-basic-address").forEach(function (group) {
            const inputs = Array.from(group.querySelectorAll("input.network-basic-octet"));

            function focusNext(index)
            {
                const next = inputs[index + 1];
                if (!next || next.disabled) { return; }
                next.focus();
                next.select();
            }

            group.addEventListener("input", function (event) {
                const input = event.target;
                const index = inputs.indexOf(input);
                if (index < 0 || event.isComposing || event.inputType !== "insertText") { return; }
                if (/^\d{3}$/.test(input.value) && Number(input.value) <= 255 && input.selectionEnd === input.value.length)
                {
                    focusNext(index);
                }
            });
            group.addEventListener("keydown", function (event) {
                const input = event.target;
                const index = inputs.indexOf(input);
                if (index < 0 || input.disabled || event.isComposing || event.altKey || event.metaKey || event.shiftKey) { return; }

                if (event.key === "Backspace" && event.ctrlKey)
                {
                    event.preventDefault();
                    const editable = inputs.filter(function (entry) { return !entry.disabled; });
                    editable.forEach(function (entry) { entry.value = ""; });
                    editable[0].focus();
                    editable[0].dispatchEvent(new Event("input", {bubbles: true}));
                    return;
                }
                if (event.ctrlKey) { return; }

                const atStart = input.selectionStart === 0 && input.selectionEnd === 0;
                const atEnd = input.selectionStart === input.value.length && input.selectionEnd === input.value.length;
                if ((event.key === "ArrowLeft" && atStart) || (event.key === "ArrowRight" && atEnd))
                {
                    const left = event.key === "ArrowLeft";
                    const neighbor = inputs[index + (left ? -1 : 1)];
                    if (!neighbor || neighbor.disabled) { return; }

                    event.preventDefault();
                    neighbor.focus();
                    const position = left ? neighbor.value.length : 0;
                    neighbor.setSelectionRange(position, position);
                    return;
                }

                if (event.key === ".")
                {
                    event.preventDefault();
                    if (/^\d{1,3}$/.test(input.value) && Number(input.value) <= 255 &&
                        atEnd)
                    {
                        focusNext(index);
                    }
                }
                else if (event.key === "Backspace" && index > 0 && atStart)
                {
                    event.preventDefault();
                    const previous = inputs[index - 1];
                    if (previous.disabled) { return; }
                    previous.value = previous.value.slice(0, -1);
                    previous.focus();
                    previous.setSelectionRange(previous.value.length, previous.value.length);
                    previous.dispatchEvent(new Event("input", {bubbles: true}));
                }
            });
        });
    }
    function writeForm(config)
    {
        const direct = config.mode === "direct";
        const virtual = config.virtual_network.split(".");
        const ethernet = config.ethernet_ip.split(".");
        field("Role").value = config.role;
        field("NodeId").value = config.node_id;
        virtual.slice(0, 2).forEach(function (part, index) {
            field("VirtualOctet" + (index + 1)).value = part;
        });
        ethernet.slice(0, 3).forEach(function (part, index) {
            field("EthernetOctet" + (index + 1)).value = direct ? "" : part;
        });
        field("EthernetOctet4").value = ethernet[3];
        field("IndependentMode").checked = !direct;
        field("DirectMode").checked = direct;
        field("DhcpEnabled").checked = config.dhcp.enabled;
        field("DefaultGateway").checked = config.dhcp.default_gateway;
        field("DirectSnatEnabled").checked = config.direct_snat_enabled;
        field("DirectSnatDisabled").checked = !config.direct_snat_enabled;
    }
    function dirty()
    {
        if (!data) { return false; }
        try { return !equal(readForm(), data.saved); }
        catch (error) { return true; }
    }
    function renderAddressPreview()
    {
        const direct = field("DirectMode").checked;
        const virtual = [1, 2].map(function (n) {
            try { return octet(field("VirtualOctet" + n).value); } catch (error) { return null; }
        });
        let node = null;
        let host = null;
        let ethernet = null;
        try { node = readNodeId(); } catch (error) { /* 节点编号尚未有效。 */ }
        try { host = ethernetHost(); } catch (error) { /* 主机编号尚未有效。 */ }

        if (virtual.every(function (part) { return part !== null; }))
        {
            try { validatePrivateNetwork(virtual); } catch (error) { virtual.fill(null); }
        }
        virtual.push(node);
        const virtualReady = virtual.every(function (part) { return part !== null; });
        if (direct)
        {
            ethernet = virtualReady ? virtual : null;
        }
        else
        {
            try {
                const prefix = ethernetPrefix();
                validatePrivateNetwork(prefix);
                ethernet = prefix;
            } catch (error) { /* 本机接口网段尚未有效。 */ }
        }

        const addressReady = virtualReady && host !== null;
        text("VirtualFixedOctet3", node ?? "—");
        text("VirtualFixedOctet4", host ?? "—");
        text("RouteExampleDevice", addressReady ? virtual.concat(host === 10 ? 11 : 10).join(".") : "—");
        text("RouteExampleGateway", addressReady ? virtual.concat(host).join(".") : "—");
        text("EthernetSubnet", ethernet === null ? "—" : ethernet.concat(0).join(".") + "/24");
        text("EthernetTag", direct ? "跟随组网" : "本机独立");
        text("EthernetModeHelp", direct ?
            "路由模式下，前三段由组网地址和节点编号自动确定，仅允许修改最后一段。" :
            "NAT 模式下，本机接口地址独立配置，组网地址自动根据主机号生成。");
        [1, 2, 3].forEach(function (n) {
            field("EthernetOctet" + n).hidden = direct;
            field("EthernetFixedOctet" + n).hidden = !direct;
            text("EthernetFixedOctet" + n, virtual[n - 1] ?? "—");
        });
        field("RemoteAccess").hidden = !direct;
    }
    function controls()
    {
        renderAddressPreview();
        let valid = true;
        try { readForm(); } catch (error) { valid = false; }
        root.querySelectorAll("#networkBasicConfig input, #networkBasicConfig select").forEach(function (input) {
            input.disabled = busy || !connected;
        });
        // DHCP 关闭时隐藏下发选项，保留选择供再次开启时使用。
        const dhcpEnabled = field("DhcpEnabled").checked;
        field("DefaultGatewayRow").hidden = !dhcpEnabled;
        field("DefaultGateway").disabled = busy || !connected || !dhcpEnabled;
        const directMode = field("DirectMode").checked;
        [1, 2, 3].forEach(function (n) {
            field("EthernetOctet" + n).disabled = busy || !connected || directMode;
        });
        field("DirectSnatEnabled").disabled = busy || !connected || !directMode;
        field("DirectSnatDisabled").disabled = busy || !connected || !directMode;
        field("SaveButton").disabled = busy || !connected || !valid || !dirty();
        field("ResetButton").disabled = busy || !data || !dirty();
        field("RestartButton").hidden = !data || (!data.pending_restart && data.runtime_confirmed);
        field("RestartButton").disabled = busy || !connected || !data || !data.persistence_confirmed || dirty();
        field("ReloadButton").disabled = busy;
        field("SaveButton").textContent = busy ? "请稍候…" : "保存配置";
    }
    function validateData(next)
    {
        [next && next.running, next && next.saved].forEach(function (config) {
            if (config && (config.role === undefined || config.mode === undefined))
            {
                throw new Error("设备程序与页面版本不一致，请更新 LinkG 主程序并重启服务");
            }
            if (!config || (config.role !== "ap" && config.role !== "sta") || !Number.isInteger(config.node_id) || config.node_id < 1 || config.node_id > 254 ||
                (config.mode !== "nat" && config.mode !== "direct") || typeof config.direct_snat_enabled !== "boolean" ||
                !config.dhcp || typeof config.dhcp.enabled !== "boolean" || typeof config.dhcp.default_gateway !== "boolean")
            {
                throw new Error("设备返回的基础网络配置无效");
            }
            [config.virtual_network, config.ethernet_network, config.virtual_ip, config.ethernet_ip].forEach(ipv4);
        });
        if (typeof next.instance !== "string" || typeof next.pending_restart !== "boolean" ||
            typeof next.runtime_confirmed !== "boolean" || typeof next.persistence_confirmed !== "boolean" || typeof next.restart_failed !== "boolean")
        {
            throw new Error("设备返回的运行状态无效");
        }
    }
    function render(next, replaceForm)
    {
        validateData(next);
        data = next;
        connected = true;
        text("CurrentRole", data.running.role === "ap" ? "AP · 中心节点" : "STA · 接入节点");
        text("CurrentNode", data.running.node_id);
        text("CurrentVirtual", data.running.virtual_ip);
        text("CurrentEthernet", data.running.ethernet_ip);
        const direct = data.running.mode === "direct";
        text("RuntimeNote", data.runtime_confirmed ? "当前运行配置 · " + (direct ?
            "路由模式 · " + (data.running.direct_snat_enabled ? "源地址转换已开启" : "源地址转换已关闭") : "NAT 模式") :
            "运行状态无法确认，请检查设备");
        text("SavedNote", !data.persistence_confirmed ? "持久配置状态无法确认，请重新保存" :
            data.pending_restart ? "已保存 · 尚待重启生效" : "已保存配置与运行配置一致");
        if (replaceForm) { writeForm(data.saved); }
        controls();
    }
    async function fetchState(replaceForm)
    {
        const serial = generation;
        const result = await LinkGNetworkBasicApi.get();
        if (!root || serial !== generation) { return false; }
        render(result.data, replaceForm);
        return true;
    }
    async function load()
    {
        if (busy) { return; }
        if (dirty() && !window.confirm("刷新将放弃尚未保存的修改，是否继续？")) { return; }
        const serial = generation;
        busy = true;
        controls();
        status("正在读取设备配置…");
        try
        {
            if (!await fetchState(true)) { return; }
            status(!data.persistence_confirmed ? "上次保存或恢复失败，磁盘配置状态无法确认。请修改后重新保存有效配置，再确认重启。" :
                data.restart_failed ? "重启请求失败，新配置尚未生效；请检查日志后重试。" :
                data.pending_restart ? "已保存的配置尚未生效，请确认后重启 LinkG 服务。" :
                data.runtime_confirmed ? "已读取设备当前配置。" : "DHCP 运行状态无法确认，请检查日志或重启服务。",
                !data.persistence_confirmed || data.restart_failed || !data.runtime_confirmed);
        }
        catch (error)
        {
            if (root && serial === generation)
            {
                connected = false;
                text("RuntimeNote", data ? "读取异常，显示上次读取信息" : "信息尚未读取");
                status("读取失败：" + error.message + "。请检查连接并点击刷新。", true);
            }
        }
        finally
        {
            if (root && serial === generation) { busy = false; controls(); }
        }
    }
    function changeNotice(before, after)
    {
        const notices = [];
        if (before.role !== after.role) { notices.push("设备角色将在服务重启后切换为 " + after.role.toUpperCase() + "。"); }
        if (before.ethernet_ip !== after.ethernet_ip)
        {
            notices.push("本机接口地址将在重启后改为 " + after.ethernet_ip + "。");
            if (before.ethernet_ip.split(".").slice(0, 3).join(".") !== after.ethernet_ip.split(".").slice(0, 3).join("."))
            {
                notices.push("本机接口网段已变更，接入设备需更新 IP 配置。");
            }
        }
        if (before.node_id !== after.node_id) { notices.push("节点编号将在服务重启后生效。"); }
        if (before.virtual_network !== after.virtual_network) { notices.push("组网地址前缀变更后，组网内设备需同步更新路由。"); }
        if (before.direct_snat_enabled !== after.direct_snat_enabled)
        {
            notices.push(after.direct_snat_enabled ? "源地址转换将在重启后开启，接入设备无需额外配置返回路由。" :
                "源地址转换将在重启后关闭。请确认已通过网关或静态路由配置返回远端网络的路径，否则可能无法远程访问。");
        }
        if (before.dhcp.enabled !== after.dhcp.enabled)
        {
            notices.push(after.dhcp.enabled ? "DHCP 服务开启后，接入设备需重新获取 IP。" : "DHCP 服务关闭后，接入设备需配置静态 IP。");
        }
        if (before.dhcp.default_gateway !== after.dhcp.default_gateway)
        {
            notices.push(after.dhcp.enabled ? "默认网关设置已变更，请让 DHCP 客户端重新获取配置。" : "默认网关设置已保存，DHCP 启用后生效。");
        }
        return notices.join(" ");
    }
    async function save()
    {
        if (busy || !connected) { return; }
        let draft;
        try { draft = readForm(); } catch (error) { status(error.message, true); return; }
        const before = data.saved;
        const serial = generation;
        busy = true;
        controls();
        status("正在保存配置…");
        try
        {
            const result = await LinkGNetworkBasicApi.set(draft);
            if (!root || serial !== generation) { return; }
            if (!await fetchState(true)) { return; }
            if (result.data.apply === "dynamic")
            {
                status("DHCP 配置已更新。已连接的设备可能需要重新获取网络配置才能生效。可以重新插拔网线，或在客户端手动更新 DHCP 租约。 " +
                    changeNotice(before, draft) + (data.pending_restart ? " 其他已保存网络配置仍待重启。" : ""));
            }
            else if (result.data.apply === "restart_required")
            {
                if (!data.pending_restart && data.runtime_confirmed)
                {
                    status("配置已保存，与当前运行配置一致，无需重启。");
                    return;
                }
                status("配置已保存，尚未生效，需要重启 LinkG 服务。 " + changeNotice(data.running, data.saved));
                busy = false;
                controls();
                await restart();
            }
            else { status("配置没有变化，未执行额外操作。"); }
        }
        catch (error)
        {
            if (!root || serial !== generation) { return; }
            const message = error.confirmed ? error.message : "保存结果无法确认：" + error.message + "。请刷新核对，勿重复提交。";
            try { await fetchState(false); } catch (ignored) { connected = false; }
            if (root && serial === generation) { status(message, true); }
        }
        finally
        {
            if (root && serial === generation && timer === null) { busy = false; controls(); }
        }
    }
    function managementLink(hostname)
    {
        const link = document.createElement("a");
        const url = new URL(window.location.href);
        url.hostname = hostname;
        url.hash = "/network/basic";
        link.href = url.href;
        link.textContent = " 通过新地址访问管理页面：" + url.hostname;
        link.target = "_blank";
        link.rel = "noopener noreferrer";
        field("Status").appendChild(link);
    }
    async function restart()
    {
        if (busy || !data || dirty() || !connected || !data.persistence_confirmed) { return; }
        if (!window.confirm("需要重启 LinkG 全部服务才能应用已保存配置，当前连接可能中断。\n" +
            changeNotice(data.running, data.saved) + "\n是否现在重启 LinkG 服务？")) { return; }
        const serial = generation;
        const oldInstance = data.instance;
        const target = JSON.parse(JSON.stringify(data.saved));
        const ethernetChanged = data.running.ethernet_ip !== target.ethernet_ip;
        const virtualChanged = data.running.virtual_ip !== target.virtual_ip;
        const hostname = window.location.hostname;
        const viaVirtual = hostname === data.running.virtual_ip && hostname !== data.running.ethernet_ip;
        const newHostname = viaVirtual ? target.virtual_ip : target.ethernet_ip;
        const reconnect = (ethernetChanged || virtualChanged) && hostname !== newHostname;
        busy = true;
        controls();
        status("正在请求重启 LinkG 服务…");
        try
        {
            const request = configOnly(target);
            request.instance = oldInstance;
            const result = await LinkGNetworkBasicApi.restart(request);
            if (!root || serial !== generation) { return; }
            if (result.data.apply === "none")
            {
                busy = false;
                status("运行配置已一致，无需重启。");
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
                status("重启未执行：" + error.message, true);
                controls();
                return;
            }
            // 响应丢失时不能断言未重启，继续核对服务实例和运行配置。
        }
        status("正在等待服务重新连接，新配置尚未确认生效。" +
            (reconnect ? " 请通过新的管理地址重新连接。" : ""));
        if (reconnect) { managementLink(newHostname); }
        const deadline = Date.now() + 75000;
        async function poll()
        {
            timer = null;
            if (!root || serial !== generation) { return; }
            try
            {
                const result = await LinkGNetworkBasicApi.get();
                if (!root || serial !== generation) { return; }
                validateData(result.data);
                if (result.data.restart_failed) { throw new Error("设备拒绝重启请求，请检查日志"); }
                if (result.data.instance !== oldInstance)
                {
                    render(result.data, true);
                    busy = false;
                    controls();
                    if (!data.pending_restart && data.runtime_confirmed && data.persistence_confirmed && equal(data.running, target))
                    {
                        status("已重新连接，确认新网络配置已经生效。");
                    }
                    else { status("服务已重新连接，但运行配置与本次保存不一致，未确认生效。请检查设备日志。", true); }
                    return;
                }
            }
            catch (error)
            {
                if (!root || serial !== generation) { return; }
                if (error.message.indexOf("拒绝重启") >= 0)
                {
                    busy = false;
                    status(error.message + "，新配置尚未生效。", true);
                    controls();
                    return;
                }
            }
            if (Date.now() >= deadline)
            {
                busy = false;
                connected = false;
                status("尚未确认重启成功。服务可能启动失败，或管理地址已改变；请检查客户端 IP、设备日志，并重新连接后刷新。", true);
                if (reconnect) { managementLink(newHostname); }
                controls();
                return;
            }
            timer = setTimeout(poll, 1500);
        }
        timer = setTimeout(poll, 1500);
    }
    window.LinkGPages = window.LinkGPages || {};
    window.LinkGPages["network/basic"] = {
        mount: function () {
            root = document.querySelector(".network-basic-page");
            if (!root) { return; }
            generation++;
            data = null;
            busy = false;
            connected = false;
            document.addEventListener("click", handleHelpOutsideClick);
            ["IndependentChoice", "DirectChoice"].forEach(function (name) {
                field(name).addEventListener("click", handleAccessChoiceClick);
            });
            field("ReloadButton").addEventListener("click", load);
            field("SaveButton").addEventListener("click", save);
            field("RestartButton").addEventListener("click", restart);
            field("ResetButton").addEventListener("click", function () { writeForm(data.saved); controls(); status("已还原为最近保存的配置。"); });
            bindNumericInput();
            bindOctetNavigation();
            field("Config").addEventListener("input", function () {
                controls();
                try { readForm(); status(dirty() ? "有尚未保存的修改。" : "配置未修改。"); }
                catch (error) { status(error.message, true); }
            });
            load();
        },
        unmount: function () {
            generation++;
            document.removeEventListener("click", handleHelpOutsideClick);
            if (root)
            {
                ["IndependentChoice", "DirectChoice"].forEach(function (name) {
                    field(name).removeEventListener("click", handleAccessChoiceClick);
                });
            }
            clearTimeout(timer);
            timer = null;
            root = null;
            data = null;
            busy = false;
        }
    };
})();
