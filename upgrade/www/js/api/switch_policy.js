(function () {
    "use strict";

    const LINKG_WEB_CMD_SWITCH_POLICY_GET = 1039;
    const LINKG_WEB_CMD_SWITCH_POLICY_SET = 1040;

    async function getConfig()
    {
        return LinkGHttp.request(LINKG_WEB_CMD_SWITCH_POLICY_GET);
    }

    async function setConfig(config)
    {
        return LinkGHttp.request(LINKG_WEB_CMD_SWITCH_POLICY_SET, {
            realtime_protection: config
        });
    }

    window.LinkGSwitchPolicyApi = {
        getConfig: getConfig,
        setConfig: setConfig
    };
})();
