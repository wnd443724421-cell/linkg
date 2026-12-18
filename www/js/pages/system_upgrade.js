(function () {
    "use strict";

    const MAX_PACKAGE_BYTES = 64 * 1024 * 1024;
    const ACTIVE_POLL_INTERVAL_MS = 1000;
    const IDLE_POLL_INTERVAL_MS = 2000;
    const phases = {
        idle: "等待升级",
        verifying: "正在校验升级包",
        installing: "正在安装固件",
        flashing: "正在安装固件",
        rebooting: "设备正在重启",
        testing: "正在验证升级结果",
        completed: "升级成功",
        rolling_back: "正在恢复原版本",
        rolled_back: "升级失败，已恢复原版本",
        failed: "升级失败"
    };
    const finalStates = ["idle", "completed", "rolled_back", "failed"];

    let root = null;
    let controller = null;
    let timer = null;
    let generation = 0;
    let action = 0;
    let file = null;
    let uploaded = false;
    let working = false;
    let active = true;
    let connected = false;
    let polling = false;
    let releaseLoading = false;
    let release = null;
    let currentVersion = "";
    let phase = null;
    let lastTaskId = null;
    let uncertain = false;
    let localError = "";
    let lastUploadPercent = 0;
    let lastData = null;

    function field(name)
    {
        return root.querySelector("#upgrade" + name);
    }

    function valid(run)
    {
        return root !== null && run === generation;
    }

    function formatBytes(value)
    {
        return value < 1024 * 1024 ? (value / 1024).toFixed(1) + " KiB" :
            (value / (1024 * 1024)).toFixed(2) + " MiB";
    }

    function setState(label, percent, kind, note, busy = false)
    {
        const value = field("Phase");
        const bar = field("ProgressBar");
        const track = field("ProgressTrack");
        const indeterminate = percent === null;
        track.classList.toggle("is-busy", busy && !indeterminate);
        value.textContent = label;
        value.className = "upgrade-phase-value" + (kind ? " is-" + kind : "");
        field("PhaseDot").className = "upgrade-status-dot" + (kind ? " is-" + kind : "");
        field("Status").textContent = note || "";
        field("Status").className = "upgrade-notice" + (kind ? " is-" + kind : "");
        bar.className = "upgrade-progress-fill" + (kind ? " is-" + kind : "") +
            (indeterminate ? " is-indeterminate" : "");
        bar.style.width = indeterminate ? "38%" : percent === undefined ? "0%" : percent + "%";
        field("ProgressPercent").textContent = indeterminate ? "处理中" :
            percent === undefined ? "—" : percent + "%";
        if (indeterminate || percent === undefined)
        {
            track.removeAttribute("aria-valuenow");
            track.setAttribute("aria-valuetext", label);
        }
        else
        {
            track.setAttribute("aria-valuenow", String(percent));
            track.removeAttribute("aria-valuetext");
        }
    }

    function controls()
    {
        const blocked = working || active || !connected;
        field("Refresh").disabled = working || polling || releaseLoading;
        field("File").disabled = blocked;
        field("FilePicker").classList.toggle("is-disabled", blocked);
        field("Upload").disabled = blocked || file === null || uploaded;
        field("Start").disabled = blocked || !uploaded;
        field("Download").disabled = !release || !release.download_url;
    }

    function renderRelease()
    {
        field("Latest").textContent = releaseLoading ? "正在获取…" :
            release ? release.version : "暂不可用";
        let hint = "";
        if (release && currentVersion)
        {
            const a = /^v?(\d+)\.(\d+)\.(\d+)$/i.exec(currentVersion);
            const b = /^v?(\d+)\.(\d+)\.(\d+)$/i.exec(release.version);
            if (a && b)
            {
                for (let i = 1; i <= 3; i++)
                {
                    const diff = Number(b[i]) - Number(a[i]);
                    if (diff !== 0)
                    {
                        hint = diff > 0 ? "有新版本" : "当前版本较新";
                        break;
                    }
                }
                if (!hint) { hint = "已是最新版本"; }
            }
        }
        if (release && !release.download_url) { hint = "下载暂不可用"; }
        field("ReleaseHint").textContent = hint;
        field("ReleaseHint").className = hint === "已是最新版本" ? "is-current" : hint === "有新版本" ? "is-new" : "";
        let name = "暂无可下载固件";
        if (release && release.download_url)
        {
            const path = new URL(release.download_url).pathname;
            name = path.slice(path.lastIndexOf("/") + 1);
            try { name = decodeURIComponent(name); } catch (error) { /* 保留原文件名 */ }
        }
        field("DownloadName").textContent = name;
        controls();
    }

    async function loadRelease(run)
    {
        if (!valid(run) || releaseLoading) { return; }
        releaseLoading = true;
        release = null;
        renderRelease();
        try
        {
            const result = await LinkGUpgradeApi.latest(controller.signal);
            if (valid(run)) { release = result; }
        }
        catch (error)
        {
            if (valid(run)) { release = null; }
        }
        finally
        {
            if (valid(run))
            {
                releaseLoading = false;
                renderRelease();
            }
        }
    }

    function download()
    {
        if (release && release.download_url)
        {
            window.open(release.download_url, "_blank", "noopener,noreferrer");
        }
    }

    function renderLocal()
    {
        field("ErrorPanel").hidden = true;
        if (localError)
        {
            setState(uploaded ? "开始升级失败" : "操作失败", undefined, "error", localError);
        }
        else if (uploaded)
        {
            setState("等待开始升级", 100, "success", "升级包已上传，请点击开始升级。");
        }
        else if (file)
        {
            setState("等待上传", 0, "", "请选择上传升级包。");
        }
        else
        {
            setState("等待升级", 0, "", "升级期间请勿断电。");
        }
    }

    function renderStatus(data)
    {
        const state = data.upgrade_state;
        const failed = state === "failed" || state === "rolled_back";
        const failure = data.failure || {};
        const message = typeof data.message === "string" ? data.message : "";
        const cellular = message.includes("5G固件");
        let label = phases[state];
        let percent = undefined;
        let busy = false;
        let kind = "";
        let note = "升级期间请勿断电。";

        if (state === "completed")
        {
            percent = 100;
            kind = "success";
            note = "设备已完成升级。";
        }
        else if (failed)
        {
            kind = "error";
            note = state === "rolled_back" ? "设备已恢复原软件版本。" :
                cellular ? "5G固件处理失败；若烧录中断，请断电重启后重新上传升级包。" :
                "升级未完成，请检查升级包和设备状态。";
        }
        else if (state === "idle")
        {
            percent = 0;
        }
        else if (["rebooting", "testing", "rolling_back"].includes(state))
        {
            percent = state === "rolling_back" ? null : 99;
            busy = true;
            note = state === "rebooting" ? "设备连接可能暂时中断，请保持供电。" : "请保持设备供电。";
        }
        else
        {
            const messages = [
                "正在认证并解密升级包",
                "正在解压升级包", "正在校验升级包", "正在检查5G固件", "正在准备5G固件烧录",
                "正在烧录5G固件（预计进度）", "正在等待5G模组恢复", "正在恢复5G服务",
                "正在准备安装", "正在检查安装文件", "正在准备安装空间", "正在安装软件",
                "正在安装驱动", "正在安装管理页面", "正在保存安装文件", "软件安装完成",
                "正在检查系统镜像", "正在擦除系统镜像", "正在写入系统镜像", "正在校验系统镜像",
                "系统镜像处理完成", "正在更新系统文件", "正在完成安装"
            ];
            if (messages.includes(message)) { label = message; }
            else if (cellular) { label = "正在处理5G固件"; }
            percent = typeof data.progress === "number" && Number.isFinite(data.progress) ?
                Math.max(0, Math.min(99, Math.round(data.progress))) : null;
            busy = true;
        }

        // 先按设备原文识别阶段，再转换通用模块和服务的显示名称。
        if (label === "正在等待5G模组恢复") { label = "正在等待蜂窝模块恢复"; }
        if (label === "正在恢复5G服务") { label = "正在恢复蜂窝网络服务"; }
        setState(label, percent, kind, note, busy);
        field("ErrorPanel").hidden = !failed;
        if (failed)
        {
            const code = Number.isInteger(failure.error_code) ? failure.error_code : data.error_code;
            field("ErrorText").textContent = [failure.failure_reason || message,
                failure.failed_stage ? "阶段：" + failure.failed_stage : "",
                failure.failed_check ? "检查项：" + failure.failed_check : "",
                Number.isInteger(code) && code !== 0 ? "错误码：" + code : "",
                failure.failure_time || ""].filter(Boolean).join(" · ");
        }
    }

    function renderCurrent()
    {
        if (!connected)
        {
            const state = lastData && lastData.upgrade_state;
            const percent = active && state && !finalStates.includes(state) &&
                typeof lastData.progress === "number" && Number.isFinite(lastData.progress) ?
                Math.max(0, Math.min(99, Math.round(lastData.progress))) : null;
            setState("设备连接中断", percent, "warning", "正在重新连接，当前无法确认升级结果。", true);
        }
        else if (!active && (file || uploaded || localError))
        {
            renderLocal();
        }
        else if (lastData)
        {
            renderStatus(lastData);
        }
    }

    function schedule(run)
    {
        clearTimeout(timer);
        timer = setTimeout(function () { poll(run); }, active ? ACTIVE_POLL_INTERVAL_MS : IDLE_POLL_INTERVAL_MS);
    }

    async function poll(run)
    {
        if (!valid(run) || polling) { return; }
        if (working) { schedule(run); return; }
        const requestAction = action;
        polling = true;
        try
        {
            const response = await LinkGUpgradeApi.status(controller.signal);
            if (!valid(run) || requestAction !== action) { return; }
            const data = response.data;
            if (!data || !Object.prototype.hasOwnProperty.call(phases, data.upgrade_state))
            {
                throw new Error("设备返回的升级状态无效");
            }
            const oldPhase = phase;
            const reconnecting = !connected;
            connected = true;
            phase = data.upgrade_state;
            active = data.trial === true || !finalStates.includes(phase);
            lastData = data;
            if (uncertain)
            {
                if (!active && (data.task_id || null) === lastTaskId)
                {
                    localError = "本次升级未确认，请重新上传升级包后重试。";
                }
                uncertain = false;
            }
            lastTaskId = data.task_id || null;
            if (active)
            {
                uploaded = false;
                file = null;
                localError = "";
                field("File").value = "";
                field("FileInfo").textContent = "请选择升级包";
            }
            renderCurrent();

            if (reconnecting || !currentVersion || oldPhase !== phase && finalStates.includes(phase))
            {
                try
                {
                    const device = await LinkGDeviceApi.get({signal: controller.signal});
                    if (valid(run) && requestAction === action)
                    {
                        currentVersion = device.data.device.software_version || "";
                        field("Version").textContent = currentVersion || "暂不可用";
                        renderRelease();
                    }
                }
                catch (error)
                {
                    if (valid(run) && requestAction === action)
                    {
                        currentVersion = "";
                        field("Version").textContent = "暂不可用";
                        renderRelease();
                    }
                }
            }
        }
        catch (error)
        {
            if (valid(run) && requestAction === action)
            {
                connected = false;
                renderCurrent();
            }
        }
        finally
        {
            if (valid(run))
            {
                polling = false;
                controls();
                schedule(run);
            }
        }
    }

    function reload()
    {
        if (!root || working) { return; }
        clearTimeout(timer);
        currentVersion = "";
        poll(generation);
        loadRelease(generation);
    }

    function selectFile()
    {
        file = field("File").files[0] || null;
        uploaded = false;
        localError = "";
        if (file && (!/\.lgu$/i.test(file.name) || file.size <= 0 || file.size > MAX_PACKAGE_BYTES))
        {
            file = null;
            field("File").value = "";
            localError = "请选择大于 0 且不超过 64 MiB 的 .lgu 升级包。";
        }
        field("FileInfo").textContent = file ? file.name + " · " + formatBytes(file.size) : "请选择升级包";
        renderLocal();
        controls();
    }

    async function upload()
    {
        if (working || active || !connected || !file || uploaded) { return; }
        const run = generation;
        const selected = file;
        action++;
        working = true;
        localError = "";
        lastUploadPercent = 0;
        controls();
        setState("正在上传升级包", null, "", "请勿关闭页面或切换网络。");
        try
        {
            await LinkGUpgradeApi.upload(selected, controller.signal, function (loaded, total, computable) {
                if (!valid(run) || selected !== file) { return; }
                lastUploadPercent = Math.max(0, Math.min(99, Math.floor(loaded * 100 / (total || selected.size))));
                setState("正在上传升级包", computable ? lastUploadPercent : null, "", "请勿关闭页面或切换网络。");
            });
            if (!valid(run)) { return; }
            uploaded = true;
            renderLocal();
        }
        catch (error)
        {
            if (valid(run))
            {
                localError = "上传失败：" + error.message;
                renderLocal();
            }
        }
        finally
        {
            if (valid(run))
            {
                working = false;
                controls();
                schedule(run);
            }
        }
    }

    async function start()
    {
        if (working || active || !connected || !uploaded) { return; }
        const run = generation;
        action++;
        working = true;
        localError = "";
        controls();
        setState("正在提交升级", null, "", "请勿断电。");
        try
        {
            const response = await LinkGUpgradeApi.start(controller.signal);
            if (!valid(run)) { return; }
            if (!response.data || response.data.accepted !== true)
            {
                throw new Error("设备未确认接受升级任务");
            }
            uploaded = false;
            file = null;
            active = true;
            field("File").value = "";
            field("FileInfo").textContent = "请选择升级包";
            setState("正在校验升级包", null, "", "升级期间请勿断电。");
        }
        catch (error)
        {
            if (!valid(run)) { return; }
            if (!error.confirmed)
            {
                uncertain = true;
                uploaded = false;
                file = null;
                connected = false;
                field("File").value = "";
                field("FileInfo").textContent = "请选择升级包";
                setState("正在确认升级状态", null, "warning", "请勿重复提交。");
            }
            else
            {
                localError = error.message;
                renderLocal();
            }
        }
        finally
        {
            if (valid(run))
            {
                working = false;
                controls();
                clearTimeout(timer);
                if (polling) { schedule(run); }
                else { poll(run); }
            }
        }
    }

    window.LinkGPages = window.LinkGPages || {};
    window.LinkGPages["system/upgrade"] = {
        mount: function (container)
        {
            root = container || document.getElementById("systemUpgrade");
            controller = new AbortController();
            generation++;
            action = 0;
            file = null;
            uploaded = false;
            working = false;
            active = true;
            connected = false;
            polling = false;
            releaseLoading = false;
            release = null;
            currentVersion = "";
            phase = null;
            lastTaskId = null;
            uncertain = false;
            localError = "";
            lastUploadPercent = 0;
            lastData = null;
            field("File").addEventListener("change", selectFile);
            field("Refresh").addEventListener("click", reload);
            field("Download").addEventListener("click", download);
            field("Upload").addEventListener("click", upload);
            field("Start").addEventListener("click", start);
            controls();
            poll(generation);
            loadRelease(generation);
        },
        unmount: function ()
        {
            generation++;
            clearTimeout(timer);
            if (controller) { controller.abort(); }
            if (root)
            {
                field("File").removeEventListener("change", selectFile);
                field("Refresh").removeEventListener("click", reload);
                field("Download").removeEventListener("click", download);
                field("Upload").removeEventListener("click", upload);
                field("Start").removeEventListener("click", start);
            }
            root = null;
            controller = null;
            timer = null;
        }
    };
})();
