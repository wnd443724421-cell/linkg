(function () {
    "use strict";

    let root = null;
    let generation = 0;
    let busy = false;

    function field(name)
    {
        return root.querySelector("#deviceInfo" + name);
    }

    function status(message, kind)
    {
        const element = field("Status");
        element.textContent = message;
        element.classList.toggle("is-warning", kind === "warning");
        element.classList.toggle("is-error", kind === "error");
        element.classList.toggle("is-success", kind === "success");
    }

    function controls()
    {
        if (!root) { return; }
        field("Reload").disabled = busy;
    }

    function hardwareVariantCode(type)
    {
        if (type === "imported") { return "A"; }
        if (type === "domestic") { return "B"; }
        return "";
    }

    function factoryValue(value, fieldState)
    {
        if (fieldState === "missing") { return {value: "未烧录", kind: "muted"}; }
        if (fieldState === "error") { return {value: "读取失败", kind: "error"}; }
        return {value: value, kind: "normal"};
    }

    function setInfo(name, value, kind)
    {
        const element = field(name);
        element.textContent = value;
        element.classList.toggle("is-muted", kind === "muted");
        element.classList.toggle("is-error", kind === "error");
    }

    function validate(data)
    {
        const validState = function (value) { return value === "valid" || value === "missing" || value === "error"; };
        const device = data && data.device;

        if (!device ||
            typeof device.model !== "string" ||
            typeof device.software_version !== "string" ||
            typeof device.build_date !== "string" ||
            typeof device.wifi_hardware !== "string" ||
            !validState(device.serial_state) ||
            !validState(device.hardware_state))
        {
            throw new Error("设备信息数据无效");
        }

        if ((device.serial_state === "valid" && typeof device.serial_number !== "string") ||
            (device.hardware_state === "valid" && typeof device.hardware_version !== "string"))
        {
            throw new Error("设备出厂信息内容无效");
        }
    }

    function render(data)
    {
        const device = data.device;
        const serial = factoryValue(device.serial_number, device.serial_state);
        const hardware = factoryValue(device.hardware_version, device.hardware_state);
        const variantCode = hardwareVariantCode(device.wifi_hardware);

        if ((hardware.kind === "normal" || hardware.kind === "muted") && variantCode)
        {
            hardware.value += "（" + variantCode + "）";
        }

        setInfo("Model", device.model || "—");
        setInfo("Serial", serial.value, serial.kind);
        setInfo("HardwareVersion", hardware.value, hardware.kind);
        setInfo("SoftwareVersion", device.software_version || "—");
        setInfo("BuildDate", device.build_date || "—");
        setInfo("CellularFirmwareVersion", typeof device.cellular_firmware_version === "string" ? device.cellular_firmware_version : "");
    }

    async function load()
    {
        if (!root || busy) { return; }

        const serial = generation;
        busy = true;
        controls();
        status("正在读取设备信息…");

        try
        {
            const result = await LinkGDeviceApi.get();
            if (!root || serial !== generation) { return; }

            validate(result.data);
            render(result.data);
            status("设备信息读取完成。", "success");
        }
        catch (error)
        {
            if (root && serial === generation)
            {
                status("读取设备信息失败：" + error.message + "。请检查连接后刷新。", "error");
            }
        }
        finally
        {
            if (root && serial === generation)
            {
                busy = false;
                controls();
            }
        }
    }

    window.LinkGPages = window.LinkGPages || {};
    window.LinkGPages["device/info"] = {
        mount: function () {
            root = document.querySelector(".device-info-page");
            if (!root) { return; }

            generation++;
            busy = false;
            field("Reload").addEventListener("click", load);
            controls();
            load();
        },
        unmount: function () {
            generation++;
            root = null;
            busy = false;
        }
    };
})();
