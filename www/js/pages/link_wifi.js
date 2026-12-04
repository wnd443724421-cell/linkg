(function () {
    "use strict";

    const WIFI_REFRESH_INTERVAL_MS = 2000;
    const WIFI_RELEASE_CHANNELS = [149, 153, 157, 161, 165];
    const WIFI_FALLBACK_CHANNEL = 149;
    const WIFI_PROTOCOL_MODES = [
        {value: "n", label: "Wi-Fi 4 (802.11n)"},
        {value: "ac", label: "Wi-Fi 5 (802.11ac)"},
        {value: "ax", label: "Wi-Fi 6 (802.11ax)"}
    ];
    const WIFI_CHANNELS = [
        36, 40, 44, 48, 52, 56, 60, 64,
        100, 104, 108, 112, 116, 120, 124, 128,
        132, 136, 140, 144, 149, 153, 157, 161,
        165, 184, 188, 192, 196
    ];
    const WIFI_80_MHZ_CHANNELS = [
        36, 40, 44, 48, 52, 56, 60, 64,
        100, 104, 108, 112, 116, 120, 124, 128,
        149, 153, 157, 161
    ];
    const WIFI_ALLOWED_TEXT = /^[A-Za-z0-9!@#$%^&*()_=+.,:;?-]+$/;

    let mounted = false;
    let sessionSerial = 0;
    let refreshTimer = null;
    let statusBusy = false;
    let configBusy = false;
    let saving = false;
    let hotspotBusy = false;
    let configData = null;
    let extendedChannelsEnabled = false;

    /****************************** 页面辅助 ******************************/

    function field(id)
    {
        return document.getElementById(id);
    }

    function setText(id, value)
    {
        const element = field(id);

        if (element != null)
        {
            element.textContent = value == null ? "--" : String(value);
        }
    }

    function setHidden(id, hidden)
    {
        const element = field(id);

        if (element != null)
        {
            element.hidden = hidden;
        }
    }

    function parseCounter(value)
    {
        if (typeof value === "string" && /^[0-9]+$/.test(value))
        {
            return BigInt(value);
        }

        if (Number.isSafeInteger(value) && value >= 0)
        {
            return BigInt(value);
        }

        return null;
    }

    function formatNumber(value)
    {
        const count = parseCounter(value);

        return count == null ? "--" : count.toLocaleString("zh-CN");
    }

    function formatDuration(seconds)
    {
        if (!Number.isFinite(seconds) || seconds < 0)
        {
            return "--";
        }

        if (seconds < 60)
        {
            return Math.floor(seconds) + " 秒";
        }

        if (seconds < 3600)
        {
            return Math.floor(seconds / 60) + " 分 " + Math.floor(seconds % 60) + " 秒";
        }

        return Math.floor(seconds / 3600) + " 小时 " + Math.floor((seconds % 3600) / 60) + " 分";
    }

    function formatInactive(milliseconds)
    {
        if (!Number.isFinite(milliseconds) || milliseconds < 0)
        {
            return "--";
        }

        return milliseconds < 1000 ?
            Math.floor(milliseconds) + " ms" :
            (milliseconds / 1000).toFixed(1) + " s";
    }

    function formatRate(kbps)
    {
        if (!Number.isFinite(kbps) || kbps < 0)
        {
            return "--";
        }

        return kbps >= 1000 ?
            (kbps / 1000).toFixed(1) + " Mbps" :
            Math.floor(kbps) + " kbps";
    }

    function formatScaledBytes(bytes, unit, name, digits)
    {
        const scale = 10n ** BigInt(digits);
        const rounded = (bytes * scale + unit / 2n) / unit;
        const whole = rounded / scale;
        const fraction = (rounded % scale).toString().padStart(digits, "0");

        return whole.toLocaleString("zh-CN") + "." + fraction + " " + name;
    }

    function formatBytes(value)
    {
        const bytes = parseCounter(value);

        if (bytes == null)
        {
            return "--";
        }

        if (bytes >= 1152921504606846976n)
        {
            return formatScaledBytes(bytes, 1152921504606846976n, "EiB", 2);
        }

        if (bytes >= 1125899906842624n)
        {
            return formatScaledBytes(bytes, 1125899906842624n, "PiB", 2);
        }

        if (bytes >= 1099511627776n)
        {
            return formatScaledBytes(bytes, 1099511627776n, "TiB", 2);
        }

        if (bytes >= 1073741824n)
        {
            return formatScaledBytes(bytes, 1073741824n, "GiB", 2);
        }

        if (bytes >= 1048576n)
        {
            return formatScaledBytes(bytes, 1048576n, "MiB", 2);
        }

        if (bytes >= 1024n)
        {
            return formatScaledBytes(bytes, 1024n, "KiB", 1);
        }

        return bytes.toLocaleString("zh-CN") + " B";
    }

    function appendText(parent, tag, className, value)
    {
        const element = document.createElement(tag);

        if (className)
        {
            element.className = className;
        }

        element.textContent = value;
        parent.appendChild(element);

        return element;
    }

    function setRefreshState(message, tone, busy)
    {
        const dot = field("wifiRefreshDot");
        const button = field("wifiRefreshButton");

        setText("wifiRefreshText", message);

        if (dot != null)
        {
            dot.className = "wifi-refresh-dot" + (tone ? " " + tone : "");
        }

        if (button != null)
        {
            button.disabled = busy;
        }
    }

    function showStatusEmpty(title, description)
    {
        setText("wifiStatusEmptyTitle", title);
        setText("wifiStatusEmptyText", description);
        setHidden("wifiStatusEmpty", false);
        setHidden("wifiStatusBody", true);
        setHidden("wifiPeersSection", true);
        setText("wifiLocalAge", "约每 2 秒更新");
    }

    /****************************** 对端状态 ******************************/

    function appendMetric(parent, label, value)
    {
        const item = document.createElement("div");

        appendText(item, "span", "", label);
        appendText(item, "strong", "", value);
        parent.appendChild(item);
    }

    function appendDriverStat(parent, label, value)
    {
        const item = document.createElement("div");

        appendText(item, "span", "", label);
        appendText(item, "b", "", value);
        parent.appendChild(item);
    }

    function formatRtt(rttUs)
    {
        if (!Number.isFinite(rttUs) || rttUs < 0)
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

    function formatProbeRtt(probe)
    {
        if (probe == null || probe.valid !== true)
        {
            return "--";
        }

        if (probe.reachable !== true)
        {
            return "不可达";
        }

        return formatRtt(probe.rtt_us);
    }

    function appendProbe(parent, label, probe)
    {
        const item = document.createElement("div");

        appendText(item, "span", "", label);
        appendText(item, "strong", probe != null && probe.valid === true &&
                   probe.reachable !== true ? "is-unreachable" : "",
                   formatProbeRtt(probe));
        parent.appendChild(item);
    }

    function createPeerCard(peer)
    {
        const card = document.createElement("article");
        const head = document.createElement("div");
        const metrics = document.createElement("div");
        const probeMetrics = document.createElement("div");
        const extra = document.createElement("div");
        const driver = document.createElement("div");
        const state = peer.state === "connected";
        const detailed = peer.statistics_valid === true;
        const driverData = detailed && peer.driver != null ? peer.driver : {};
        const probes = peer.probe != null ? peer.probe : {};
        let dataProbe = probes.data;

        if (dataProbe == null && peer.rtt_valid === true)
        {
            dataProbe = {
                valid: true,
                reachable: true,
                rtt_us: peer.rtt_us
            };
        }

        card.className = "wifi-peer";
        head.className = "wifi-peer-head";
        metrics.className = "wifi-peer-metrics";
        probeMetrics.className = "wifi-peer-probes";
        extra.className = "wifi-peer-extra";
        driver.className = "wifi-driver";

        appendText(head, "strong", "", typeof peer.mac === "string" ? peer.mac : "未知对端");
        appendText(head, "span", "wifi-badge " + (state ? "is-connected" : "is-disconnected"),
                   state ? "已连接" : "未连接");

        appendMetric(metrics, "RSSI", detailed && Number.isFinite(peer.rssi_dbm) ?
                     peer.rssi_dbm + " dBm" : "--");
        appendMetric(metrics, "TX PHY", detailed ? formatRate(peer.tx_rate_kbps) : "--");
        appendMetric(metrics, "RX PHY", detailed ? formatRate(peer.rx_rate_kbps) : "--");

        appendProbe(probeMetrics, "实时 RTT", probes.realtime);
        appendProbe(probeMetrics, "视频 RTT", probes.video);
        appendProbe(probeMetrics, "数据 RTT", dataProbe);

        appendText(extra, "span", "", "连接时长 ");
        appendText(extra.lastChild, "b", "", formatDuration(peer.connected_time_s));
        appendText(extra, "span", "", "最近活动 ");
        appendText(extra.lastChild, "b", "",
                   detailed ? formatInactive(peer.inactive_ms) : "--");

        appendText(driver, "div", "wifi-driver-title", "驱动累计统计");
        appendDriverStat(driver, "发送字节", detailed ? formatBytes(driverData.tx_bytes) : "--");
        appendDriverStat(driver, "接收字节", detailed ? formatBytes(driverData.rx_bytes) : "--");
        appendDriverStat(driver, "发送包数", detailed ? formatNumber(driverData.tx_packets) : "--");
        appendDriverStat(driver, "接收包数", detailed ? formatNumber(driverData.rx_packets) : "--");
        appendDriverStat(driver, "发送失败", detailed ? formatNumber(driverData.tx_failed) : "--");

        card.appendChild(head);
        card.appendChild(metrics);
        card.appendChild(probeMetrics);
        card.appendChild(extra);
        card.appendChild(driver);

        return card;
    }

    function renderPeers(data)
    {
        const container = field("wifiPeers");
        const isAp = data.role === "ap";
        const roleData = isAp ? data.ap : data.sta;
        const peers = isAp ?
            (roleData != null && Array.isArray(roleData.peers) ? roleData.peers : []) :
            (roleData != null && roleData.peer != null ? [roleData.peer] : []);
        const fragment = document.createDocumentFragment();

        setText("wifiPeersTitle", isAp ? "直连 STA" : "关联 AP");

        if (isAp)
        {
            const count = roleData != null && Number.isInteger(roleData.connected_count) ?
                roleData.connected_count : peers.filter(function (peer) {
                    return peer.state === "connected";
                }).length;

            setText("wifiPeersMeta", count + " 个已连接" +
                    (roleData != null && roleData.peers_truncated === true ? " · 列表已截断" : ""));
        }
        else
        {
            setText("wifiPeersMeta", peers.length > 0 && peers[0].state === "connected" ?
                    "已关联" : "未关联");
        }

        if (peers.length === 0)
        {
            appendText(fragment, "div", "wifi-peer-empty",
                       isAp ? "当前没有直连 STA" : "当前未关联 AP");
        }
        else
        {
            peers.forEach(function (peer) {
                fragment.appendChild(createPeerCard(peer));
            });
        }

        if (container != null)
        {
            container.replaceChildren(fragment);
        }
    }

    /****************************** 本机状态 ******************************/

    function renderStatus(data)
    {
        const local = data.local;
        const radio = local != null ? local.radio : null;
        const narrow = radio != null ? radio.narrow : null;
        const wide = radio != null ? radio.wide : null;
        const isNarrow = radio != null && radio.work_mode === "narrow";
        const isWide = radio != null && radio.work_mode === "wide";
        let connectedCount;

        if (data.path_enabled === false)
        {
            showStatusEmpty("Wi-Fi 链路未启用", "可在配置区启用链路；当前没有无线运行状态");
            return;
        }

        if (data.available === false)
        {
            showStatusEmpty("无线状态暂不可用", "链路已启用，正在等待 Wi-Fi 状态采集");
            return;
        }

        if (data.available !== true ||
            (data.role !== "ap" && data.role !== "sta") ||
            local == null || radio == null)
        {
            throw new Error("Wi-Fi 状态响应数据无效");
        }

        setHidden("wifiStatusEmpty", true);
        setHidden("wifiStatusBody", false);
        setHidden("wifiPeersSection", false);

        connectedCount = data.role === "ap" ?
            (data.ap != null && Number.isInteger(data.ap.connected_count) ?
             data.ap.connected_count : 0) :
            (data.sta != null && data.sta.peer != null &&
             data.sta.peer.state === "connected" ? 1 : 0);

        setText("wifiRole", data.role === "ap" ? "AP" : "STA");
        setText("wifiInterfaceState",
                local.interface_state === "connected" ? "已连接" :
                (local.interface_state === "ready" ? "等待连接" : "未运行"));
        setText("wifiConnectedCount", connectedCount);
        setText("wifiWorkMode", isNarrow ? "窄带" : (isWide ? "宽带" : "--"));
        setText("wifiLocalMac", typeof local.mac === "string" ? local.mac : "--");
        setText("wifiFrequency", Number.isFinite(radio.frequency_mhz) &&
                radio.frequency_mhz > 0 ? radio.frequency_mhz + " MHz" : "--");
        setText("wifiChannel", Number.isInteger(radio.channel) &&
                radio.channel > 0 ? "信道 " + radio.channel : "--");
        setText("wifiNoise", radio.noise_valid === true &&
                Number.isFinite(radio.noise_dbm) ? radio.noise_dbm + " dBm" : "--");
        setText("wifiTemperature", local.chip_temperature_valid === true &&
                Number.isFinite(local.chip_temperature_c) ?
                local.chip_temperature_c + " ℃" : "--");
        setText("wifiBandwidth", isNarrow ? "10 MHz" :
                (isWide && wide != null && Number.isFinite(wide.bandwidth_mhz) &&
                 wide.bandwidth_mhz > 0 ? wide.bandwidth_mhz + " MHz" : "--"));
        const protocol = isWide && wide != null ? wide.protocol_mode : null;
        const protocolOption = WIFI_PROTOCOL_MODES.find(function (option) {
            return option.value === protocol;
        });
        setText("wifiProtocolModeStatus", !isWide ? "不适用" :
                (data.role === "sta" ? "自动协商" :
                 (protocolOption != null ? protocolOption.label : "--")));
        setText("wifiRateMode", isNarrow ?
                (narrow != null && narrow.mode === "adaptive" ? "驱动自适应" :
                 (narrow != null && narrow.mode === "fixed" ? "固定档位" : "--")) :
                "不适用");
        setText("wifiConfiguredRate", isNarrow && narrow != null &&
                Number.isInteger(narrow.configured_rate_level) ?
                "档位 " + narrow.configured_rate_level : "不适用");
        setText("wifiCurrentRate", isNarrow ?
                (narrow != null && narrow.current_rate_valid === true &&
                 Number.isInteger(narrow.current_rate_level) ?
                 "档位 " + narrow.current_rate_level : "--") : "不适用");
        setText("wifiLocalAge", Number.isFinite(local.updated_ms) &&
                local.updated_ms > 0 ? "已更新 · 约每 2 秒更新" : "等待状态更新");

        renderPeers(data);
    }

    /****************************** 配置表单 ******************************/

    function setConfigMessage(message, tone)
    {
        const element = field("wifiConfigMessage");

        if (element != null)
        {
            element.textContent = message;
            element.className = "wifi-config-message" + (tone ? " " + tone : "");
        }
    }

    /**
     * 与后端读取的规范化快照比较，输入无效时仍视为有修改以保留校验反馈。
     */
    function hasConfigChanges()
    {
        let draft;

        if (configData == null)
        {
            return false;
        }

        try
        {
            draft = collectConfig();
        }
        catch (error)
        {
            return true;
        }

        return JSON.stringify(draft) !== JSON.stringify({
            path_enabled: configData.path_enabled,
            wifi: configData.wifi
        });
    }

    /**
     * 配置变更时刷新操作按钮，恢复原值后自动清除Dirty状态。
     */
    function onConfigDraftChanged()
    {
        updateSaveButtons();
    }

    function updateSaveButtons()
    {
        const disabled = configData == null || saving || hotspotBusy || !hasConfigChanges();

        field("wifiSaveButton").disabled = disabled;
        field("wifiResetButton").disabled = disabled;
        field("wifiHotspotScan").disabled = configData == null || configData.role !== "sta" || saving || hotspotBusy;
    }

    /**
     * 热点扫描只读取附近网络，选择后仅更新SSID草稿。
     */
    function hotspotMessage(message)
    {
        setText("wifiHotspotMessage", message);
        setHidden("wifiHotspotMessage", !message);
    }

    /**
     * 合并同名SSID，保留信号最强的BSS作为展示参考。
     * 组网目标仍按SSID配置，不代表锁定某个BSSID。
     */
    function renderHotspots(data)
    {
        const rows = field("wifiHotspotRows");
        const groups = new Map();

        data.bss.forEach(function (entry) {
            // 当前Wi-Fi配置只允许限定ASCII字符；不直接保存WPA转义文本。
            if (typeof entry.ssid !== "string" || !validAscii(entry.ssid, 1, 32) ||
                !Number.isFinite(entry.signal_dbm) || !Number.isFinite(entry.frequency_mhz))
            {
                return;
            }

            const group = groups.get(entry.ssid);
            if (group)
            {
                group.bssids.add(entry.bssid);
                if (entry.signal_dbm > group.best.signal_dbm)
                {
                    group.best = entry;
                }
            }
            else
            {
                groups.set(entry.ssid, {best: entry, bssids: new Set([entry.bssid])});
            }
        });

        // 优先显示默认命名的LinkG设备，其余自定义SSID仍正常显示。
        const isLinkg = function (ssid) { return /^LinkG(?:-|$)/i.test(ssid); };
        const entries = Array.from(groups.values()).sort(function (a, b) {
            return Number(isLinkg(b.best.ssid)) - Number(isLinkg(a.best.ssid)) ||
                   b.best.signal_dbm - a.best.signal_dbm ||
                   a.best.ssid.localeCompare(b.best.ssid);
        });

        rows.replaceChildren();
        let duplicate = false;

        entries.forEach(function (group) {
            const entry = group.best;
            const row = document.createElement("button");
            const name = document.createElement("span");
            const signal = document.createElement("span");
            const channel = document.createElement("span");

            row.type = "button";
            row.className = "wifi-hotspot-columns wifi-hotspot-row";
            row.dataset.ssid = entry.ssid;
            name.className = "wifi-hotspot-name";
            name.textContent = entry.ssid;
            name.title = entry.ssid;
            signal.textContent = entry.signal_dbm + " dBm";
            channel.textContent = String((entry.frequency_mhz - 5000) / 5);

            if (group.bssids.size > 1)
            {
                const count = document.createElement("small");
                count.className = "wifi-hotspot-count";
                count.textContent = group.bssids.size + " 个 AP";
                name.appendChild(count);
                // 仅保存SSID无法唯一指定同名设备，保留原有选择限制。
                row.disabled = true;
                row.title = "多个AP使用此SSID，无法唯一指定设备";
                duplicate = true;
            }
            row.append(name, signal, channel);
            rows.appendChild(row);
        });

        setHidden("wifiHotspotResults", entries.length === 0);
        hotspotMessage((entries.length ? "发现 " + entries.length + " 个热点" : "未发现可配置热点，请重试") +
                       (duplicate ? "；同名 AP 需使用不同 SSID 后选择" : "") +
                       (data.bss_truncated ? "；列表可能不完整" : ""));
    }

    function closeHotspots()
    {
        setHidden("wifiHotspotResults", true);
        hotspotMessage("");
    }

    function chooseHotspot(event)
    {
        const row = event.target.closest("button[data-ssid]");
        if (!row || row.disabled || hotspotBusy || saving || !configData || configData.role !== "sta" ||
            !validAscii(row.dataset.ssid, 1, 32))
        {
            return;
        }

        field("wifiStaSsid").value = row.dataset.ssid;
        closeHotspots();
        onConfigDraftChanged();
    }

    async function scanHotspots()
    {
        if (field("wifiHotspotScan").disabled ||
            !window.confirm("扫描会暂时中断 Wi-Fi，建议通过网线操作。继续扫描？"))
        {
            return;
        }

        const session = sessionSerial;
        const current = function () { return mounted && session === sessionSerial; };
        hotspotBusy = true;
        setHidden("wifiHotspotResults", true);
        hotspotMessage("正在扫描热点…");
        updateSaveButtons();

        try
        {
            const before = (await LinkGWifiScanApi.get()).data;
            if (!current()) { return; }
            if (!before || !before.instance || before.active)
            {
                throw new Error("设备正在执行其他扫描或状态不可用");
            }

            const submitted = (await LinkGWifiScanApi.start(before.instance, true)).data;
            if (!current()) { return; }
            if (!submitted || !Number.isInteger(submitted.job_id) || submitted.job_id <= 0)
            {
                throw new Error("未确认扫描任务编号，请刷新状态");
            }

            const deadline = Date.now() + 90000;
            while (current() && Date.now() < deadline)
            {
                await new Promise(function (resolve) { setTimeout(resolve, 1000); });
                if (!current()) { return; }

                let data;
                try
                {
                    data = (await LinkGWifiScanApi.get()).data;
                }
                catch (error)
                {
                    if (current()) { hotspotMessage("等待设备连接恢复…"); }
                    continue;
                }
                if (!current()) { return; }
                if (!data || data.instance !== before.instance || data.job_id !== submitted.job_id ||
                    data.hotspot_only !== true)
                {
                    throw new Error("扫描任务已变化，请重新扫描");
                }
                if (data.active)
                {
                    hotspotMessage(data.state === "restoring" ? "正在恢复 Wi-Fi…" : "正在扫描热点…");
                    continue;
                }
                if (data.state !== "completed" || data.restore_error || !Array.isArray(data.bss))
                {
                    throw new Error(data.restore_error ? "Wi-Fi 恢复失败，请通过网线检查设备" : "热点扫描未完成，请重试");
                }
                renderHotspots(data);
                return;
            }
            if (current()) { hotspotMessage("尚未确认扫描结束，请刷新状态后再试"); }
        }
        catch (error)
        {
            if (current()) { hotspotMessage("扫描失败：" + error.message); }
        }
        finally
        {
            if (current())
            {
                hotspotBusy = false;
                updateSaveButtons();
            }
        }
    }

    function channelAllowed(channel, workMode, bandwidth)
    {
        if (!WIFI_CHANNELS.includes(channel) ||
            (!extendedChannelsEnabled &&
             !WIFI_RELEASE_CHANNELS.includes(channel)))
        {
            return false;
        }

        if (workMode === "narrow" || bandwidth === 20)
        {
            return true;
        }

        if (bandwidth === 40)
        {
            return channel !== 165;
        }

        if (bandwidth === 80)
        {
            return WIFI_80_MHZ_CHANNELS.includes(channel);
        }

        return false;
    }

    function updateChannels()
    {
        const select = field("wifiApChannel");
        const workMode = field("wifiConfigWorkMode").value;
        const bandwidth = Number(field("wifiWideBandwidth").value);
        const previous = select.value === "" ? null : Number(select.value);
        const configured = configData != null ? configData.wifi.ap.channel : 149;
        const fragment = document.createDocumentFragment();
        const channels = WIFI_CHANNELS.filter(function (channel) {
            return channelAllowed(channel, workMode, bandwidth);
        });
        const selected = channels.includes(previous) ? previous :
            (channels.includes(configured) ? configured : null);

        if (selected == null)
        {
            const placeholder = document.createElement("option");

            placeholder.value = "";
            placeholder.textContent = "请选择可用信道";
            placeholder.disabled = true;
            fragment.appendChild(placeholder);
        }

        channels.forEach(function (channel) {
            const option = document.createElement("option");

            option.value = String(channel);
            option.textContent = "信道 " + channel;
            fragment.appendChild(option);
        });

        select.replaceChildren(fragment);
        select.value = selected == null ? "" : String(selected);
        setText("wifiApChannelHint", selected == null ?
                "原信道不适用于当前模式或发布范围，请重新选择" :
                (!extendedChannelsEnabled ?
                 "发布信道 149–165；165 仅支持 10/20 MHz" :
                 "调试信道；165 仅支持 10/20 MHz"));
    }

    /**
     * 根据角色和 AP 带宽重建协议列表：80MHz 不提供 Wi-Fi 4。
     * STA 保留底层自动协商能力，界面不允许修改协议限制。
     */
    function updateProtocolOptions(preferred)
    {
        const select = field("wifiProtocolMode");
        const isAp = configData != null && configData.role === "ap";
        const narrow = field("wifiConfigWorkMode").value === "narrow";
        const bandwidth = Number(field("wifiWideBandwidth").value);
        const previous = typeof preferred === "string" ? preferred : select.value;
        const fragment = document.createDocumentFragment();

        if (!isAp)
        {
            const option = document.createElement("option");

            option.value = "auto";
            option.textContent = "自动协商（Wi-Fi 4/5/6）";
            fragment.appendChild(option);
            select.replaceChildren(fragment);
            select.value = "auto";
        }
        else
        {
            const available = WIFI_PROTOCOL_MODES.filter(function (mode) {
                return bandwidth !== 80 || mode.value !== "n";
            });

            available.forEach(function (mode) {
                const option = document.createElement("option");

                option.value = mode.value;
                option.textContent = mode.label;
                fragment.appendChild(option);
            });

            select.replaceChildren(fragment);
            select.value = available.some(function (mode) {
                return mode.value === previous;
            }) ? previous : "ax";
        }

        select.disabled = narrow || !isAp;
    }

    function updateBandwidthAndProtocol()
    {
        updateProtocolOptions();
        updateChannels();
    }

    function updateModeFields()
    {
        const narrow = field("wifiConfigWorkMode").value === "narrow";
        const adaptive = field("wifiNarrowMode").value === "adaptive";

        const isAp = configData != null && configData.role === "ap";

        setHidden("wifiWideFields", narrow || !isAp);
        setHidden("wifiProtocolModeField", narrow);
        setHidden("wifiNarrowModeField", !narrow);
        setHidden("wifiManualRateField", !narrow || adaptive);
        field("wifiManualRate").disabled = !narrow || adaptive;
        updateProtocolOptions();
        updateChannels();
    }

    function setPasswordVisibility(role, visible)
    {
        const input = field("wifi" + role + "Password");
        const button = field("wifi" + role + "PasswordToggle");

        input.type = visible ? "text" : "password";
        button.classList.toggle("is-visible", visible);
        button.setAttribute("aria-pressed", String(visible));
        button.setAttribute("aria-label", (visible ? "隐藏" : "显示") + role + " 当前密码");
    }

    function togglePassword(event)
    {
        const role = event.currentTarget.dataset.role;
        const input = field("wifi" + role + "Password");

        if (!input.disabled)
        {
            setPasswordVisibility(role, input.type === "password");
        }
    }

    function updatePasswordFields()
    {
        ["Ap", "Sta"].forEach(function (role) {
            const security = field("wifi" + role + "Security").value;
            const input = field("wifi" + role + "Password");
            const button = field("wifi" + role + "PasswordToggle");
            const original = configData != null ? configData.wifi[role.toLowerCase()] : null;
            const open = security === "open";

            input.disabled = open;
            button.disabled = open;
            if (open)
            {
                setPasswordVisibility(role, false);
            }
            else if (input.value === "" && original != null && original.security === "wpa2-psk")
            {
                input.value = original.password;
            }

        });
    }

    function populateConfig()
    {
        const wifi = configData.wifi;
        const role = configData.role;

        setText("wifiConfigRole", role === "ap" ? "AP 模式" : "STA 模式");
        setHidden("wifiApFields", role !== "ap");
        setHidden("wifiStaFields", role !== "sta");

        field("wifiPathEnabled").checked = configData.path_enabled === true;
        field("wifiApSsid").value = wifi.ap.ssid;
        field("wifiApSecurity").value = wifi.ap.security;
        field("wifiApPassword").value = wifi.ap.password;
        setPasswordVisibility("Ap", false);
        field("wifiStaSsid").value = wifi.sta.ssid;
        field("wifiStaSecurity").value = wifi.sta.security;
        field("wifiStaPassword").value = wifi.sta.password;
        setPasswordVisibility("Sta", false);
        field("wifiConfigWorkMode").value = wifi.wideband.work_mode;
        field("wifiNarrowMode").value = wifi.wideband.narrow_params.mode;
        field("wifiManualRate").value = String(wifi.wideband.narrow_params.manual_rate);
        field("wifiWideBandwidth").value = String(wifi.wideband.wide_params.ap_bandwidth);

        updateProtocolOptions(wifi.wideband.wide_params.protocol_mode);
        updateModeFields();
        field("wifiApChannel").value = String(wifi.ap.channel);
        updatePasswordFields();
        updateSaveButtons();
    }

    function validAscii(value, minLength, maxLength)
    {
        return value.length >= minLength &&
               value.length <= maxLength &&
               WIFI_ALLOWED_TEXT.test(value);
    }

    function collectConfig()
    {
        const role = configData.role;
        const wifi = JSON.parse(JSON.stringify(configData.wifi));
        const target = role === "ap" ? wifi.ap : wifi.sta;
        const prefix = role === "ap" ? "wifiAp" : "wifiSta";
        const passwordInput = field(prefix + "Password").value;

        wifi.enabled = true;
        wifi.wideband.work_mode = field("wifiConfigWorkMode").value;
        wifi.wideband.narrow_params.mode = field("wifiNarrowMode").value;
        wifi.wideband.narrow_params.manual_rate = Number(field("wifiManualRate").value);
        if (role === "ap")
        {
            wifi.wideband.wide_params.ap_bandwidth = Number(field("wifiWideBandwidth").value);
            wifi.wideband.wide_params.protocol_mode = field("wifiProtocolMode").value;

            if (!WIFI_PROTOCOL_MODES.some(function (mode) {
                return mode.value === wifi.wideband.wide_params.protocol_mode;
            }))
            {
                throw new Error("Wi-Fi 协议模式无效");
            }

            if (wifi.wideband.wide_params.ap_bandwidth === 80 &&
                wifi.wideband.wide_params.protocol_mode === "n")
            {
                throw new Error("Wi-Fi 4 不支持 80 MHz，请选择 Wi-Fi 5 或 Wi-Fi 6");
            }
        }
        // STA 的宽带参数是备用 AP 配置，不允许通过 STA 页面改写。

        target.ssid = field(prefix + "Ssid").value;
        target.security = field(prefix + "Security").value;
        target.password = target.security === "open" ? "" : passwordInput;

        if (target.security !== "open" && target.security !== "wpa2-psk")
        {
            throw new Error("Wi-Fi 安全模式无效");
        }

        if (!validAscii(target.ssid, 1, 32))
        {
            throw new Error("SSID 需为 1–32 个允许的 ASCII 字符，不能包含空格");
        }

        if (target.security === "wpa2-psk" &&
            !validAscii(target.password, 8, 63))
        {
            throw new Error("WPA2 密码需为 8–63 个允许的 ASCII 字符，不能包含空格");
        }

        if (role === "ap")
        {
            wifi.ap.channel = Number(field("wifiApChannel").value);

            if (!channelAllowed(wifi.ap.channel, wifi.wideband.work_mode,
                                wifi.wideband.wide_params.ap_bandwidth))
            {
                throw new Error("当前信道与工作模式或带宽不兼容");
            }
        }
        else if (!channelAllowed(wifi.ap.channel, wifi.wideband.work_mode,
                                 wifi.wideband.wide_params.ap_bandwidth))
        {
            wifi.ap.channel = WIFI_FALLBACK_CHANNEL;
        }

        return {
            path_enabled: field("wifiPathEnabled").checked,
            wifi: wifi
        };
    }

    async function loadConfig(session)
    {
        let response;

        if (configBusy)
        {
            return;
        }

        configBusy = true;
        setConfigMessage("正在读取配置…", "");

        try
        {
            response = await LinkGWifiApi.getConfig();

            if (!mounted || session !== sessionSerial)
            {
                return;
            }

            if (response.data == null ||
                (response.data.role !== "ap" && response.data.role !== "sta") ||
                response.data.wifi == null)
            {
                throw new Error("Wi-Fi 配置响应数据无效");
            }

            if (response.data.wifi.wideband == null ||
                response.data.wifi.wideband.wide_params == null ||
                !WIFI_PROTOCOL_MODES.some(function (mode) {
                    return mode.value === response.data.wifi.wideband.wide_params.protocol_mode;
                }))
            {
                throw new Error("Wi-Fi 配置缺少有效的 protocol_mode");
            }

            configData = response.data;
            extendedChannelsEnabled = response.data.extended_channels === true;
            populateConfig();
            setConfigMessage("修改配置后点击应用", "");
        }
        catch (error)
        {
            if (mounted && session === sessionSerial)
            {
                setConfigMessage("配置读取失败：" + error.message, "is-error");
            }
        }
        finally
        {
            if (session === sessionSerial)
            {
                configBusy = false;
            }
        }
    }

    async function saveConfig(event)
    {
        const session = sessionSerial;
        let param;
        let response;

        event.preventDefault();

        if (!mounted || configData == null || saving || hotspotBusy || !hasConfigChanges())
        {
            return;
        }

        try
        {
            param = collectConfig();
        }
        catch (error)
        {
            setConfigMessage(error.message, "is-error");
            return;
        }

        saving = true;
        closeHotspots();
        updateSaveButtons();
        setConfigMessage("正在应用配置…", "");

        try
        {
            response = await LinkGWifiApi.setConfig(param);

            if (!mounted || session !== sessionSerial)
            {
                return;
            }

            if (response.data == null ||
                (response.data.apply !== "none" &&
                 response.data.apply !== "dynamic" &&
                 response.data.apply !== "restart"))
            {
                throw new Error("Wi-Fi 配置响应数据无效");
            }

            configData = {
                role: configData.role,
                path_enabled: param.path_enabled,
                extended_channels: extendedChannelsEnabled,
                wifi: param.wifi
            };
            populateConfig();

            setConfigMessage(
                response.data.apply === "restart" ?
                "配置已应用，Wi-Fi 正在重启" :
                (response.data.apply === "dynamic" ?
                 "配置已应用，速率参数已动态更新" : "当前配置无需变更"),
                "is-success"
            );
            handleRefreshClick();
        }
        catch (error)
        {
            if (mounted && session === sessionSerial)
            {
                setConfigMessage("应用失败：" + error.message, "is-error");
            }
        }
        finally
        {
            if (session === sessionSerial)
            {
                saving = false;
                updateSaveButtons();
            }
        }
    }

    function resetConfig()
    {
        if (configData == null || saving || hotspotBusy)
        {
            return;
        }

        setHidden("wifiHotspotResults", true);
        hotspotMessage("");
        populateConfig();
        setConfigMessage("已还原到最近读取的配置", "");
    }

    /****************************** 状态刷新 ******************************/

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
            refreshStatus(session);
        }, WIFI_REFRESH_INTERVAL_MS);
    }

    async function refreshStatus(session)
    {
        let response;

        if (!mounted || session !== sessionSerial || statusBusy)
        {
            return;
        }

        statusBusy = true;
        setRefreshState("正在读取状态…", "is-warning", true);

        try
        {
            response = await LinkGWifiApi.getStatus();

            if (!mounted || session !== sessionSerial)
            {
                return;
            }

            if (response.data == null)
            {
                throw new Error("Wi-Fi 状态响应缺少 data");
            }

            renderStatus(response.data);
            setRefreshState(
                response.data.partial === true ? "部分数据暂不可用" :
                new Date().toLocaleTimeString("zh-CN", {hour12: false}) + " 更新",
                response.data.partial === true ? "is-warning" : "is-online",
                false
            );
        }
        catch (error)
        {
            if (mounted && session === sessionSerial)
            {
                showStatusEmpty("无线状态读取失败", error.message);
                setRefreshState("读取失败，正在重试", "is-offline", false);
            }
        }
        finally
        {
            if (session === sessionSerial)
            {
                statusBusy = false;
                scheduleRefresh(session);
            }
        }
    }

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

        if (configData == null && !configBusy)
        {
            loadConfig(sessionSerial);
        }

        refreshStatus(sessionSerial);
    }

    /****************************** 页面生命周期 ******************************/

    function mount()
    {
        if (mounted)
        {
            return;
        }

        mounted = true;
        sessionSerial++;
        statusBusy = false;
        configBusy = false;
        saving = false;
        hotspotBusy = false;
        configData = null;

        field("wifiRefreshButton").addEventListener("click", handleRefreshClick);
        field("wifiHotspotScan").addEventListener("click", scanHotspots);
        field("wifiHotspotRows").addEventListener("click", chooseHotspot);
        field("wifiHotspotClose").addEventListener("click", closeHotspots);
        field("wifiConfigForm").addEventListener("submit", saveConfig);
        field("wifiConfigForm").addEventListener("input", onConfigDraftChanged);
        field("wifiConfigForm").addEventListener("change", onConfigDraftChanged);
        field("wifiResetButton").addEventListener("click", resetConfig);
        field("wifiConfigWorkMode").addEventListener("change", updateModeFields);
        field("wifiWideBandwidth").addEventListener("change", updateBandwidthAndProtocol);
        field("wifiNarrowMode").addEventListener("change", updateModeFields);
        field("wifiApSecurity").addEventListener("change", updatePasswordFields);
        field("wifiStaSecurity").addEventListener("change", updatePasswordFields);
        field("wifiApPasswordToggle").addEventListener("click", togglePassword);
        field("wifiStaPasswordToggle").addEventListener("click", togglePassword);

        loadConfig(sessionSerial);
        refreshStatus(sessionSerial);
    }

    function unmount()
    {
        mounted = false;
        sessionSerial++;

        if (refreshTimer != null)
        {
            clearTimeout(refreshTimer);
            refreshTimer = null;
        }

        field("wifiRefreshButton").removeEventListener("click", handleRefreshClick);
        field("wifiHotspotScan").removeEventListener("click", scanHotspots);
        field("wifiHotspotRows").removeEventListener("click", chooseHotspot);
        field("wifiHotspotClose").removeEventListener("click", closeHotspots);
        field("wifiConfigForm").removeEventListener("submit", saveConfig);
        field("wifiConfigForm").removeEventListener("input", onConfigDraftChanged);
        field("wifiConfigForm").removeEventListener("change", onConfigDraftChanged);
        field("wifiResetButton").removeEventListener("click", resetConfig);
        field("wifiConfigWorkMode").removeEventListener("change", updateModeFields);
        field("wifiWideBandwidth").removeEventListener("change", updateBandwidthAndProtocol);
        field("wifiNarrowMode").removeEventListener("change", updateModeFields);
        field("wifiApSecurity").removeEventListener("change", updatePasswordFields);
        field("wifiStaSecurity").removeEventListener("change", updatePasswordFields);
        field("wifiApPasswordToggle").removeEventListener("click", togglePassword);
        field("wifiStaPasswordToggle").removeEventListener("click", togglePassword);
    }

    window.LinkGPages = window.LinkGPages || {};
    window.LinkGPages["link/wifi"] = {
        mount: mount,
        unmount: unmount
    };
})();
