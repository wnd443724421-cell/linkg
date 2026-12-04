(function () {
    "use strict";

    let mounted = false;
    let sessionSerial = 0;
    let busy = false;
    let saved = null;
    let minRtt = 10;
    let maxRtt = 200;

    function field(id)
    {
        return document.getElementById("switchPolicy" + id);
    }

    function validSession(session)
    {
        return mounted && session === sessionSerial;
    }

    function message(text, tone)
    {
        field("Message").textContent = text;
        field("Message").className = tone || "";
    }

    function normalize(data)
    {
        const config = data && data.switch_policy && data.switch_policy.realtime_protection;

        if (!config || typeof config.enabled !== "boolean" ||
            !Number.isInteger(data.rtt_min_ms) || !Number.isInteger(data.rtt_max_ms) ||
            data.rtt_min_ms <= 0 || data.rtt_min_ms > data.rtt_max_ms ||
            !Number.isInteger(config.rtt_threshold_ms) ||
            config.rtt_threshold_ms < data.rtt_min_ms || config.rtt_threshold_ms > data.rtt_max_ms)
        {
            throw new Error("设备返回的策略配置无效");
        }

        return {
            config: {enabled: config.enabled, rtt_threshold_ms: config.rtt_threshold_ms},
            min: data.rtt_min_ms,
            max: data.rtt_max_ms
        };
    }

    function draft()
    {
        const raw = field("Threshold").value;
        const value = Number(raw);

        if (!/^[0-9]+$/.test(raw) || !Number.isInteger(value) || value < minRtt || value > maxRtt)
        {
            return null;
        }

        return {enabled: field("Enabled").checked, rtt_threshold_ms: value};
    }

    function changed(config)
    {
        return saved !== null && config !== null &&
               (saved.enabled !== config.enabled || saved.rtt_threshold_ms !== config.rtt_threshold_ms);
    }

    function controls()
    {
        const editable = !busy && saved !== null;
        const config = editable ? draft() : null;

        field("Enabled").disabled = !editable;
        field("Threshold").disabled = !editable || !field("Enabled").checked;
        field("ApplyButton").disabled = !editable || !changed(config);
        field("ResetButton").disabled = !editable || (config !== null && !changed(config));

        if (editable && config === null)
        {
            field("Threshold").setAttribute("aria-invalid", "true");
        }
        else
        {
            field("Threshold").removeAttribute("aria-invalid");
        }
    }

    function render(config)
    {
        field("Enabled").checked = config.enabled;
        field("Threshold").value = String(config.rtt_threshold_ms);
        field("Threshold").min = String(minRtt);
        field("Threshold").max = String(maxRtt);
        field("Range").textContent = minRtt + "～" + maxRtt + " ms";
    }

    function accept(data)
    {
        const result = normalize(data);

        saved = result.config;
        minRtt = result.min;
        maxRtt = result.max;
        render(saved);
    }

    async function loadConfig()
    {
        if (!mounted || busy)
        {
            return;
        }

        const session = sessionSerial;
        busy = true;
        saved = null;
        controls();
        message("正在读取配置…");

        try
        {
            const response = await LinkGSwitchPolicyApi.getConfig();
            if (!validSession(session)) { return; }
            accept(response.data);
            message("配置已读取");
        }
        catch (error)
        {
            if (!validSession(session)) { return; }
            message(error.message, "is-error");
        }
        finally
        {
            if (validSession(session))
            {
                busy = false;
                controls();
            }
        }
    }

    function onDraftChanged()
    {
        if (!mounted || busy || saved === null)
        {
            return;
        }

        // 关闭保护时保留合法的原阈值，避免禁用输入后无法保存关闭操作。
        if (!field("Enabled").checked && draft() === null)
        {
            field("Threshold").value = String(saved.rtt_threshold_ms);
        }

        const config = draft();
        controls();
        message(config === null ? "请输入 " + minRtt + "～" + maxRtt + " 的整数" :
                changed(config) ? "配置尚未保存" : "配置未修改", config === null ? "is-error" : "");
    }

    function resetConfig()
    {
        if (!mounted || busy || saved === null)
        {
            return;
        }

        render(saved);
        controls();
        message("已还原为当前配置");
    }

    async function applyConfig(event)
    {
        event.preventDefault();
        if (!mounted || busy || saved === null)
        {
            return;
        }

        const config = draft();
        if (!changed(config))
        {
            controls();
            return;
        }

        const session = sessionSerial;
        busy = true;
        controls();
        message("正在保存配置…");

        try
        {
            const response = await LinkGSwitchPolicyApi.setConfig(config);
            if (!validSession(session)) { return; }
            accept(response.data);
            message("策略配置已保存，无需重启", "is-success");
        }
        catch (error)
        {
            if (!validSession(session)) { return; }
            // 网络超时或设备错误均重新读取后再允许写入，避免误认保存结果。
            saved = null;
            message(error.message + "；请刷新确认保存结果", "is-error");
        }
        finally
        {
            if (validSession(session))
            {
                busy = false;
                controls();
            }
        }
    }

    function handleHelpOutsideClick(event)
    {
        const help = field("Help");

        if (help && help.open && !help.contains(event.target))
        {
            help.open = false;
        }
    }

    function handleHelpKeyDown(event)
    {
        const help = field("Help");

        if (event.key === "Escape" && help && help.open)
        {
            help.open = false;
            if (help.contains(document.activeElement))
            {
                help.querySelector("summary").focus();
            }
        }
    }

    function mount()
    {
        if (mounted) { return; }

        mounted = true;
        sessionSerial++;
        busy = false;
        saved = null;

        document.addEventListener("click", handleHelpOutsideClick);
        document.addEventListener("keydown", handleHelpKeyDown);
        field("Form").addEventListener("submit", applyConfig);
        field("Form").addEventListener("input", onDraftChanged);
        field("Form").addEventListener("change", onDraftChanged);
        field("ResetButton").addEventListener("click", resetConfig);
        loadConfig();
    }

    function unmount()
    {
        if (!mounted) { return; }
        mounted = false;
        sessionSerial++;
        saved = null;

        document.removeEventListener("click", handleHelpOutsideClick);
        document.removeEventListener("keydown", handleHelpKeyDown);
        field("Form").removeEventListener("submit", applyConfig);
        field("Form").removeEventListener("input", onDraftChanged);
        field("Form").removeEventListener("change", onDraftChanged);
        field("ResetButton").removeEventListener("click", resetConfig);
    }

    function refresh()
    {
        if (!mounted || busy) { return; }
        if (saved !== null && (draft() === null || changed(draft())))
        {
            message("已保留未保存的策略修改");
            return;
        }
        return loadConfig();
    }

    window.LinkGSwitchPolicyPanel = {
        mount: mount,
        unmount: unmount,
        refresh: refresh
    };
})();
