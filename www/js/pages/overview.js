(function () {
    "use strict";

    /****************************** 常量 ******************************/

    const LINKG_OVERVIEW_REFRESH_INTERVAL_MS = 1000;

    /****************************** 运行状态 ******************************/

    const nodeTrafficSamples = new Map();

    let refreshTimer = null;
    let mounted = false;

    /****************************** 通用辅助 ******************************/

    /**
     * 将数字补齐为两位。
     */
    function padNumber(value)
    {
        return String(value).padStart(2, "0");
    }

    /**
     * 设置指定元素文本。
     */
    function setText(id, value)
    {
        const element = document.getElementById(id);
        const text = String(value);

        if (element != null && element.textContent !== text)
        {
            element.textContent = text;
        }
    }

    /**
     * 格式化LinkG程序运行时间。
     */
    function formatUptime(uptimeMs)
    {
        let totalSeconds;
        let days;
        let hours;
        let minutes;
        let seconds;
        let timeText;

        if (!Number.isFinite(uptimeMs) || uptimeMs < 0)
        {
            return "--";
        }

        totalSeconds = Math.floor(uptimeMs / 1000);

        days = Math.floor(totalSeconds / 86400);
        totalSeconds %= 86400;

        hours = Math.floor(totalSeconds / 3600);
        totalSeconds %= 3600;

        minutes = Math.floor(totalSeconds / 60);
        seconds = totalSeconds % 60;

        timeText = padNumber(hours) + ":" + padNumber(minutes) + ":" + padNumber(seconds);

        if (days > 0)
        {
            return days + "天 " + timeText;
        }

        return timeText;
    }

    /**
     * 格式化设备角色。
     */
    function formatRole(role)
    {
        if (role === "ap")
        {
            return "AP";
        }

        if (role === "sta")
        {
            return "STA";
        }

        return "--";
    }

    /****************************** Wi-Fi辅助 ******************************/

    /**
     * 格式化Wi-Fi工作模式。
     */
    function formatWifiWorkMode(wifi)
    {
        if (wifi == null)
        {
            return "--";
        }

        if (wifi.work_mode === "narrow")
        {
            if (wifi.narrow_mode === "adaptive")
            {
                return "窄带 · 自适应";
            }

            if (wifi.narrow_mode === "fixed")
            {
                if (Number.isInteger(wifi.rate_level))
                {
                    return "窄带 · 档位 " + wifi.rate_level;
                }

                return "窄带 · 固定";
            }

            return "窄带";
        }

        if (wifi.work_mode === "wide")
        {
            if (Number.isInteger(wifi.bandwidth_mhz) && wifi.bandwidth_mhz > 0)
            {
                return "宽带 · " + wifi.bandwidth_mhz + " MHz";
            }

            return "宽带";
        }

        return "--";
    }

    /****************************** 蜂窝网络辅助 ******************************/

    /**
     * 根据PLMN格式化运营商。
     */
    function formatCellularOperator(plmn)
    {
        const operators = {
            "46000": "中国移动",
            "46002": "中国移动",
            "46004": "中国移动",
            "46007": "中国移动",
            "46008": "中国移动",
            "46013": "中国移动",

            "46001": "中国联通",
            "46006": "中国联通",
            "46009": "中国联通",
            "46010": "中国联通",

            "46003": "中国电信",
            "46005": "中国电信",
            "46011": "中国电信",
            "46012": "中国电信",

            "46015": "中国广电"
        };

        if (typeof plmn !== "string" || plmn.length === 0)
        {
            return "--";
        }

        return operators[plmn] || "PLMN " + plmn;
    }

    /**
     * 格式化蜂窝网络类型。
     */
    function formatCellularNetworkType(networkType)
    {
        if (networkType === "lte")
        {
            return "4G LTE";
        }

        if (networkType === "5g_sa")
        {
            return "5G SA";
        }

        return "未连接";
    }

    /****************************** 组网节点辅助 ******************************/

    /**
     * 格式化组网节点关系。
     */
    function formatNodeRelation(node)
    {
        if (node.relation === "local")
        {
            return "本机";
        }

        if (node.relation === "direct")
        {
            return node.role === "ap" ? "直连 AP" : "直连";
        }

        if (node.relation === "via_ap")
        {
            return "AP 转发";
        }

        return "--";
    }

    /**
     * 将发送业务分配放到对应链路，单发模式只标记主链路。
     */
    function renderNodeLinkCell(cell, node, access)
    {
        cell.className = "overview-node-link";
        const plan = node.plan;
        const available = node[access === "wifi" ? "wifi_path" : "cellular_path"];
        const signature = JSON.stringify([node.relation, available, plan]);
        if (cell.dataset.linkSignature === signature) { return; }

        const fragment = document.createDocumentFragment();
        const state = document.createElement("span");
        state.className = "overview-link-state";
        if (node.relation !== "direct")
        {
            state.textContent = node.relation === "via_ap" ? "经 AP 中转" : "暂无链路信息";
        }
        else
        {
            state.textContent = available === true ? "可用" : "不可用";
            state.classList.add(available === true ? "is-available" : "is-unavailable");
        }
        fragment.appendChild(state);

        if (node.relation === "direct")
        {
            const tags = document.createElement("div");
            tags.className = "overview-link-services";
            tags.title = "本机发往该节点的业务分配";
            const services = [];
            let complete = plan != null && plan.valid === true && plan.classes != null;
            [["realtime", "实时"], ["video", "视频"], ["data", "数据"]].forEach(function (entry) {
                const current = complete ? plan.classes[entry[0]] : null;
                if (current == null)
                {
                    complete = false;
                    return;
                }
                if (current.mode !== "single" && current.mode !== "redundant" && current.mode !== "none")
                {
                    complete = false;
                    return;
                }
                const redundant = current.mode === "redundant" &&
                    (current.primary_link === "wifi" || current.primary_link === "cellular") &&
                    (current.secondary_link === "wifi" || current.secondary_link === "cellular") &&
                    current.primary_link !== current.secondary_link;
                if ((current.mode === "single" || current.mode === "redundant") &&
                    (current.primary_link === access || (redundant && current.secondary_link === access)))
                {
                    services.push({label: entry[1], redundant: redundant});
                }
            });
            const allSame = complete && services.length === 3 &&
                services.every(function (service) { return service.redundant === services[0].redundant; });
            const displayed = allSame ? [{label: "全部业务", redundant: services[0].redundant}] : services;
            displayed.forEach(function (service) {
                const tag = document.createElement("span");
                tag.className = "overview-service";
                tag.textContent = service.label + (service.redundant ? " · 冗余" : "");
                tags.appendChild(tag);
            });
            if (displayed.length === 0)
            {
                tags.textContent = complete ? "暂无承载业务" : "等待业务分配";
            }
            fragment.appendChild(tags);
        }

        cell.replaceChildren(fragment);
        cell.dataset.linkSignature = signature;
    }

    /**
     * 格式化当前用户业务流量速率。
     */
    function formatTrafficRate(bytesPerSecond)
    {
        if (!Number.isFinite(bytesPerSecond) || bytesPerSecond < 0)
        {
            return "--";
        }

        if (bytesPerSecond >= 1024 * 1024)
        {
            return (bytesPerSecond / (1024 * 1024)).toFixed(1) + " MB/s";
        }

        if (bytesPerSecond >= 1024)
        {
            return (bytesPerSecond / 1024).toFixed(1) + " KB/s";
        }

        return Math.round(bytesPerSecond) + " B/s";
    }

    /**
     * 根据累计Transport字节统计计算指定节点当前TX/RX速率。
     */
    function getNodeTrafficRate(node, nowMs)
    {
        const previous = nodeTrafficSamples.get(node.node_id);
        let txRate = null;
        let rxRate = null;
        let elapsedMs;

        if (node.relation !== "direct" || node.traffic == null)
        {
            return {
                tx: node.relation === "via_ap" ? "未单独统计" : "暂无数据",
                rx: node.relation === "via_ap" ? "未单独统计" : "暂无数据"
            };
        }

        if (previous != null &&
            Number.isFinite(previous.txBytes) &&
            Number.isFinite(previous.rxBytes) &&
            node.traffic.tx_bytes >= previous.txBytes &&
            node.traffic.rx_bytes >= previous.rxBytes)
        {
            elapsedMs = nowMs - previous.timeMs;

            if (elapsedMs > 0)
            {
                txRate = (node.traffic.tx_bytes - previous.txBytes) * 1000 / elapsedMs;
                rxRate = (node.traffic.rx_bytes - previous.rxBytes) * 1000 / elapsedMs;
            }
        }

        nodeTrafficSamples.set(node.node_id, {
            txBytes: node.traffic.tx_bytes,
            rxBytes: node.traffic.rx_bytes,
            timeMs: nowMs
        });

        return {
            tx: txRate == null ? "采样中" : formatTrafficRate(txRate),
            rx: rxRate == null ? "采样中" : formatTrafficRate(rxRate)
        };
    }

    /**
     * 向指定表格行追加一个文本单元格。
     */
    function appendTableCell(row, text, className)
    {
        const cell = document.createElement("td");

        cell.textContent = text;

        if (className)
        {
            cell.className = className;
        }

        row.appendChild(cell);
    }

    /**
     * 获取组网节点排序后的副本。
     */
    function sortNodes(nodes)
    {
        return nodes.slice().sort(function (a, b) {
            const aLocal = a.relation === "local" ? 0 : 1;
            const bLocal = b.relation === "local" ? 0 : 1;

            if (aLocal !== bLocal)
            {
                return aLocal - bLocal;
            }

            return Number(a.node_id) - Number(b.node_id);
        });
    }

    /**
     * 获取当前节点表中已经存在的行。
     */
    function getExistingNodeRows(body)
    {
        const rows = new Map();

        Array.from(body.children).forEach(function (row) {
            if (row.dataset.nodeId != null)
            {
                rows.set(row.dataset.nodeId, row);
                return;
            }

            row.remove();
        });

        return rows;
    }

    /**
     * 更新一个组网节点表格行。
     */
    function updateNodeRow(row, node, traffic)
    {
        const values = [String(node.node_id), node.virtual_ip || "--", formatNodeRelation(node), "", "", traffic.tx, traffic.rx];
        values.forEach(function (value, index) {
            const cell = row.cells[index];
            if (index === 3 || index === 4)
            {
                renderNodeLinkCell(cell, node, index === 3 ? "wifi" : "cellular");
                return;
            }
            if (cell.textContent !== value) { cell.textContent = value; }
            cell.className = index === 0 ? "overview-node-id" : index >= 5 ? "overview-node-rate" : "";
        });
    }

    /**
     * 创建一个对端节点行。
     */
    function createNodeRow(node, traffic)
    {
        const row = document.createElement("tr");
        row.dataset.nodeId = String(node.node_id);
        for (let index = 0; index < 7; index++) { appendTableCell(row, ""); }
        updateNodeRow(row, node, traffic);
        return row;
    }

    /**
     * 清理已经离线节点的流量采样状态。
     */
    function cleanupNodeTrafficSamples(activeNodeIds)
    {
        nodeTrafficSamples.forEach(function (value, nodeId) {
            if (!activeNodeIds.has(nodeId))
            {
                nodeTrafficSamples.delete(nodeId);
            }
        });
    }

    /****************************** 页面渲染 ******************************/

    /**
     * 渲染设备信息。
     */
    function renderDeviceInfo(device)
    {
        if (device == null)
        {
            throw new Error("设备概览数据不存在");
        }

        setText("overviewDeviceRole", formatRole(device.role));
        setText("overviewDeviceNodeId", Number.isInteger(device.node_id) ? String(device.node_id) : "--");
        setText("overviewDeviceNetworkNodeCount", Number.isInteger(device.network_node_count) ? String(device.network_node_count) : "--");
        setText("overviewDeviceUptime", formatUptime(device.uptime_ms));
    }

    /**
     * 渲染Wi-Fi信息。
     */
    function renderWifiInfo(wifi)
    {
        if (wifi == null)
        {
            throw new Error("Wi-Fi概览数据不存在");
        }

        setText("overviewWifiMode", formatRole(wifi.mode));
        setText("overviewWifiSsid", typeof wifi.ssid === "string" && wifi.ssid.length > 0 ? wifi.ssid : "--");
        setText("overviewWifiWorkMode", formatWifiWorkMode(wifi));
        setText("overviewWifiChannel", Number.isInteger(wifi.channel) && wifi.channel > 0 ? String(wifi.channel) : "--");
        setText("overviewWifiNoise", Number.isFinite(wifi.noise_dbm) ? wifi.noise_dbm + " dBm" : "--");
    }

    /**
     * 渲染蜂窝网络信息。
     */
    function renderCellularInfo(cellular)
    {
        const internetElement = document.getElementById("overviewCellularInternet");
        const ipv6Element = document.getElementById("overviewCellularIpv6");
        let ipv6;

        if (cellular == null)
        {
            throw new Error("蜂窝网络概览数据不存在");
        }

        setText("overviewCellularRsrp", Number.isFinite(cellular.rsrp_dbm) ? cellular.rsrp_dbm + " dBm" : "--");
        setText("overviewCellularOperator", formatCellularOperator(cellular.plmn));
        setText("overviewCellularNetworkType", formatCellularNetworkType(cellular.network_type));

        ipv6 = typeof cellular.ipv6 === "string" && cellular.ipv6.length > 0 ? cellular.ipv6 : "--";

        setText("overviewCellularIpv6", ipv6);
        setText("overviewCellularInternet", cellular.internet_available === true ? "可用" : "不可用");

        if (ipv6Element != null)
        {
            ipv6Element.title = ipv6 === "--" ? "" : ipv6;
        }

        if (internetElement != null)
        {
            internetElement.classList.toggle("is-online", cellular.internet_available === true);
            internetElement.classList.toggle("is-offline", cellular.internet_available !== true);
        }
    }

    /**
     * 渲染组网节点列表。
     */
    function renderNodes(nodes)
    {
        const body = document.getElementById("overviewNodesBody");
        const activeNodeIds = new Set();
        const nowMs = Date.now();
        let existingRows;
        let sortedNodes;

        if (body == null || !Array.isArray(nodes))
        {
            return;
        }

        sortedNodes = sortNodes(nodes.filter(function (node) { return node.relation !== "local"; }));
        existingRows = getExistingNodeRows(body);

        sortedNodes.forEach(function (node, index) {
            const key = String(node.node_id);
            const traffic = getNodeTrafficRate(node, nowMs);
            let row = existingRows.get(key);

            activeNodeIds.add(node.node_id);

            if (row == null)
            {
                row = createNodeRow(node, traffic);
            }
            else
            {
                updateNodeRow(row, node, traffic);
            }

            if (body.children[index] !== row)
            {
                body.insertBefore(row, body.children[index] || null);
            }

            existingRows.delete(key);
        });

        existingRows.forEach(function (row) {
            row.remove();
        });

        if (sortedNodes.length === 0)
        {
            const row = document.createElement("tr");

            appendTableCell(row, "暂无对端节点", "overview-table-empty");

            row.cells[0].colSpan = 7;

            body.appendChild(row);
        }

        cleanupNodeTrafficSamples(activeNodeIds);

        const local = nodes.find(function (node) { return node.relation === "local"; });
        setText("overviewDeviceVirtualIp", local != null && local.virtual_ip ? local.virtual_ip : "--");
        setText("overviewNodesCount", sortedNodes.length + " 个对端");
    }

    /**
     * 渲染概览获取失败状态。
     */
    function renderError()
    {
        const internetElement = document.getElementById("overviewCellularInternet");
        const ipv6Element = document.getElementById("overviewCellularIpv6");
        const nodesBody = document.getElementById("overviewNodesBody");

        setText("overviewDeviceRole", "--");
        setText("overviewDeviceNodeId", "--");
        setText("overviewDeviceVirtualIp", "--");
        setText("overviewDeviceNetworkNodeCount", "--");
        setText("overviewDeviceUptime", "--");

        setText("overviewWifiMode", "--");
        setText("overviewWifiSsid", "--");
        setText("overviewWifiWorkMode", "--");
        setText("overviewWifiChannel", "--");
        setText("overviewWifiNoise", "--");

        setText("overviewCellularRsrp", "--");
        setText("overviewCellularOperator", "--");
        setText("overviewCellularNetworkType", "--");
        setText("overviewCellularIpv6", "--");
        setText("overviewCellularInternet", "--");

        setText("overviewNodesCount", "--");

        if (ipv6Element != null)
        {
            ipv6Element.title = "";
        }

        if (internetElement != null)
        {
            internetElement.classList.remove("is-online", "is-offline");
        }

        if (nodesBody != null)
        {
            const row = document.createElement("tr");

            appendTableCell(row, "暂时无法获取节点信息，正在重试…", "overview-table-empty");

            row.cells[0].colSpan = 7;

            nodesBody.replaceChildren(row);
        }
    }

    /****************************** 页面刷新 ******************************/

    /**
     * 刷新概览页面。
     */
    async function refresh()
    {
        let response;

        if (!mounted)
        {
            return;
        }

        try
        {
            response = await LinkGOverviewApi.get();

            if (!mounted)
            {
                return;
            }

            if (response.data == null || response.data.device == null || response.data.wifi == null || response.data.cellular == null || !Array.isArray(response.data.nodes))
            {
                throw new Error("概览响应数据无效");
            }

            renderDeviceInfo(response.data.device);
            renderWifiInfo(response.data.wifi);
            renderCellularInfo(response.data.cellular);
            renderNodes(response.data.nodes);
        }
        catch (error)
        {
            if (mounted)
            {
                renderError();
                console.warn("Overview刷新失败:", error.message);
            }
        }
        finally
        {
            if (mounted)
            {
                refreshTimer = setTimeout(refresh, LINKG_OVERVIEW_REFRESH_INTERVAL_MS);
            }
        }
    }

    /****************************** 页面生命周期 ******************************/

    /**
     * 进入概览页面。
     */
    function mount()
    {
        if (mounted)
        {
            return;
        }

        mounted = true;

        refresh();
    }

    /**
     * 离开概览页面。
     */
    function unmount()
    {
        mounted = false;

        if (refreshTimer != null)
        {
            clearTimeout(refreshTimer);
            refreshTimer = null;
        }

        nodeTrafficSamples.clear();
    }

    /****************************** 模块导出 ******************************/

    window.LinkGPages = window.LinkGPages || {};

    window.LinkGPages.overview = {
        mount: mount,
        unmount: unmount
    };
})();
