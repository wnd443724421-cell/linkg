(function () {
    "use strict";

    const REFRESH_MS = 1000;
    const CLASSES = [{key: "realtime", label: "实时业务"}, {key: "video", label: "视频业务"}, {key: "data", label: "普通数据"}];
    const ACCESS = ["wifi", "cellular"];
    let mounted = false;
    let session = 0;
    let activeRequest = null;
    let timer = null;
    let role = "";
    let mode = "collapsed";
    let selectedNode = null;
    let offlineNoticeNode = null;
    let snapshot = null;
    let snapshotAt = 0;
    const cards = new Map();
    const tabs = new Map();

    function field(id)
    {
        return document.getElementById(id);
    }

    function element(tag, className, text)
    {
        const node = document.createElement(tag);
        if (className) { node.className = className; }
        if (text != null) { node.textContent = text; }
        return node;
    }

    function number(value)
    {
        return typeof value === "number" && Number.isFinite(value);
    }

    function rate(value)
    {
        if (!number(value) || value < 0) { return "--"; }
        if (value >= 1000000000) { return (value / 1000000000).toFixed(2) + " Gbit/s"; }
        if (value >= 1000000) { return (value / 1000000).toFixed(2) + " Mbit/s"; }
        if (value >= 1000) { return (value / 1000).toFixed(1) + " Kbit/s"; }
        return Math.floor(value) + " bit/s";
    }

    function fresh(age, extra)
    {
        return number(age) && age >= 0 && age + extra <= 3000;
    }

    /**
     * 成员节点使用稳定DOM，周期刷新不替换页签或配置表单。
     */
    function createCard(id)
    {
        const card = element("article", "switch-member");
        const heading = element("h2", "switch-member-title");
        const content = element("div", "switch-member-content");
        const summaryRow = element("div", "switch-member-row");
        const qualityRow = element("div", "switch-member-row");
        const probeRow = element("div", "switch-member-row");
        const refs = {card: card, heading: heading, links: {}};
        card.dataset.node = String(id);
        card.append(heading, content);
        content.append(summaryRow, qualityRow, probeRow);

        ACCESS.forEach(function (access) {
            const name = access === "wifi" ? "Wi-Fi" : "5G";
            const summary = element("section", "switch-status-link-card");
            const head = element("div", "switch-status-link-header");
            const badge = element("span", "switch-status-badge", "待观测");
            const services = element("div", "switch-status-services");
            const quality = element("section", "switch-member-quality");
            const metrics = element("dl", "switch-status-metrics");
            const probes = element("section", "switch-member-probes");
            const table = element("table", "switch-status-probe-table");
            const thead = element("thead");
            const tr = element("tr");
            const tbody = element("tbody");
            const values = [];
            const probeValues = {};
            const labels = [access === "wifi" ? "信号强度" : "对端信号", "发送速率", "接收速率", "上行丢包率", "下行丢包率"];

            head.append(element("h3", "", name + " 链路"), badge);
            summary.append(head, services);
            quality.append(element("h3", "page-card-title", name + " 质量"), metrics);
            const metricHints = [access === "wifi" ? "本机接收此节点的 Wi-Fi 信号强度" : "此节点自身蜂窝模组的信号强度", "本机通过此链路发往该节点的速率", "本机通过此链路收到该节点数据的速率", "STA 发往 AP，由 AP 接收端统计", "AP 发往 STA，由 STA 接收端统计"];
            labels.forEach(function (label, index) {
                const row = element("div");
                const value = element("dd", "", "--");
                const term = element("dt", "", label);
                term.title = metricHints[index];
                row.append(term, value);
                metrics.appendChild(row);
                values.push(value);
            });
            ["业务类别", "可达状态", "往返时延"].forEach(function (label) {
                const th = element("th", "", label);
                th.scope = "col";
                tr.appendChild(th);
            });
            thead.appendChild(tr);
            CLASSES.forEach(function (traffic) {
                const row = element("tr");
                const th = element("th", "", traffic.label);
                const state = element("td", "", "待观测");
                const rtt = element("td", "", "--");
                th.scope = "row";
                row.append(th, state, rtt);
                tbody.appendChild(row);
                probeValues[traffic.key] = {state: state, rtt: rtt};
            });
            table.setAttribute("aria-label", "节点 " + id + " " + name + " 业务探测");
            table.append(thead, tbody);
            probes.append(element("h3", "page-card-title", name + " 业务探测"), table);
            summaryRow.appendChild(summary);
            qualityRow.appendChild(quality);
            probeRow.appendChild(probes);
            refs.links[access] = {badge: badge, services: services, values: values, probes: probeValues};
        });
        return refs;
    }

    function renderServices(container, plan, access)
    {
        const fragment = document.createDocumentFragment();
        let count = 0;
        CLASSES.forEach(function (traffic) {
            const entry = plan && plan.services ? plan.services[traffic.key] : null;
            if (!entry || (entry.mode !== "single" && entry.mode !== "redundant")) { return; }
            const primary = entry.primary === access;
            const redundant = entry.mode === "redundant" && entry.secondary !== entry.primary;
            if (!primary && !(redundant && entry.secondary === access)) { return; }
            fragment.appendChild(element("span", "switch-status-service" + (redundant ? " is-redundant" : ""), traffic.label + (redundant ? " · 冗余" : "")));
            count++;
        });
        if (!count)
        {
            fragment.appendChild(element("span", "switch-status-service-empty", plan && plan.valid ? "暂无承载业务" : "暂无业务分配"));
        }
        container.replaceChildren(fragment);
    }

    function renderLoss(node, loss, extra)
    {
        const valid = loss && (loss.state === "sampled" || loss.state === "idle") && number(loss.loss_permille) && fresh(loss.age_ms, extra);
        node.textContent = valid ? (loss.loss_permille / 10).toFixed(1) + "%" : "--";
    }

    /**
     * 5G只认peer_modem来源，缺失时不使用本机信号补位。
     */
    function renderLink(refs, data, access, plan, extra)
    {
        const link = data || {};
        const valid = extra <= 3000 && link.state && link.state !== "pending";
        const available = valid && link.state === "available";
        refs.badge.textContent = !valid ? "待观测" : link.state === "disabled" ? "未启用" : available ? "可用" : "不可用";
        refs.badge.className = "switch-status-badge" + (available ? " is-online" : valid && link.state !== "disabled" ? " is-offline" : "");
        renderServices(refs.services, plan, access);
        const signal = link.signal || {};
        const signalFresh = access === "cellular" ? signal.source === "peer_modem" && number(signal.age_ms) && signal.age_ms + extra <= 15000 : fresh(signal.age_ms, extra);
        refs.values[0].textContent = signal.valid && number(signal.dbm) && extra <= 3000 && signalFresh ? signal.dbm + " dBm" : "--";
        const traffic = link.traffic || {};
        const trafficFresh = traffic.valid && fresh(traffic.age_ms, extra);
        refs.values[1].textContent = trafficFresh ? rate(traffic.tx_bps) : "--";
        refs.values[2].textContent = trafficFresh ? rate(traffic.rx_bps) : "--";
        renderLoss(refs.values[3], link.loss && link.loss.uplink, extra);
        renderLoss(refs.values[4], link.loss && link.loss.downlink, extra);
        CLASSES.forEach(function (trafficClass) {
            const probe = link.probes && link.probes[trafficClass.key];
            const cells = refs.probes[trafficClass.key];
            const known = probe && fresh(probe.age_ms, extra) && probe.state !== "pending";
            const reachable = known && probe.state === "reachable";
            cells.state.textContent = !known ? "待观测" : reachable ? "可达" : "不可达";
            cells.state.className = !known ? "" : reachable ? "is-reachable" : "is-unreachable";
            cells.rtt.textContent = reachable && number(probe.rtt_us) ? (probe.rtt_us / 1000).toFixed(probe.rtt_us < 10000 ? 2 : 1) + " ms" : "--";
        });
    }

    function clearMemberNotice()
    {
        offlineNoticeNode = null;
        field("switchStatusMemberNotice").textContent = "";
    }

    function setRole(nextRole)
    {
        if (nextRole === role) { return; }
        role = nextRole;
        selectedNode = null;
        clearMemberNotice();
        mode = "collapsed";
        cards.clear();
        tabs.clear();
        field("switchStatusMemberTabs").replaceChildren();
        field("switchStatusMemberCards").replaceChildren();
        const policy = field("switchPolicyPanel");
        policy.hidden = role !== "sta";
        if (role === "sta") { LinkGSwitchPolicyPanel.mount(); }
        else { LinkGSwitchPolicyPanel.unmount(); }
    }

    function renderMembers()
    {
        if (!snapshot) { return; }
        const members = snapshot.members.slice().sort(function (a, b) { return a.node_id - b.node_id; });
        const ids = new Set(members.map(function (member) { return member.node_id; }));
        const ap = role === "ap";
        const extra = Math.max(0, Date.now() - snapshotAt);
        const tabRoot = field("switchStatusMemberTabs");
        const cardRoot = field("switchStatusMemberCards");
        if (ids.has(offlineNoticeNode)) { clearMemberNotice(); }
        if (!ids.has(selectedNode))
        {
            const old = selectedNode;
            selectedNode = members.length ? members[0].node_id : null;
            if (old != null)
            {
                offlineNoticeNode = old;
                field("switchStatusMemberNotice").textContent = "节点 " + old + " 已离线" + (selectedNode != null ? "，已切换至节点 " + selectedNode : "");
            }
        }
        cards.forEach(function (entry, id) {
            if (!ids.has(id)) { entry.card.remove(); cards.delete(id); }
        });
        tabs.forEach(function (button, id) {
            if (!ids.has(id)) { button.remove(); tabs.delete(id); }
        });
        members.forEach(function (member, index) {
            let refs = cards.get(member.node_id);
            if (!refs) { refs = createCard(member.node_id); cards.set(member.node_id, refs); }
            refs.heading.textContent = "节点 " + member.node_id;
            refs.heading.hidden = !ap;
            refs.card.setAttribute("aria-label", (ap ? "STA 节点 " : "AP 节点 ") + member.node_id + " 的链路详情");
            refs.card.hidden = ap && mode === "collapsed" && selectedNode !== member.node_id;
            if (cardRoot.children[index] !== refs.card) { cardRoot.insertBefore(refs.card, cardRoot.children[index] || null); }
            ACCESS.forEach(function (access) { renderLink(refs.links[access], member[access], access, member.plan, extra); });
            let button = tabs.get(member.node_id);
            if (!button)
            {
                button = element("button", "switch-member-tab", "节点 " + member.node_id);
                button.type = "button";
                button.dataset.node = String(member.node_id);
                button.setAttribute("role", "tab");
                tabs.set(member.node_id, button);
            }
            const selected = selectedNode === member.node_id;
            button.classList.toggle("is-selected", selected);
            button.setAttribute("aria-selected", String(selected));
            button.tabIndex = selected ? 0 : -1;
            if (tabRoot.children[index] !== button) { tabRoot.insertBefore(button, tabRoot.children[index] || null); }
        });
        field("switchStatusMemberTools").hidden = !ap;
        tabRoot.hidden = !ap || mode === "expanded" || !members.length;
        field("switchStatusMemberEmpty").hidden = members.length > 0;
        field("switchStatusMemberEmpty").textContent = ap ? "暂无已连接的成员节点" : "等待连接 AP";
        field("switchStatusMemberCollapsed").classList.toggle("is-selected", mode === "collapsed");
        field("switchStatusMemberExpanded").classList.toggle("is-selected", mode === "expanded");
        field("switchStatusMemberCollapsed").setAttribute("aria-pressed", String(mode === "collapsed"));
        field("switchStatusMemberExpanded").setAttribute("aria-pressed", String(mode === "expanded"));
        field("switchStatusRole").textContent = ap ? "AP" : "STA";
        field("switchStatusOverall").textContent = members.length ? "已连接" : ap ? "等待 STA 接入" : "等待连接 AP";
        field("switchStatusPeerSummary").textContent = ap ? members.length + " 个 STA" : members.length ? "AP 节点 " + members[0].node_id : "";
        field("switchStatusPeerSummary").hidden = !field("switchStatusPeerSummary").textContent;
        field("switchStatusSummary").hidden = false;
        field("switchStatusMembersSection").hidden = false;
    }

    function renderStatus(data)
    {
        if (!data || data.schema_version !== 2 || (data.role !== "ap" && data.role !== "sta") || !Array.isArray(data.members) || data.members.length !== data.member_count || data.members.length > 16)
        {
            throw new Error("成员链路状态响应无效");
        }
        const ids = new Set();
        data.members.forEach(function (member) {
            if (!member || !Number.isInteger(member.node_id) || member.node_id < 1 || member.node_id > 254 || ids.has(member.node_id))
            {
                throw new Error("成员节点编号无效");
            }
            ids.add(member.node_id);
        });
        setRole(data.role);
        snapshot = data;
        snapshotAt = Date.now();
        renderMembers();
    }

    function chooseNode(id, focus)
    {
        if (!snapshot || !snapshot.members.some(function (member) { return member.node_id === id; })) { return; }
        selectedNode = id;
        clearMemberNotice();
        renderMembers();
        if (focus && tabs.has(id))
        {
            tabs.get(id).focus();
            tabs.get(id).scrollIntoView({block: "nearest", inline: "nearest"});
        }
    }

    function handleNodeClick(event)
    {
        const button = event.target.closest("[data-node]");
        if (button) { chooseNode(Number(button.dataset.node), true); }
    }

    function handleNodeKey(event)
    {
        if (!snapshot || !snapshot.members.length) { return; }
        const ids = snapshot.members.map(function (member) { return member.node_id; }).sort(function (a, b) { return a - b; });
        let index = ids.indexOf(selectedNode);
        if (event.key === "ArrowRight") { index = (index + 1) % ids.length; }
        else if (event.key === "ArrowLeft") { index = (index - 1 + ids.length) % ids.length; }
        else if (event.key === "Home") { index = 0; }
        else if (event.key === "End") { index = ids.length - 1; }
        else { return; }
        event.preventDefault();
        chooseNode(ids[index], true);
    }

    function collapse()
    {
        mode = "collapsed";
        renderMembers();
    }

    function expand()
    {
        mode = "expanded";
        renderMembers();
    }

    function refreshState(text, state, busy)
    {
        field("switchStatusRefreshText").textContent = text;
        field("switchStatusRefreshIndicator").className = "switch-status-refresh-dot " + state;
        field("switchStatusRefreshButton").disabled = busy;
    }

    async function refresh(token)
    {
        if (!mounted || token !== session || activeRequest === token) { return; }
        activeRequest = token;
        refreshState("正在读取状态…", "is-warning", true);
        try
        {
            const response = await LinkGSwitchStatusApi.get();
            if (!mounted || token !== session) { return; }
            renderStatus(response.data);
            refreshState("已更新", "is-online", false);
        }
        catch (error)
        {
            if (mounted && token === session)
            {
                renderMembers();
                refreshState(snapshot ? "读取失败，显示上次结果" : "读取失败，正在重试", "is-offline", false);
            }
        }
        finally
        {
            if (activeRequest === token) { activeRequest = null; }
            if (mounted && token === session)
            {
                clearTimeout(timer);
                timer = setTimeout(function () { refresh(token); }, REFRESH_MS);
            }
        }
    }

    function handleRefresh()
    {
        if (role === "sta") { LinkGSwitchPolicyPanel.refresh(); }
        clearTimeout(timer);
        refresh(session);
    }

    function mount()
    {
        if (mounted) { return; }
        mounted = true;
        session++;
        role = "";
        mode = "collapsed";
        selectedNode = null;
        snapshot = null;
        activeRequest = null;
        field("switchPolicyPanel").hidden = true;
        field("switchStatusRefreshButton").addEventListener("click", handleRefresh);
        field("switchStatusMemberTabs").addEventListener("click", handleNodeClick);
        field("switchStatusMemberTabs").addEventListener("keydown", handleNodeKey);
        field("switchStatusMemberCollapsed").addEventListener("click", collapse);
        field("switchStatusMemberExpanded").addEventListener("click", expand);
        refresh(session);
    }

    function unmount()
    {
        if (!mounted) { return; }
        mounted = false;
        session++;
        activeRequest = null;
        clearTimeout(timer);
        timer = null;
        LinkGSwitchPolicyPanel.unmount();
        field("switchStatusRefreshButton").removeEventListener("click", handleRefresh);
        field("switchStatusMemberTabs").removeEventListener("click", handleNodeClick);
        field("switchStatusMemberTabs").removeEventListener("keydown", handleNodeKey);
        field("switchStatusMemberCollapsed").removeEventListener("click", collapse);
        field("switchStatusMemberExpanded").removeEventListener("click", expand);
        cards.clear();
        tabs.clear();
    }

    window.LinkGPages = window.LinkGPages || {};
    window.LinkGPages["switch/status"] = {mount: mount, unmount: unmount};
})();
