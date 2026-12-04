(function () {
    "use strict";

    window.LinkGWifiScanApi = {
        get: function () { return LinkGHttp.request(1034); },
        start: function (instance, hotspotOnly) {
            const param = {confirm: true, instance: instance};
            if (hotspotOnly === true) { param.hotspot_only = true; }
            return LinkGHttp.request(1033, param);
        },
        stop: function (jobId, instance) { return LinkGHttp.request(1035, {job_id: jobId, instance: instance}); }
    };
})();
