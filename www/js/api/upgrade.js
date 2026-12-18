(function () {
    "use strict";

    /**
     * 使用XMLHttpRequest上传文件，以便获取浏览器原生上传进度。
     *
     * 请求路径、请求头和响应校验与原Fetch实现保持一致。
     */
    function upload(file, signal, onProgress)
    {
        return new Promise(function (resolve, reject) {
            const xhr = new XMLHttpRequest();
            let settled = false;
            let abortedBySignal = false;

            function cleanup()
            {
                if (signal) { signal.removeEventListener("abort", abort); }
            }

            function resolveOnce(value)
            {
                if (settled) { return; }
                settled = true;
                cleanup();
                resolve(value);
            }

            function rejectOnce(error)
            {
                if (settled) { return; }
                settled = true;
                cleanup();
                reject(error);
            }

            function abort()
            {
                abortedBySignal = true;
                xhr.abort();
            }

            xhr.addEventListener("load", function () {
                let result;

                try
                {
                    result = JSON.parse(xhr.responseText || "");
                }
                catch (error)
                {
                    rejectOnce(new Error("设备返回的上传响应格式无效"));
                    return;
                }

                if (xhr.status < 200 || xhr.status >= 300 ||
                    !result || result.code !== "ok" || result.size !== file.size)
                {
                    rejectOnce(new Error(result && result.msg ? result.msg : "升级包上传未完成"));
                    return;
                }

                resolveOnce(result);
            });

            xhr.addEventListener("error", function () {
                rejectOnce(new Error("上传连接失败，请检查设备网络"));
            });

            xhr.addEventListener("abort", function () {
                rejectOnce(new Error(abortedBySignal ? "上传已取消" : "上传连接中断"));
            });

            xhr.upload.addEventListener("progress", function (event) {
                if (typeof onProgress === "function")
                {
                    onProgress(event.loaded, event.total, event.lengthComputable);
                }
            });

            try
            {
                xhr.open("POST", "/cgi-bin/upgrade", true);
                xhr.setRequestHeader("Content-Type", "application/octet-stream");
                xhr.setRequestHeader("X-Upload-Type", "upgrade");

                if (signal)
                {
                    if (signal.aborted)
                    {
                        rejectOnce(new Error("上传已取消"));
                        return;
                    }
                    signal.addEventListener("abort", abort, {once: true});
                }

                xhr.send(file);
            }
            catch (error)
            {
                rejectOnce(new Error(error.message || "无法开始上传升级包"));
            }
        });
    }

    const RELEASE_URL = "https://dl.amovlab.cn/LinkG/linkg_release.js";
    const RELEASE_TIMEOUT_MS = 5000;
    const RELEASE_MESSAGE = "linkg-release";

    /**
     * 校验隔离脚本返回的版本信息，只允许公司的 LinkG 固件下载地址。
     */
    function validateRelease(data)
    {
        if (!data || typeof data.version !== "string" ||
            !/^v?\d+\.\d+\.\d+$/i.test(data.version) || data.version.length > 40 ||
            typeof data.download_url !== "string" || data.download_url.length > 2048)
        {
            throw new Error("版本信息格式无效");
        }

        let url = "";
        if (data.download_url)
        {
            const parsed = new URL(data.download_url);
            if (parsed.origin !== new URL(RELEASE_URL).origin ||
                parsed.username || parsed.password ||
                !parsed.pathname.startsWith("/LinkG/") || !/\.lgu$/i.test(parsed.pathname))
            {
                throw new Error("固件下载地址无效");
            }
            url = parsed.href;
        }
        return {version: data.version, download_url: url};
    }

    /**
     * 在不共享管理页面源的沙箱中加载公开版本脚本。
     * 主页面仅接收并校验消息，不执行远程脚本。
     */
    function latest(signal)
    {
        return new Promise(function (resolve, reject) {
            const frame = document.createElement("iframe");
            let timer = null;
            let settled = false;

            function finish(error, data)
            {
                if (settled) { return; }
                settled = true;
                clearTimeout(timer);
                window.removeEventListener("message", receive);
                if (signal) { signal.removeEventListener("abort", abort); }
                frame.remove();
                if (error) { reject(error); }
                else { resolve(data); }
            }

            function abort()
            {
                finish(new Error("版本查询已取消"));
            }

            function receive(event)
            {
                if (!frame.contentWindow || event.source !== frame.contentWindow ||
                    event.origin !== "null" || !event.data || event.data.type !== RELEASE_MESSAGE)
                {
                    return;
                }
                if (event.data.error)
                {
                    finish(new Error("版本脚本加载失败"));
                    return;
                }
                try
                {
                    finish(null, validateRelease(event.data.release));
                }
                catch (error)
                {
                    finish(error);
                }
            }

            if (signal && signal.aborted)
            {
                abort();
                return;
            }

            // 不添加 allow-same-origin、allow-popups 或 allow-top-navigation。
            frame.setAttribute("sandbox", "allow-scripts");
            frame.setAttribute("referrerpolicy", "no-referrer");
            frame.setAttribute("aria-hidden", "true");
            frame.hidden = true;

            const url = RELEASE_URL + "?t=" + Date.now();
            const origin = JSON.stringify(window.location.origin);
            const type = JSON.stringify(RELEASE_MESSAGE);
            const bootstrap =
                "let sent = false;" +
                "function send(release, error) {" +
                "if (sent) return; sent = true;" +
                "parent.postMessage({type:" + type + ",release:release,error:error}," + origin + ");" +
                "}" +
                "window.LinkGRelease = function(data) { send(data, false); };" +
                "const script = document.createElement('script');" +
                "script.src = " + JSON.stringify(url) + ";" +
                "script.referrerPolicy = 'no-referrer';" +
                "script.onerror = function() { send(null, true); };" +
                "script.onload = function() { if (!sent) send(null, true); };" +
                "document.head.appendChild(script);";

            // 沙箱阻止访问父页面；CSP 进一步限制子页面的网络及资源加载。
            frame.srcdoc = '<!doctype html><html><head>' +
                '<meta http-equiv="Content-Security-Policy" content="default-src \'none\'; ' +
                'script-src \'unsafe-inline\' ' + RELEASE_URL + '; base-uri \'none\'; form-action \'none\'">' +
                '<script>' + bootstrap + '</script></head><body></body></html>';

            window.addEventListener("message", receive);
            if (signal) { signal.addEventListener("abort", abort, {once: true}); }
            timer = setTimeout(function () {
                finish(new Error("版本查询超时"));
            }, RELEASE_TIMEOUT_MS);

            try
            {
                document.body.appendChild(frame);
            }
            catch (error)
            {
                finish(error);
            }
        });
    }

    window.LinkGUpgradeApi = {
        latest: latest,
        upload: upload,
        start: function (signal) { return LinkGHttp.request(1021, {confirm: true}, {signal: signal}); },
        status: function (signal) { return LinkGHttp.request(1022, null, {signal: signal}); }
    };
})();
