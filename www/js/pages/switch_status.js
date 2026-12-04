(function () {
    "use strict";

    const LINKG_SWITCH_STATUS_REFRESH_INTERVAL_MS = 1000;
    const TRAFFIC_CLASSES = [
        { key: "realtime", label: "实时业务", probeId: "ProbeRealtime" },
        { key: "video", label: "视频业务", probeId: "ProbeVideo" },
        { key: "data", label: "普通数据", probeId: "ProbeData" }
    ];

    let refreshTimer = null;
    let activeRequestSession = null;
    let sessionSerial = 0;
    let mounted = false;

    function setText(id, value)
    {
        const element = document.getElementById(id);
        const text = String(value);

        if (element != null && element.textContent !== text)
        {
            element.textContent = text;
        }
    }

    function showRoleSection(role)
    {
        const summary = document.getElementById("switchStatusSummary");
        const staSection = document.getElementById("switchStatusStaSection");
        const apSection = document.getElementById("switchStatusApSection");
        const policyPanel = document.getElementById("switchPolicyPanel");
        policyPanel.hidden = role !== "sta";
        if (role === "sta") { LinkGSwitchPolicyPanel.mount(); }
        else { LinkGSwitchPolicyPanel.unmount(); }


        if (summary != null)
        {
            summary.hidden = role !== "sta" && role !== "ap";
        }

        if (staSection != null)
        {
            staSection.hidden = role !== "sta";
        }

        if (apSection != null)
        {
            apSection.hidden = role !== "ap";
        }
    }

    function setPeerSummary(text)
    {
        const peer = document.getElementById("switchStatusPeerSummary");

        setText("switchStatusPeerSummary", text);
        peer.hidden = text === "";
    }

    function setRefreshState(text, state, busy)
    {
        const indicator = document.getElementById("switchStatusRefreshIndicator");
        const button = document.getElementById("switchStatusRefreshButton");

        setText("switchStatusRefreshText", text);

        if (indicator != null)
        {
            indicator.classList.remove("is-online", "is-warning", "is-offline");

            if (state)
            {
                indicator.classList.add(state);
            }
        }

        if (button != null)
        {
            button.disabled = busy === true;
        }
    }

    function isNonNegativeNumber(value)
    {
        return Number.isFinite(value) && value >= 0;
    }

    /**
     * 格式化比特率。
     */
    function formatBitRate(bitsPerSecond)
    {
        if (!isNonNegativeNumber(bitsPerSecond))
        {
            return "--";
        }

        if (bitsPerSecond >= 1000000000)
        {
            return (bitsPerSecond / 1000000000).toFixed(2) + " Gbit/s";
        }

        if (bitsPerSecond >= 1000000)
        {
            return (bitsPerSecond / 1000000).toFixed(2) + " Mbit/s";
        }

        if (bitsPerSecond >= 1000)
        {
            return (bitsPerSecond / 1000).toFixed(1) + " Kbit/s";
        }

        return Math.floor(bitsPerSecond) + " bit/s";
    }

    /**
     * 格式化Probe往返时延。
     */
    function formatRtt(rttUs)
    {
        if (!isNonNegativeNumber(rttUs))
        {
            return "--";
        }

        if (rttUs < 1000)
        {
            return Math.floor(rttUs) + " µs";
        }

        if (rttUs < 1000000)
        {
            return (rttUs / 1000).toFixed(rttUs < 10000 ? 2 : 1) + " ms";
        }

        return (rttUs / 1000000).toFixed(2) + " 秒";
    }

    /**
     * 格式化千分比丢包率。
     */
    function formatLoss(lossPermille)
    {
        if (!isNonNegativeNumber(lossPermille))
        {
            return "--";
        }

        return (lossPermille / 10).toFixed(1) + "%";
    }

    /**
     * 格式化本地刷新时间。
     */
    function formatRefreshTime(date)
    {
        return String(date.getHours()).padStart(2, "0") + ":" +
            String(date.getMinutes()).padStart(2, "0") + ":" +
            String(date.getSeconds()).padStart(2, "0") + " 更新";
    }

    /**
     * 按接入方式汇总当前发送计划。单链路的备用路径不承载业务。
     */
    function summarizePlan(plan)
    {
        const services = { wifi: [], cellular: [] };
        let complete = true;

        for (const traffic of TRAFFIC_CLASSES)
        {
            const current = plan != null && plan.valid === true && plan.classes != null ? plan.classes[traffic.key] : null;

            if (current == null || current.valid !== true)
            {
                complete = false;
                continue;
            }

            if (current.mode === "none")
            {
                continue;
            }

            const primary = current.primary;
            const secondary = current.secondary;
            if (primary == null || primary.configured !== true ||
                (primary.access !== "wifi" && primary.access !== "cellular") ||
                (current.mode !== "single" && current.mode !== "redundant"))
            {
                complete = false;
                continue;
            }

            const redundant = current.mode === "redundant" &&
                secondary != null && secondary.configured === true &&
                secondary.link_id !== primary.link_id &&
                (secondary.access === "wifi" || secondary.access === "cellular");

            const service = { label: traffic.label, redundant: redundant };
            services[primary.access].push(service);

            if (redundant && secondary.access !== primary.access)
            {
                services[secondary.access].push(service);
            }
        }

        return { services: services, complete: complete };
    }

    function renderServices(container, plan, access)
    {
        const fragment = document.createDocumentFragment();
        const services = plan.services[access];

        if (services.length === 0)
        {
            const empty = document.createElement("span");
            empty.className = "switch-status-service-empty";
            empty.textContent = plan.complete ? "暂无承载业务" : "暂无业务分配";
            fragment.appendChild(empty);
        }

        for (const service of services)
        {
            const tag = document.createElement("span");
            tag.className = "switch-status-service";
            tag.textContent = service.label;

            if (service.redundant)
            {
                tag.classList.add("is-redundant");
                tag.textContent += " · 冗余";
            }

            fragment.appendChild(tag);
        }

        container.replaceChildren(fragment);
    }

    function renderLinkBadge(badge, valid, available)
    {
        badge.textContent = valid ? (available ? "可用" : "不可用") : "待观测";
        badge.classList.toggle("is-online", valid && available);
        badge.classList.toggle("is-offline", valid && !available);
    }

    function renderLoss(element, loss)
    {
        const valid = loss != null && loss.valid === true && isNonNegativeNumber(loss.loss_permille);
        element.textContent = valid ? formatLoss(loss.loss_permille) : "0.0%";
        element.title = valid && Number.isInteger(loss.sample_packets) ?
            "约 250 ms 统计窗口 · " + loss.sample_packets + " 包" : "";

        return valid;
    }

    function renderLinkProbes(prefix, probes)
    {
        const results = new Map();
        let hasResult = false;

        if (Array.isArray(probes))
        {
            for (const probe of probes)
            {
                if (probe != null && probe.valid === true)
                {
                    results.set(probe.class, probe);
                }
            }
        }

        for (const traffic of TRAFFIC_CLASSES)
        {
            const probe = results.get(traffic.key);
            const reachable = probe != null && probe.reachable === true;
            const state = document.getElementById(prefix + traffic.probeId + "State");

            hasResult = hasResult || probe != null;
            state.textContent = probe == null ? "--" : (reachable ? "可达" : "不可达");
            state.classList.toggle("switch-status-path-online", reachable);
            state.classList.toggle("switch-status-path-offline", probe != null && !reachable);
            setText(prefix + traffic.probeId + "Rtt", reachable ? formatRtt(probe.rtt_us) : "--");
        }

        return hasResult;
    }

    function renderLinkDetails(prefix, link, signal)
    {
        const signalValid = Number.isFinite(signal);
        const traffic = link.traffic;
        const trafficValid = traffic != null && traffic.valid === true &&
            (isNonNegativeNumber(traffic.tx_bps) || isNonNegativeNumber(traffic.rx_bps));

        setText(prefix + "Signal", signalValid ? signal + " dBm" : "--");
        setText(prefix + "TrafficTxRate", trafficValid ? formatBitRate(traffic.tx_bps) : "--");
        setText(prefix + "TrafficRxRate", trafficValid ? formatBitRate(traffic.rx_bps) : "--");
        const uplinkValid = renderLoss(document.getElementById(prefix + "UplinkLoss"), link.uplink_loss);
        const downlinkValid = renderLoss(document.getElementById(prefix + "DownlinkLoss"), link.downlink_loss);
        const hasMetrics = signalValid || trafficValid || uplinkValid || downlinkValid;
        const hasProbes = renderLinkProbes(prefix, link.probes);

        document.getElementById(prefix + "Metrics").hidden = !hasMetrics;
        document.getElementById(prefix + "Probes").hidden = !hasProbes;
        document.getElementById(prefix + "Details").hidden = !hasMetrics && !hasProbes;
    }

    function renderSta(sta)
    {
        if (sta == null || typeof sta.peer_present !== "boolean" || sta.wifi == null || sta.cellular == null)
        {
            throw new Error("STA 切换状态数据无效");
        }

        const wifi = sta.wifi;
        const cellular = sta.cellular;
        const plan = summarizePlan(sta.peer_present ? sta.plan : null);
        const wifiValid = sta.observation_valid === true;
        const cellularValid = cellular.status_valid === true;
        const wifiAvailable = wifi.available === true;
        const cellularAvailable = cellular.available === true;
        const rssi = wifi.radio_valid === true && wifi.statistics_valid === true ? wifi.rssi_dbm : null;
        let overall = "等待连接 AP";

        if (sta.peer_present)
        {
            if (!wifiValid)
            {
                overall = "等待链路观测";
            }
            else if (!wifiAvailable && !(cellularValid && cellularAvailable))
            {
                overall = "无可用链路";
            }
            else if (plan.services.wifi.length === 0 && plan.services.cellular.length === 0)
            {
                overall = "等待业务分配";
            }
            else
            {
                overall = "已连接";
            }
        }

        setText("switchStatusOverall", overall);
        setPeerSummary(sta.peer_present && Number.isInteger(sta.peer_node_id) ? "AP 节点 " + sta.peer_node_id : "");

        renderLinkBadge(document.getElementById("switchStatusStaWifiBadge"), wifiValid, wifiAvailable);
        renderLinkBadge(document.getElementById("switchStatusStaCellularBadge"), cellularValid, cellularAvailable);
        renderServices(document.getElementById("switchStatusStaWifiServices"), plan, "wifi");
        renderServices(document.getElementById("switchStatusStaCellularServices"), plan, "cellular");
        renderLinkDetails("switchStatusWifi", wifi, rssi);
        renderLinkDetails("switchStatusCellular", cellular, cellular.rsrp_dbm);
    }

    function appendPeerLink(row, plan, access, valid, available)
    {
        const cell = row.insertCell();
        const badge = document.createElement("span");
        const services = document.createElement("div");

        badge.className = "switch-status-badge";
        services.className = "switch-status-services";
        renderLinkBadge(badge, valid, available);
        renderServices(services, plan, access);
        cell.append(badge, services);

        return cell;
    }

    function renderAp(ap)
    {
        if (ap == null || !Number.isInteger(ap.peer_count) || !Array.isArray(ap.peers))
        {
            throw new Error("AP 切换状态数据无效");
        }

        const body = document.getElementById("switchStatusApPeersBody");
        const fragment = document.createDocumentFragment();

        setText("switchStatusOverall", ap.peer_count > 0 ? "已连接" : "等待 STA 接入");
        setPeerSummary(ap.peer_count > 0 ? ap.peer_count + " 个 STA" : "");

        if (ap.peers.length === 0)
        {
            const row = document.createElement("tr");
            const cell = row.insertCell();

            cell.colSpan = 3;
            cell.className = "switch-status-table-empty";
            cell.textContent = "暂无直连 STA";
            fragment.appendChild(row);
        }

        for (const peer of ap.peers)
        {
            const row = document.createElement("tr");
            const node = document.createElement("th");
            const plan = summarizePlan(peer.plan);
            const valid = peer.path_status_valid === true;
            const loss = peer.wifi_uplink_loss;

            node.scope = "row";
            node.textContent = Number.isInteger(peer.node_id) ? peer.node_id : "--";
            row.appendChild(node);

            const wifi = appendPeerLink(row, plan, "wifi", valid, peer.wifi_path_available === true);
            appendPeerLink(row, plan, "cellular", valid, peer.cellular_path_available === true);

            if (loss != null && loss.valid === true)
            {
                const metric = document.createElement("div");
                const value = document.createElement("span");

                metric.className = "switch-status-peer-loss";
                metric.append("上行丢包率 ", value);
                renderLoss(value, loss);
                wifi.appendChild(metric);
            }

            fragment.appendChild(row);
        }

        body.replaceChildren(fragment);
    }

    function renderStatus(data)
    {
        if (data == null || (data.role !== "sta" && data.role !== "ap"))
        {
            throw new Error("切换状态响应数据无效");
        }

        if (data.role === "sta")
        {
            renderSta(data.sta);
        }
        else
        {
            renderAp(data.ap);
        }

        setText("switchStatusRole", data.role === "sta" ? "STA" : "AP");
        showRoleSection(data.role);
    }

    /****************************** 页面刷新 ******************************/

    /**
     * 安排下一次自动刷新。
     */
    function scheduleRefresh(session)
    {
        if (!mounted || session !== sessionSerial)
        {
            return;
        }

        if (refreshTimer != null)
        {
            clearTimeout(refreshTimer);
        }

        refreshTimer = setTimeout(function () {
            refreshTimer = null;
            refresh(session);
        }, LINKG_SWITCH_STATUS_REFRESH_INTERVAL_MS);
    }

    /**
     * 刷新Switch状态页面。
     */
    async function refresh(session)
    {
        let response;

        if (!mounted || session !== sessionSerial || activeRequestSession === session)
        {
            return;
        }

        activeRequestSession = session;
        setRefreshState("正在读取状态…", "is-warning", true);

        try
        {
            response = await LinkGSwitchStatusApi.get();

            if (!mounted || session !== sessionSerial)
            {
                return;
            }

            if (response.data == null)
            {
                throw new Error("切换状态响应缺少data");
            }

            renderStatus(response.data);
            setRefreshState(formatRefreshTime(new Date()), "is-online", false);
        }
        catch (error)
        {
            if (mounted && session === sessionSerial)
            {
                setRefreshState("读取失败，正在重试", "is-offline", false);
                console.warn("Switch状态刷新失败:", error.message);
            }
        }
        finally
        {
            if (activeRequestSession === session)
            {
                activeRequestSession = null;
            }

            scheduleRefresh(session);
        }
    }

    /**
     * 处理手动刷新。
     */
    function handleRefreshClick()
    {
        if (!mounted)
        {
            return;
        }

        if (refreshTimer != null)
        {
            clearTimeout(refreshTimer);
            refreshTimer = null;
        }

        LinkGSwitchPolicyPanel.refresh();
        refresh(sessionSerial);
    }

    /****************************** 页面生命周期 ******************************/

    /**
     * 进入切换状态页面。
     */
    function mount()
    {
        const button = document.getElementById("switchStatusRefreshButton");

        if (mounted)
        {
            return;
        }

        mounted = true;
        sessionSerial++;
        activeRequestSession = null;

        if (button != null)
        {
            button.addEventListener("click", handleRefreshClick);
        }

        showRoleSection("");
        refresh(sessionSerial);
    }

    /**
     * 离开切换状态页面。
     */
    function unmount()
    {
        const button = document.getElementById("switchStatusRefreshButton");
        LinkGSwitchPolicyPanel.unmount();

        mounted = false;
        sessionSerial++;
        activeRequestSession = null;

        if (refreshTimer != null)
        {
            clearTimeout(refreshTimer);
            refreshTimer = null;
        }

        if (button != null)
        {
            button.removeEventListener("click", handleRefreshClick);
        }
    }

    /****************************** 模块导出 ******************************/

    window.LinkGPages = window.LinkGPages || {};

    window.LinkGPages["switch/status"] = {
        mount: mount,
        unmount: unmount
    };
})();
