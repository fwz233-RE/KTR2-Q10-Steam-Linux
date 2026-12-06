-- BusyBox init on Q10 does not run systemd-logind; disable logind seat gating
-- so WirePlumber registers A2DP/HFP BlueZ5 endpoints immediately for UID 1000.
bluez_monitor.properties["with-logind"] = false
bluez_monitor.properties["bluez5.enable-sbc-xq"] = true
bluez_monitor.properties["bluez5.enable-msbc"] = true
bluez_monitor.properties["bluez5.enable-hw-volume"] = true
bluez_monitor.properties["bluez5.roles"] = "[ a2dp_sink a2dp_source hfp_hf hfp_ag ]"
