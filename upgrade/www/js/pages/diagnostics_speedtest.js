(function () {
    "use strict";

    const REFRESH_INTERVAL_MS = 1000;
    // 2026-12-04：研发主机完成TCP/UDP双向数据传输验证。
    const PUBLIC_SERVERS = {
        public: {host: "116.169.118.91", port: 5201},
        nanjing: {host: "114.230.93.99", port: 5201},
        zhengzhou: {host: "123.53.44.221", port: 5201}
    };
    const SVG_NS = "http://www.w3.org/2000/svg";
    const STATE_TEXT = {
        idle: "尚未执行",
        starting: "准备中",
        listening: "等待连接",
        running: "测试中",
        completed: "已完成",
        failed: "测试失败",
        cancelled: "已停止"
    };

    let root = null;
    let timer = null;
    let session = 0;
    let activeJobId = 0;
    let selectedMode = "client";
    let selectedTarget = "cellular";
    let drafts = {};
    let results = {};
    const FORM_FIELDS = ["speedtestServerMode", "speedtestServer", "speedtestPort", "speedtestProtocol",
                         "speedtestDuration", "speedtestBandwidth",
                         "speedtestPacket", "speedtestListenPort"];
    let statusBusy = false;
    let statusRequest = 0;
    let actionBusy = false;
    let lastStatus = null;
    let lastChartKey = "";
    let loadedInitially = false;
    let localOverlayAddress = "";
    let localAddressBusy = false;

    /**
     * 获取当前页面节点。
     */
    function field(id)
    {
        return root ? root.querySelector("#" + id) : null;
    }

    /**
     * 判断设备上的任务是否仍占用Worker。
     */
    function active(state)
    {
        return state === "starting" || state === "running" || state === "listening";
    }

    /**
     * 格式化速率，避免无效数据误显示为零。
     */
    function formatMbps(value)
    {
        const number = Number(value);
        return Number.isFinite(number) && number >= 0 ? number.toFixed(2) : "—";
    }

    /**
     * 显示交互消息。
     */
    function setMessage(message, error)
    {
        const element = field("speedtestMessage");
        if (element)
        {
            element.textContent = message;
            element.classList.toggle("is-error", !!error);
        }
    }

    function emptyStatus()
    {
        return {job_id: 0, state: "idle", target: selectedTarget, mode: selectedMode, samples: []};
    }

    function saveDraft()
    {
        const draft = {mode: selectedMode};
        FORM_FIELDS.forEach(id => { draft[id] = field(id).value; });
        drafts[selectedTarget] = draft;
    }

    function showTarget(target)
    {
        selectedTarget = target;
        const cellular = target === "cellular";
        const draft = drafts[target];
        field("speedtestRoleTabs").hidden = cellular;
        field("speedtestPublicField").hidden = !cellular;
        field("speedtestTargetCellular").classList.toggle("is-selected", cellular);
        field("speedtestTargetLinkg").classList.toggle("is-selected", !cellular);
        field("speedtestTargetCellular").setAttribute("aria-pressed", String(cellular));
        field("speedtestTargetLinkg").setAttribute("aria-pressed", String(!cellular));
        field("speedtestConfigTitle").textContent = cellular ? "蜂窝测速配置" : "LinkG 测速配置";
        field("speedtestScopeHint").textContent = cellular ?
            "本机蜂窝网络 ↔ 公共或自定义服务器" : "本机 ↔ 对端组网地址 · 承载链路由当前策略决定";
        field("speedtestServerLabel").textContent = cellular ? "服务器地址" : "对端组网地址";
        field("speedtestServer").placeholder = cellular ? "请输入服务器地址" : "请输入对端组网地址";
        if (draft)
        {
            FORM_FIELDS.forEach(id => { field(id).value = draft[id]; });
        }
        else
        {
            field("speedtestServerMode").value = cellular ? "public" : "custom";
            field("speedtestServer").value = cellular ? PUBLIC_SERVERS.public.host : "";
            field("speedtestPort").value = cellular ? "5201" : "5600";
        }
        showMode(cellular ? "client" : draft ? draft.mode : "client");
    }

    function changeTarget(target)
    {
        if (actionBusy || (lastStatus && active(lastStatus.state)) || target === selectedTarget) { return; }
        saveDraft();
        showTarget(target);
        renderStatus(results[target] && results[target].mode === selectedMode ? results[target] : emptyStatus());
    }

    function onTargetCellular() { changeTarget("cellular"); }
    function onTargetLinkg() { changeTarget("linkg"); }

    /**
     * 未启动时显示运行组网地址与配置端口，运行时优先显示实际绑定地址。
     */
    function renderListenAddress()
    {
        if (!root || selectedMode !== "server") { return; }
        if (lastStatus && lastStatus.mode === "server" && active(lastStatus.state) && lastStatus.bind_address)
        {
            field("speedtestListenAddress").textContent = lastStatus.bind_address + ":" + lastStatus.port;
            return;
        }

        const port = Number(field("speedtestListenPort").value);
        field("speedtestListenAddress").textContent = !localOverlayAddress ?
            (localAddressBusy ? "正在获取组网IP…" : "组网地址暂不可用") :
            Number.isInteger(port) && port >= 1 && port <= 65535 ?
                localOverlayAddress + ":" + port : "请输入有效监听端口";
    }

    /**
     * 读取本轮服务的运行地址，不使用待重启生效的保存配置。
     */
    async function refreshListenAddress(token)
    {
        if (!root || token !== session || selectedMode !== "server" || localAddressBusy) { return; }
        localAddressBusy = true;
        renderListenAddress();
        try
        {
            const response = await LinkGNetworkBasicApi.get();
            if (!root || token !== session) { return; }
            localOverlayAddress = response.data && response.data.running &&
                typeof response.data.running.virtual_ip === "string" ? response.data.running.virtual_ip : "";
        }
        catch (error)
        {
            if (root && token === session) { localOverlayAddress = ""; }
        }
        finally
        {
            if (root && token === session)
            {
                localAddressBusy = false;
                renderListenAddress();
            }
        }
    }

    /**
     * 同步模式页签与不同模式的配置区域。
     */
    function showMode(mode)
    {
        selectedMode = mode;
        const client = mode === "client";
        field("speedtestClientSettings").hidden = !client;
        field("speedtestServerSettings").hidden = client;
        field("speedtestModeClient").classList.toggle("is-selected", client);
        field("speedtestModeServer").classList.toggle("is-selected", !client);
        field("speedtestModeClient").setAttribute("aria-pressed", String(client));
        field("speedtestModeServer").setAttribute("aria-pressed", String(!client));
        field("speedtestStart").textContent = client ? "开始测速" : "启动监听";
        field("speedtestStop").textContent = client ? "取消测速" : "停止监听";
        field("speedtestProgressWrap").hidden = !client;
        if (!client)
        {
            refreshListenAddress(session);
            renderListenAddress();
        }
        updateControls();
    }

    /**
     * 显示协议相关字段并同步默认公共服务器端口。
     */
    function toggleSettings()
    {
        const preset = selectedTarget === "cellular" ? PUBLIC_SERVERS[field("speedtestServerMode").value] : null;
        const udp = field("speedtestProtocol").value === "udp";
        const locked = actionBusy || (lastStatus && active(lastStatus.state));

        field("speedtestServer").disabled = !!preset || !!locked;
        field("speedtestPort").disabled = !!preset || !!locked;
        field("speedtestBandwidthField").hidden = !udp;
        field("speedtestPacketField").hidden = !udp;
        field("speedtestPortHint").textContent = selectedTarget === "linkg" ?
            "使用对端的组网地址，测试当前切换策略下的链路。" :
            (preset ? "公共节点繁忙时可切换服务器重试。" : "填写支持 iperf3 的服务器地址与端口。");
        if (preset)
        {
            field("speedtestServer").value = preset.host;
            const sameJob = lastStatus && active(lastStatus.state) &&
                lastStatus.target === selectedTarget && lastStatus.server === preset.host;
            field("speedtestPort").value = String(sameJob ? lastStatus.port : preset.port);
        }
    }

    /**
     * 根据任务状态设置操作按钮和输入控件。
     */
    function updateControls()
    {
        if (!root)
        {
            return;
        }
        const running = !!lastStatus && active(lastStatus.state);
        const locked = running || actionBusy;
        const ids = ["speedtestServerMode", "speedtestProtocol", "speedtestDuration",
                     "speedtestBandwidth", "speedtestPacket", "speedtestListenPort"];

        ids.forEach(function (id) {
            field(id).disabled = locked;
        });
        field("speedtestTargetCellular").disabled = locked;
        field("speedtestTargetLinkg").disabled = locked;
        field("speedtestModeClient").disabled = locked;
        field("speedtestModeServer").disabled = locked;
        field("speedtestStart").disabled = locked;
        field("speedtestStop").disabled = !running || actionBusy || !!(lastStatus && lastStatus.cancel_requested);
        toggleSettings();
    }

    /**
     * SVG网格和曲线由后端累计的区间样本直接绘制，无需第三方图表库。
     */
    function drawChart(samples, uploadSamples, phaseDuration)
    {
        const grid = field("speedtestChartGrid");
        const dots = field("speedtestChartDots");
        const line = field("speedtestChartLine");
        const area = field("speedtestChartArea");
        const uploadLine = field("speedtestChartUpload");
        const filter = items => Array.isArray(items) ? items.filter(function (item) {
            return Number.isFinite(Number(item.sec)) && Number.isFinite(Number(item.mbps)) &&
                   Number(item.sec) >= 0 && Number(item.mbps) >= 0;
        }) : [];
        const dual = phaseDuration > 0;
        const down = filter(samples).map(p => ({sec: dual ? Math.min(phaseDuration, Number(p.sec)) : p.sec, mbps: p.mbps}));
        const up = filter(uploadSamples);
        const valid = down.concat(up.map(p => ({sec: phaseDuration + Math.min(phaseDuration, Number(p.sec)), mbps: p.mbps})));
        const chartKey = String(phaseDuration || 0) + "/" + down.length + "/" +
            valid.map(p => Number(p.sec) + ":" + Number(p.mbps)).join("|");
        const w = 640;
        const h = 204;
        const left = 44;
        const right = 14;
        const top = 18;
        const bottom = 24;
        const plotW = w - left - right;
        const plotH = h - top - bottom;
        let maxY;
        let maxX;
        let positions;

        field("speedtestChartCount").textContent = valid.length ? valid.length + " 个区间样本" : "暂无统计样本";
        field("speedtestChartEmpty").hidden = valid.length > 0;
        if (chartKey === lastChartKey)
        {
            return;
        }
        lastChartKey = chartKey;
        grid.replaceChildren();
        dots.replaceChildren();
        line.setAttribute("d", "");
        uploadLine.setAttribute("d", "");
        area.setAttribute("d", "");
        if (!valid.length)
        {
            field("speedtestAxisStart").textContent = "0 秒";
            field("speedtestAxisEnd").textContent = dual ? phaseDuration * 2 + " 秒" : "时间 / 秒";
            return;
        }

        maxY = Math.max(1, Math.max.apply(null, valid.map(function (p) { return Number(p.mbps); })) * 1.2);
        maxX = dual ? phaseDuration * 2 : Math.max(1, Number(valid[valid.length - 1].sec));
        positions = valid.map(function (p) {
            const x = left + (Number(p.sec) / maxX) * plotW;
            const y = top + plotH - (Number(p.mbps) / maxY) * plotH;
            return {x: x, y: y};
        });

        for (let index = 0; index <= 3; index++)
        {
            const y = top + (plotH * index / 3);
            const horizontal = document.createElementNS(SVG_NS, "line");
            const label = document.createElementNS(SVG_NS, "text");
            horizontal.setAttribute("x1", String(left));
            horizontal.setAttribute("y1", String(y));
            horizontal.setAttribute("x2", String(w - right));
            horizontal.setAttribute("y2", String(y));
            horizontal.setAttribute("class", "speedtest-chart-grid");
            grid.appendChild(horizontal);
            label.setAttribute("x", "37");
            label.setAttribute("y", String(y + 4));
            label.setAttribute("text-anchor", "end");
            label.setAttribute("fill", "#8a98ac");
            label.setAttribute("font-size", "11");
            label.textContent = (maxY * (1 - index / 3)).toFixed(1);
            grid.appendChild(label);
        }

        const routeFor = points => points.map((p, index) =>
            (index === 0 ? "M " : "L ") + p.x.toFixed(2) + " " + p.y.toFixed(2)).join(" ");
        const downPoints = positions.slice(0, down.length);
        const upPoints = positions.slice(down.length);
        if (downPoints.length)
        {
            const route = routeFor(downPoints);
            const first = downPoints[0];
            const last = downPoints[downPoints.length - 1];
            line.setAttribute("d", route);
            area.setAttribute("d", route + " L " + last.x.toFixed(2) + " " + (top + plotH) +
                                       " L " + first.x.toFixed(2) + " " + (top + plotH) + " Z");
        }
        uploadLine.setAttribute("d", routeFor(upPoints));
        if (dual)
        {
            const separator = document.createElementNS(SVG_NS, "line");
            separator.setAttribute("x1", String(left + plotW / 2));
            separator.setAttribute("x2", String(left + plotW / 2));
            separator.setAttribute("y1", String(top));
            separator.setAttribute("y2", String(top + plotH));
            separator.setAttribute("class", "speedtest-chart-grid");
            grid.appendChild(separator);
        }
        positions.forEach(function (p, index) {
            if (positions.length > 24 && index % 3 !== 0 && index !== positions.length - 1)
            {
                return;
            }
            const circle = document.createElementNS(SVG_NS, "circle");
            circle.setAttribute("cx", p.x.toFixed(2));
            circle.setAttribute("cy", p.y.toFixed(2));
            circle.setAttribute("r", "3");
            circle.setAttribute("class", index >= down.length ? "speedtest-upload-dot" : "speedtest-chart-dots");
            dots.appendChild(circle);
        });
        field("speedtestAxisStart").textContent = "0 秒";
        field("speedtestAxisEnd").textContent = maxX.toFixed(1) + " 秒";
    }

    /**
     * 恢复后端当前客户端任务的实际配置。
     */
    function restoreClientSettings(status)
    {
        const preset = Object.keys(PUBLIC_SERVERS).find(key =>
            status.auto_port && PUBLIC_SERVERS[key].host === status.server);
        field("speedtestServerMode").value = preset || "custom";
        field("speedtestServer").value = status.server || "";
        field("speedtestPort").value = String(status.port);
        field("speedtestProtocol").value = status.protocol;

        const duration = Number(status.duration_sec);
        const durationField = field("speedtestDuration");
        if (Number.isInteger(duration) && duration >= 5 && duration <= 60)
        {
            if (!Array.from(durationField.options).some(option => Number(option.value) === duration))
            {
                const option = document.createElement("option");
                option.value = String(duration);
                option.textContent = duration + " 秒";
                durationField.appendChild(option);
            }
            durationField.value = String(duration);
        }
        if (Number.isFinite(Number(status.bandwidth_mbps)) && Number(status.bandwidth_mbps) >= 0.1)
        {
            field("speedtestBandwidth").value = String(status.bandwidth_mbps);
        }
        if (Number.isInteger(Number(status.packet_length)) && Number(status.packet_length) >= 200)
        {
            field("speedtestPacket").value = String(status.packet_length);
        }
    }

    /**
     * 同步设备状态，首次进入或发现新运行任务时恢复实际参数。
     */
    function showStatus(status)
    {
        const running = active(status.state);
        const restore = !loadedInitially || (running && (!lastStatus || lastStatus.job_id !== status.job_id));
        lastStatus = status;
        activeJobId = Number(status.job_id) || 0;
        if (activeJobId > 0)
        {
            results[status.target] = status;
            if (restore)
            {
                if (loadedInitially) { saveDraft(); }
                showTarget(status.target);
                if (status.mode !== "server") { restoreClientSettings(status); }
                showMode(status.mode);
            }
        }
        loadedInitially = true;
        const visible = status.target === selectedTarget ? status : results[selectedTarget];
        renderStatus(visible && visible.mode === selectedMode ? visible : emptyStatus(), restore);
        updateControls();
    }

    /**
     * 双向结果仅展示已完成方向的接收端均速，分别提示UDP发送达标及丢包情况。
     */
    function renderPairResult(prefix, result, protocol, bandwidth)
    {
        const valid = !!result && result.completed;
        field("speedtest" + prefix + "Average").textContent = valid ? formatMbps(result.average_mbps) + " Mbps" : "—";
        const details = [];
        if (valid && result.port)
        {
            details.push("端口 " + result.port);
        }
        if (valid && protocol === "udp")
        {
            if (result.sender_valid)
            {
                details.push("发送 " + formatMbps(result.sender_mbps) + " Mbps");
                if (Number(result.sender_mbps) < bandwidth * 0.95)
                {
                    details.push("未达到目标速率");
                }
            }
            details.push("未接收率 " + (result.packet_loss_valid ? Number(result.packet_loss_percent).toFixed(2) + "%" : "—"));
        }
        field("speedtest" + prefix + "Detail").textContent = details.join(" · ");
    }

    function renderStatus(status, restore)
    {
        const activeJobId = Number(status.job_id) || 0;
        const running = active(status.state);
        const server = status.mode === "server";
        const duration = Number(status.duration_sec) || 0;
        const pair = !server && (status.bidirectional === true || !activeJobId);
        const upload = status.direction === "upload";
        const download = status.download || {};
        const samples = status.samples || [];
        const phaseSeconds = pair ? Math.min(duration, Math.floor(samples.length ? Number(samples[samples.length - 1].sec) || 0 : 0)) :
            Math.min(duration, Math.floor((Number(status.elapsed_ms) || 0) / 1000));
        const totalDuration = pair ? duration * 2 : duration;
        const seconds = status.state === "completed" ? totalDuration :
            (pair && download.completed ? duration : 0) + (pair && download.completed && !upload ? 0 : phaseSeconds);
        const progress = totalDuration ? Math.min(100, Math.round(seconds * 100 / totalDuration)) : 0;
        field("speedtestPairResults").hidden = !pair;
        field("speedtestAverageRow").hidden = pair;
        field("speedtestChartLegend").hidden = !pair;
        if (pair)
        {
            renderPairResult("Download", download, status.protocol, Number(status.bandwidth_mbps));
            renderPairResult("Upload", {...status, completed: upload && status.state === "completed" && status.average_valid},
                             status.protocol, Number(status.bandwidth_mbps));
        }
        const hasSamples = Array.isArray(status.samples) && status.samples.length > 0;
        const state = field("speedtestState");

        field("speedtestResultTitle").textContent = selectedTarget === "cellular" ?
            "蜂窝测速结果" : "LinkG 测速结果";
        state.textContent = pair && running ? (upload ? "上行测试中" : "下行测试中") : (STATE_TEXT[status.state] || "未知状态");
        state.className = "speedtest-state" + (running ? " is-active" : status.state === "completed" ? " is-success" :
                          status.state === "failed" ? " is-error" : "");
        field("speedtestJobLabel").textContent = server ? "服务会话 / 任务" : "测试任务";
        field("speedtestJob").textContent = activeJobId ? (server ?
            "#" + (status.session_id || 0) + " / #" + activeJobId : "#" + activeJobId) : "—";
        field("speedtestCurrentLabel").textContent = server ? "服务端本地区间速率" :
            (pair ? (upload ? "当前上行发送速率" : "当前下行接收速率") : (status.rate_is_sender ? "当前发送速率" : "当前接收速率"));
        field("speedtestCurrent").textContent = hasSamples ? formatMbps(status.current_mbps) : "—";
        field("speedtestRateHint").textContent = server ?
            (!running ? "服务端已停止，保留最近会话统计" :
                status.server_connected ? "客户端已接入，展示本机每秒区间统计" : "等待组网客户端连接") :
            (status.rate_is_sender ? "本机每秒发送统计，非远端实时接收速率" : "每秒更新本机接收区间统计");
        field("speedtestProgressText").textContent = seconds + " / " + totalDuration + " 秒";
        field("speedtestProgressBar").style.width = (status.state === "completed" ? 100 : progress) + "%";
        field("speedtestProgress").setAttribute("aria-valuenow", String(status.state === "completed" ? 100 : progress));
        field("speedtestAverageLabel").textContent = server ?
            (status.average_is_sender ? "最近会话本机发送均速" : "最近会话接收平均带宽") : "最终平均接收带宽";
        field("speedtestAverage").textContent = status.average_valid ? formatMbps(status.average_mbps) + " Mbps" : "—";
        field("speedtestLossRow").hidden = pair || (server ? !status.packet_loss_valid : status.protocol !== "udp");
        field("speedtestLoss").textContent = status.packet_loss_valid ? Number(status.packet_loss_percent).toFixed(2) + "%" : "—";
        field("speedtestActualPort").textContent = activeJobId ? String(status.port) : "—";
        field("speedtestResultHint").textContent = server ?
            "服务端持续监听，每个客户端测试结束后保留该会话的曲线与平均值。" :
            "实时为本机区间速率；最终带宽优先使用远端或本机接收端汇总。";
        if (!pair && status.sender_valid)
        {
            field("speedtestResultHint").textContent += " 实际发送总速率 " + formatMbps(status.sender_mbps) + " Mbps。";
        }
        if (!pair && status.packet_loss_valid)
        {
            field("speedtestResultHint").textContent += " UDP未接收率包含端点、传输队列和无线链路的影响。";
        }
        if (server)
        {
            // 运行期间端口已锁定，可以跟随后端实际状态；停止后保留用户正在编辑的值。
            if (activeJobId && (running || restore))
            {
                field("speedtestListenPort").value = String(status.port);
            }
            renderListenAddress();
        }
        else if (status.auto_port && lastStatus && active(lastStatus.state) &&
                 status.target === selectedTarget && PUBLIC_SERVERS[field("speedtestServerMode").value])
        {
            field("speedtestPort").value = String(status.port);
        }
        if (pair)
        {
            field("speedtestResultHint").textContent = "依次测试下行和上行；最终均速使用接收端汇总，上行实时曲线为本机发送速率。";
            if (status.protocol === "udp")
            {
                field("speedtestResultHint").textContent += " 未接收率包含端点、传输队列和无线链路的影响。";
            }
            drawChart(download.completed ? download.samples : upload ? [] : status.samples,
                      upload ? status.samples : [], duration);
        }
        else
        {
            drawChart(status.samples || []);
        }
        if (status.message)
        {
            setMessage(pair && status.state === "failed" ? (upload ? "上行：" : "下行：") + status.message : status.message, status.state === "failed");
        }
        else if (running)
        {
            setMessage(status.cancel_requested ? "正在停止任务…" : "测速运行中…", false);
        }
        else if (status.state === "idle")
        {
            setMessage("尚未执行测试", false);
        }
        updateControls();
    }

    /**
     * 构建与后端结构严格对应的请求参数。
     */
    function makeParams()
    {
        if (selectedMode === "server")
        {
            const port = Number(field("speedtestListenPort").value);
            if (!Number.isInteger(port) || port < 1 || port > 65535)
            {
                throw new Error("监听端口必须为1至65535");
            }
            return {target: "linkg", mode: "server", port: port};
        }
        const preset = selectedTarget === "cellular" ? PUBLIC_SERVERS[field("speedtestServerMode").value] : null;
        const server = preset ? preset.host : field("speedtestServer").value.trim();
        const port = preset ? preset.port : Number(field("speedtestPort").value);
        const duration = Number(field("speedtestDuration").value);
        const protocol = field("speedtestProtocol").value;
        const params = {
            target: selectedTarget, mode: "client", server: server, port: port, auto_port: !!preset,
            protocol: protocol, direction: "both", duration_sec: duration
        };
        if (!server || server.length > 127 || !Number.isInteger(port) || port < 1 || port > 65535)
        {
            throw new Error("请填写有效的服务器地址和端口");
        }
        if (!Number.isInteger(duration) || duration < 5 || duration > 60)
        {
            throw new Error("测试时长必须在5至60秒之间");
        }
        if (protocol === "udp")
        {
            const bandwidth = Number(field("speedtestBandwidth").value);
            const packetLength = Number(field("speedtestPacket").value);
            if (!Number.isFinite(bandwidth) || bandwidth < 0.1 || bandwidth > 200)
            {
                throw new Error("UDP目标带宽必须为0.1至200Mbps");
            }
            if (!Number.isInteger(packetLength) || packetLength < 200 || packetLength > 1472)
            {
                throw new Error("UDP数据长度必须为200至1472字节");
            }
            params.bandwidth_mbps = bandwidth;
            params.packet_length = packetLength;
        }
        return params;
    }

    /**
     * 按最近任务ID查询设备状态；页面离开后不再轮询。
     */
    function scheduleRefresh(token)
    {
        if (!root || token !== session)
        {
            return;
        }
        clearTimeout(timer);
        timer = setTimeout(function () { refresh(token); }, REFRESH_INTERVAL_MS);
    }

    /**
     * 作废操作前仍在途的状态读取，防止旧结果覆盖新任务。
     */
    function invalidateStatus()
    {
        statusRequest++;
        statusBusy = false;
        clearTimeout(timer);
        timer = null;
    }

    /**
     * 周期读取由当前页面会话独立管理。
     */
    function reload()
    {
        if (!root || actionBusy || statusBusy) { return; }
        refreshListenAddress(session);
        refresh(session);
    }

    async function refresh(token)
    {
        if (root && token === session && !statusBusy)
        {
            await refreshOnce(token);
        }
    }

    /**
     * 立即刷新一次，在启动和停止后同步任务结果。
     */
    async function refreshOnce(token)
    {
        if (!root || token !== session)
        {
            return;
        }
        const request = ++statusRequest;
        statusBusy = true;
        field("speedtestRefresh").disabled = true;
        clearTimeout(timer);
        timer = null;
        try
        {
            const result = await LinkGSpeedtestApi.getStatus(activeJobId);
            if (root && token === session && request === statusRequest && result.data)
            {
                showStatus(result.data);
                if (!localOverlayAddress && selectedMode === "server" &&
                    !(lastStatus && active(lastStatus.state) && lastStatus.bind_address))
                {
                    refreshListenAddress(token);
                }
            }
        }
        catch (error)
        {
            if (root && token === session && request === statusRequest)
            {
                activeJobId = 0;
                localOverlayAddress = "";
                renderListenAddress();
                setMessage(error.message || "读取测速任务失败", true);
            }
        }
        finally
        {
            if (root && token === session && request === statusRequest)
            {
                statusBusy = false;
                field("speedtestRefresh").disabled = false;
                scheduleRefresh(token);
            }
        }
    }

    /**
     * 启动唯一测速任务。
     */
    async function startTest()
    {
        const token = session;
        let params;
        if (actionBusy || (lastStatus && active(lastStatus.state)))
        {
            return;
        }
        try
        {
            params = makeParams();
        }
        catch (error)
        {
            setMessage(error.message, true);
            return;
        }
        actionBusy = true;
        invalidateStatus();
        updateControls();
        setMessage(params.mode === "server" ? "正在启动组网iperf3服务器…" : "正在建立测速连接…", false);
        try
        {
            const result = await LinkGSpeedtestApi.start(params);
            if (!root || token !== session)
            {
                return;
            }
            activeJobId = Number(result.data.job_id) || 0;
            lastStatus = {job_id: activeJobId, target: selectedTarget, state: "starting", mode: selectedMode, cancel_requested: false};
            lastChartKey = "";
            await refreshOnce(token);
        }
        catch (error)
        {
            if (root && token === session)
            {
                setMessage(error.message || "启动测速失败", true);
            }
        }
        finally
        {
            if (root && token === session)
            {
                actionBusy = false;
                updateControls();
                if (!statusBusy)
                {
                    scheduleRefresh(token);
                }
            }
        }
    }

    /**
     * 请求后端结束当前子进程，不等待Web请求线程完成测试。
     */
    async function stopTest()
    {
        const token = session;
        if (actionBusy || !activeJobId || !lastStatus || !active(lastStatus.state))
        {
            return;
        }
        actionBusy = true;
        invalidateStatus();
        updateControls();
        setMessage("正在停止网络诊断任务…", false);
        try
        {
            await LinkGSpeedtestApi.stop(activeJobId);
            if (root && token === session)
            {
                lastStatus.cancel_requested = true;
                await refreshOnce(token);
            }
        }
        catch (error)
        {
            if (root && token === session)
            {
                setMessage(error.message || "停止任务失败", true);
            }
        }
        finally
        {
            if (root && token === session)
            {
                actionBusy = false;
                updateControls();
                if (!statusBusy)
                {
                    scheduleRefresh(token);
                }
            }
        }
    }

    /**
     * 同步服务器选项改变后的输入字段。
     */
    function handleServerChange()
    {
        const preset = PUBLIC_SERVERS[field("speedtestServerMode").value];
        field("speedtestServer").value = preset ? preset.host : "";
        field("speedtestPort").value = String(preset ? preset.port : 5201);
        toggleSettings();
    }

    /**
     * 挂载诊断页面并开始后台状态轮询。
     */
    function mount()
    {
        root = document.getElementById("speedtestPage");
        if (!root)
        {
            return;
        }
        session++;
        invalidateStatus();
        activeJobId = 0;
        actionBusy = false;
        lastStatus = null;
        lastChartKey = "";
        selectedMode = "client";
        selectedTarget = "cellular";
        drafts = {};
        results = {};
        loadedInitially = false;
        localOverlayAddress = "";
        localAddressBusy = false;
        field("speedtestListenPort").addEventListener("input", renderListenAddress);
        field("speedtestTargetCellular").addEventListener("click", onTargetCellular);
        field("speedtestTargetLinkg").addEventListener("click", onTargetLinkg);
        field("speedtestModeClient").addEventListener("click", onModeClient);
        field("speedtestModeServer").addEventListener("click", onModeServer);
        field("speedtestServerMode").addEventListener("change", handleServerChange);
        field("speedtestProtocol").addEventListener("change", toggleSettings);
        field("speedtestRefresh").addEventListener("click", reload);
        field("speedtestStart").addEventListener("click", startTest);
        field("speedtestStop").addEventListener("click", stopTest);
        showTarget("cellular");
        toggleSettings();
        drawChart([]);
        refresh(session);
    }

    /**
     * 切换到客户端配置。
     */
    function onModeClient()
    {
        if (!actionBusy && !(lastStatus && active(lastStatus.state)))
        {
            showMode("client");
            renderStatus(results[selectedTarget] && results[selectedTarget].mode === "client" ? results[selectedTarget] : emptyStatus());
        }
    }

    /**
     * 切换到服务端配置。
     */
    function onModeServer()
    {
        if (!actionBusy && !(lastStatus && active(lastStatus.state)))
        {
            showMode("server");
            renderStatus(results[selectedTarget] && results[selectedTarget].mode === "server" ? results[selectedTarget] : emptyStatus());
        }
    }

    /**
     * 页面卸载不停止设备后台测试；只回收Web轮询定时器。
     */
    function unmount()
    {
        if (!root)
        {
            return;
        }
        field("speedtestListenPort").removeEventListener("input", renderListenAddress);
        field("speedtestTargetCellular").removeEventListener("click", onTargetCellular);
        field("speedtestTargetLinkg").removeEventListener("click", onTargetLinkg);
        field("speedtestModeClient").removeEventListener("click", onModeClient);
        field("speedtestModeServer").removeEventListener("click", onModeServer);
        field("speedtestServerMode").removeEventListener("change", handleServerChange);
        field("speedtestProtocol").removeEventListener("change", toggleSettings);
        field("speedtestRefresh").removeEventListener("click", reload);
        field("speedtestStart").removeEventListener("click", startTest);
        field("speedtestStop").removeEventListener("click", stopTest);
        session++;
        invalidateStatus();
        actionBusy = false;
        root = null;
        lastStatus = null;
    }

    window.LinkGPages = window.LinkGPages || {};
    window.LinkGPages["diagnostics/speedtest"] = {mount: mount, unmount: unmount};
})();
