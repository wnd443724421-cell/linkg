(function () {
    "use strict";

    let refreshing = false;

    const STATES = {idle: "尚未执行", starting: "正在准备扫描", running: "正在扫描", restoring: "正在恢复 Wi-Fi", completed: "扫描完成 · Wi-Fi 服务已启动", cancelled: "已取消 · Wi-Fi 服务已启动", failed: "任务失败"};
    let root = null;
    let timer = null;
    let session = 0;
    let status = null;
    let instance = "";
    let bandwidth = 0;
    let workMode = "";
    let busy = false;
    let loaded = false;
    let actionMessage = "";
    let selectedTab = 0;
    const TABS = ["scanChartTab", "scanDetailTab", "scanNetworkTab"];
    const PANELS = ["scanChartPanel", "scanDetailPanel", "scanNetworkPanel"];
    const SVG_NS = "http://www.w3.org/2000/svg";

    /** 获取本页节点。 */
    function field(id) { return root.querySelector("#" + id); }

    /** 安全输出用户可配置的名称，禁止插入HTML。 */
    function textCell(row, value, className)
    {
        const cell = document.createElement("td");
        cell.textContent = value;
        if (className) { cell.className = className; }
        row.appendChild(cell);
        return cell;
    }

    /** 格式化缺失测量。 */
    function value(number, suffix)
    {
        return typeof number === "number" && Number.isFinite(number) ? number.toFixed(1) + suffix : "未测得";
    }

    /** 判断当前宽带配置是否允许使用该信道，与详情表格保持一致。 */
    function bandwidthUnavailable(channel)
    {
        return workMode === "wide" &&
            ((bandwidth === 40 && channel.wide_40_allowed === false) ||
             (bandwidth === 80 && channel.wide_80_allowed === false) ||
             (channel.wide_40_allowed == null && channel.channel === 165 && bandwidth >= 40));
    }

    function measured(number)
    {
        return typeof number === "number" && Number.isFinite(number);
    }

    /** 使用原生SVG绘制，不引入第三方图表库。 */
    function svgItem(parent, tag, attributes, label)
    {
        const item = document.createElementNS(SVG_NS, tag);
        Object.keys(attributes).forEach(function (key) { item.setAttribute(key, attributes[key]); });
        if (label !== undefined) { item.textContent = label; }
        parent.appendChild(item);
        return item;
    }

    function chartLine(parent, x1, y1, x2, y2, className)
    {
        return svgItem(parent, "line", {x1: x1, y1: y1, x2: x2, y2: y2, class: className});
    }

    /** 繁忙率使用双折线，噪声使用中位数与范围；缺失数据不得当作零。 */
    function drawChart(id, channels, noise)
    {
        const svg = field(id);
        const minWidth = Math.max(420, 64 + channels.length * 32);
        const width = Math.max(minWidth, svg.parentElement.clientWidth);
        const left = 44;
        const right = width - 12;
        const top = 12;
        const bottom = 142;
        const slot = (right - left) / Math.max(1, channels.length);
        let lower = 0;
        let upper = 100;

        if (noise)
        {
            const values = channels.flatMap(function (channel) {
                return [channel.noise_min_dbm, channel.noise_median_dbm, channel.noise_max_dbm].filter(measured);
            });
            lower = values.length ? Math.floor(Math.min(...values) / 10) * 10 : -110;
            const highest = values.length ? Math.ceil(Math.max(...values) / 10) * 10 : -70;
            const step = Math.max(5, Math.ceil((highest - lower) / 20) * 5);
            upper = lower + step * 4;
        }

        const y = function (number) {
            return bottom - (Math.max(lower, Math.min(upper, number)) - lower) / (upper - lower) * (bottom - top);
        };
        svg.replaceChildren();
        svg.setAttribute("viewBox", "0 0 " + width + " 168");
        svg.style.minWidth = minWidth + "px";

        for (let index = 0; index <= 4; index++)
        {
            const tick = lower + (upper - lower) * index / 4;
            const position = y(tick);
            chartLine(svg, left, position, right, position, "scan-chart-grid");
            svgItem(svg, "text", {x: left - 7, y: position + 4, "text-anchor": "end", class: "scan-chart-label"}, String(tick));
        }

        if (!channels.length)
        {
            svgItem(svg, "text", {x: width / 2, y: 84, "text-anchor": "middle", class: "scan-chart-label"}, "尚无信道数据");
        }

        // 每条曲线独立处理缺失样本，不跨越未测得的信道连线。
        if (!noise)
        {
            ["busy_percent", "peak_busy_percent"].forEach(function (key, series) {
                let path = "";
                let connected = false;
                channels.forEach(function (channel, index) {
                    const number = channel[key];
                    if (!measured(number))
                    {
                        connected = false;
                        return;
                    }
                    const x = left + (index + 0.5) * slot;
                    path += (connected ? " L " : " M ") + x + " " + y(number);
                    connected = true;
                });
                if (path)
                {
                    svgItem(svg, "path", {d: path, class: "scan-chart-curve " +
                        (series === 0 ? "scan-chart-average" : "scan-chart-peak")});
                }
            });
        }

        channels.forEach(function (channel, index) {
            const x = left + (index + 0.5) * slot;
            const group = svgItem(svg, "g", {});
            const unavailable = bandwidthUnavailable(channel);
            svgItem(group, "title", {}, "信道 " + channel.channel + " / " + channel.frequency_mhz + " MHz\n" +
                (noise ? "噪声中位数：" + value(channel.noise_median_dbm, " dBm") +
                    "\n噪声范围：" + value(channel.noise_min_dbm, " dBm") + " ～ " + value(channel.noise_max_dbm, " dBm") :
                    "平均繁忙率：" + value(channel.busy_percent, "%") + "\n最高繁忙率：" + value(channel.peak_busy_percent, "%")) +
                (unavailable ? "\n当前带宽不可用" : ""));
            svgItem(group, "text", {x: x, y: 158, "text-anchor": "middle",
                class: "scan-chart-label" + (unavailable ? " is-unavailable" : "")}, String(channel.channel));

            if (noise)
            {
                if (measured(channel.noise_min_dbm) && measured(channel.noise_max_dbm))
                {
                    const minY = y(channel.noise_min_dbm);
                    const maxY = y(channel.noise_max_dbm);
                    chartLine(group, x, minY, x, maxY, "scan-chart-noise");
                    chartLine(group, x - 4, minY, x + 4, minY, "scan-chart-noise");
                    chartLine(group, x - 4, maxY, x + 4, maxY, "scan-chart-noise");
                }
                if (measured(channel.noise_median_dbm))
                {
                    svgItem(group, "circle", {cx: x, cy: y(channel.noise_median_dbm), r: 3.5, class: "scan-chart-noise"});
                }
                else
                {
                    chartLine(group, x - 5, bottom - 2, x + 5, bottom - 2, "scan-chart-missing");
                }
            }
            else
            {
                const average = channel.busy_percent;
                const peak = channel.peak_busy_percent;
                if (measured(average))
                {
                    svgItem(group, "circle", {cx: x, cy: y(average), r: 2.8, class: "scan-chart-average"});
                }
                if (measured(peak))
                {
                    // 最高值使用空心圆，两个值重合时仍可辨认平均值。
                    svgItem(group, "circle", {cx: x, cy: y(peak), r: 3.8, class: "scan-chart-peak-point"});
                }
                if (!measured(average) || !measured(peak))
                {
                    chartLine(group, x - 5, bottom - 2, x + 5, bottom - 2, "scan-chart-missing");
                }

                // 整个信道列均可悬停查看两项数值，不必精确指向圆点。
                svgItem(group, "rect", {x: x - slot / 2, y: top, width: slot,
                    height: 168 - top, fill: "transparent"});
            }
        });
    }

    function renderResult(data)
    {
        if (selectedTab === 0)
        {
            drawChart("scanBusyChart", data.channels, false);
            drawChart("scanNoiseChart", data.channels, true);
        }
        else if (selectedTab === 1)
        {
            renderChannels(data);
        }
        else
        {
            renderNetworks(data);
        }
    }

    /** 切换结果视图只读取最近快照，不提交扫描，也不重置任务进度。 */
    function selectTab(index)
    {
        selectedTab = index;
        TABS.forEach(function (id, i) {
            field(id).setAttribute("aria-selected", String(i === index));
            field(id).tabIndex = i === index ? 0 : -1;
            field(PANELS[i]).hidden = i !== index;
        });
        if (status) { renderResult(status); }
    }

    function onTabClick(event)
    {
        const tab = event.target.closest("[role=tab]");
        const index = tab ? TABS.indexOf(tab.id) : -1;
        if (index >= 0) { selectTab(index); }
    }

    function onTabKey(event)
    {
        let index = selectedTab;
        if (event.key === "ArrowLeft") { index = (index + TABS.length - 1) % TABS.length; }
        else if (event.key === "ArrowRight") { index = (index + 1) % TABS.length; }
        else if (event.key === "Home") { index = 0; }
        else if (event.key === "End") { index = TABS.length - 1; }
        else { return; }
        event.preventDefault();
        selectTab(index);
        field(TABS[index]).focus();
    }

    /** 根据后台任务状态同步操作按钮。 */
    function buttons()
    {
        const active = status && status.active;
        field("scanStart").disabled = busy || !loaded || active || !instance;
        field("scanStop").disabled = busy || !active || status.state === "restoring";
    }

    /** 同步扫描进度和结果，只有当前页签需要绘制。 */
    function render(data)
    {
        status = data;
        if (data.active) { actionMessage = ""; }
        if (data.instance) { instance = data.instance; }
        field("scanState").textContent = STATES[data.state] || "未知状态";
        field("scanScope").textContent = data.channels.length + " 个信道 · " + data.total_rounds + " 轮采样";
        field("scanRounds").textContent = (data.hotspot_only ? "热点扫描 · " : "") + data.rounds + " / " + data.total_rounds + " 轮";
        field("scanProgress").max = data.total_rounds;
        field("scanProgress").value = data.rounds;
        field("scanTime").textContent = data.started_at >= 1577836800 ? "开始于 " + new Date(data.started_at * 1000).toLocaleString("zh-CN", {hour12: false}) : data.job_id ? "设备时间未校准" : "尚未扫描";
        field("scanDetailTime").textContent = field("scanTime").textContent;
        field("scanNetworkTabCount").textContent = String(data.bss.length);
        const message = field("scanMessage");
        message.classList.toggle("is-error", data.state === "failed");
        message.textContent = actionMessage || (data.restore_error ? "Wi-Fi 恢复失败（" + data.restore_error + "），请通过网线检查设备连接，必要时重启设备。" :
            data.state === "failed" ? "扫描未完成（" + data.scan_error + "），Wi-Fi 服务已恢复。已取得的数据仍供参考。" :
            data.state === "restoring" ? "测量已结束，正在清理扫描资源并按原配置启动 Wi-Fi，请继续等待。" :
            data.active ? "扫描在设备后台执行；离开页面不会停止任务。取消后也需等待 Wi-Fi 恢复。" :
            data.job_id ? "已按原配置启动 Wi-Fi 服务，对端重新关联可能还需要片刻；扫描不会自动修改信道。" : "结果保留到下一次扫描或应用重启。");
        renderResult(data);
        buttons();
    }

    function renderChannels(data)
    {
        const body = field("scanChannels");
        body.replaceChildren();
        data.channels.forEach(function (channel) {
            const row = document.createElement("tr");
            const first = textCell(row, String(channel.channel));
            const frequency = document.createElement("span");
            frequency.className = "scan-sub";
            frequency.textContent = channel.frequency_mhz + " MHz";
            first.appendChild(frequency);
            if (bandwidthUnavailable(channel))
            {
                const warning = document.createElement("span");
                warning.className = "scan-bandwidth-warning";
                warning.textContent = "当前带宽不可用";
                first.appendChild(warning);
            }
            const average = textCell(row, value(channel.busy_percent, "%"));
            if (typeof channel.busy_percent === "number")
            {
                const meter = document.createElement("span");
                const fill = document.createElement("span");
                meter.className = "scan-meter";
                fill.style.width = Math.max(0, Math.min(100, channel.busy_percent)) + "%";
                meter.appendChild(fill);
                average.appendChild(meter);
            }
            textCell(row, value(channel.peak_busy_percent, "%"));
            textCell(row, value(channel.noise_median_dbm, " dBm"));
            textCell(row, channel.noise_min_dbm === null ? "未测得" : channel.noise_min_dbm + " ～ " + channel.noise_max_dbm + " dBm");
            const samples = textCell(row, channel.samples + " / " + data.rounds + " 轮");
            const duration = document.createElement("span");
            duration.className = "scan-sub";
            duration.textContent = "累计 " + channel.active_ms + " ms · 噪声 " + channel.noise_samples + " 次";
            samples.appendChild(duration);
            body.appendChild(row);
        });
    }

    function renderNetworks(data)
    {
        const networks = field("scanNetworks");
        networks.replaceChildren();
        const channels = new Map(data.channels.map(function (channel) {
            return [channel.frequency_mhz, channel.channel];
        }));
        const channelOf = function (entry) {
            return entry.channel ?? channels.get(entry.frequency_mhz);
        };
        const entries = data.bss.slice().sort(function (a, b) {
            return (channelOf(a) ?? 0) - (channelOf(b) ?? 0) ||
                   b.signal_dbm - a.signal_dbm || a.bssid.localeCompare(b.bssid);
        });
        entries.forEach(function (entry) {
            const row = document.createElement("tr");
            textCell(row, String(channelOf(entry) ?? "--") + " / " + entry.frequency_mhz + " MHz");
            textCell(row, entry.ssid || "未显示名称");
            textCell(row, entry.signal_dbm + " dBm");
            textCell(row, entry.bssid, "scan-bssid");
            networks.appendChild(row);
        });
        if (!entries.length)
        {
            const row = document.createElement("tr");
            const cell = textCell(row, data.job_id ? "尚未发现目标信道的无线网络" : "扫描后显示附近无线网络", "scan-empty");
            cell.colSpan = 4;
            networks.appendChild(row);
        }
        field("scanBssCount").textContent = entries.length + " 个网络";
        field("scanBssNote").textContent = (data.bss_truncated ? "附近网络较多，列表可能不完整（已达到记录或遍历上限）。 " : "") +
            (data.hotspot_only ? "本次为热点扫描，未执行信道质量统计。" :
             data.job_id ? "信道统计有效轮次见「测量详情」；无有效信道统计 " + data.survey_failures + " 轮，附近网络列表读取成功 " + data.bss_rounds + " 轮。" : "");
    }

    /** 串行轮询；短暂断线时保留结果并等待设备自动恢复。 */
    function reload() { refresh(session); }
    async function refresh(token)
    {
        if (!root || token !== session || refreshing) { return; }
        refreshing = true;
        clearTimeout(timer);
        timer = null;
        field("scanRefresh").disabled = true;
        try
        {
            const response = await LinkGWifiScanApi.get();
            if (token !== session || !root) { return; }
            loaded = true;
            render(response.data);
        }
        catch (error)
        {
            if (token !== session || !root) { return; }
            loaded = false;
            field("scanMessage").textContent = "设备连接暂时中断，正在重连。后台任务不会因页面断开而停止。";
            buttons();
        }
        if (token === session && root)
        {
            refreshing = false;
            field("scanRefresh").disabled = false;
            timer = setTimeout(function () { refresh(token); }, 1000);
        }
    }

    /** 提交扫描任务，提交响应丢失时通过状态查询恢复。 */
    async function start()
    {
        if (field("scanStart").disabled) { return; }
        const token = session;
        busy = true;
        actionMessage = "";
        buttons();
        try { await LinkGWifiScanApi.start(instance); }
        catch (error)
        {
            if (token === session && root) { actionMessage = error.message + (error.confirmed ? "" : "；请等待状态刷新，确认任务是否已启动。"); field("scanMessage").textContent = actionMessage; }
        }
        finally
        {
            if (token === session && root) { busy = false; buttons(); }
        }
    }

    /** 取消当前任务，保留后台恢复流程。 */
    async function stop()
    {
        if (field("scanStop").disabled) { return; }
        const token = session;
        busy = true;
        actionMessage = "";
        buttons();
        try { await LinkGWifiScanApi.stop(status.job_id, instance); }
        catch (error) { if (token === session && root) { actionMessage = error.message; field("scanMessage").textContent = actionMessage; } }
        finally { if (token === session && root) { busy = false; buttons(); } }
    }

    /** 初始化页面并获取本次应用实例及工作带宽。 */
    function mount()
    {
        refreshing = false;
        root = document.getElementById("wifiScanPage");
        session++;
        const token = session;
        instance = "";
        bandwidth = 0;
        workMode = "";
        loaded = false;
        busy = false;
        actionMessage = "";
        status = null;
        selectTab(0);
        field("scanTabs").addEventListener("click", onTabClick);
        field("scanTabs").addEventListener("keydown", onTabKey);
        field("scanRefresh").addEventListener("click", reload);
        field("scanStart").addEventListener("click", start);
        field("scanStop").addEventListener("click", stop);
        LinkGDeviceApi.get().then(function (response) {
            if (token === session && root) { instance = response.data.instance || ""; buttons(); }
        }).catch(function () {});
        LinkGWifiApi.getConfig().then(function (response) {
            if (token === session && root) { workMode = response.data.wifi?.wideband?.work_mode || ""; bandwidth = Number(response.data.wifi?.wideband?.wide_params?.ap_bandwidth || 0); if (status) { render(status); } }
        }).catch(function () {});
        refresh(token);
    }

    /** 离开页面仅回收轮询，后台扫描始终负责恢复无线业务。 */
    function unmount()
    {
        field("scanTabs").removeEventListener("click", onTabClick);
        field("scanTabs").removeEventListener("keydown", onTabKey);
        field("scanRefresh").removeEventListener("click", reload);
        field("scanStart").removeEventListener("click", start);
        field("scanStop").removeEventListener("click", stop);
        session++;
        clearTimeout(timer);
        root = null;
        status = null;
    }

    window.LinkGPages = window.LinkGPages || {};
    window.LinkGPages["diagnostics/wifi-scan"] = {mount: mount, unmount: unmount};
})();
