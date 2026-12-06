#!/system/bin/sh
# Feature module: MTK thermal_core, OPLUS votable overrides, FPSGO, and cpulimit handlers
# Sourced by chg_ctl.sh.

cmd_mtk_disable() {
    mtk_is_supported || { echo "ERR: MTK thermal_core not supported on this device"; exit 1; }
    if [ ! -x "$INJECT" ] || [ ! -f "$HOOK_SO" ]; then
        echo "ERR: injector or hook.so missing in $MODDIR/tools"
        exit 1
    fi
    mkdir -p /data/adb/horae_policy 2>/dev/null
    mtk_build_disabled_conf || { echo "ERR: failed to generate custom thermal.conf"; exit 1; }
    touch "$MTK_DISABLE_FLAG"
    OUT=$("$INJECT" "$HOOK_SO" "$MTK_TARGET" 2>&1) || { echo "ERR: inject thermal_core failed: $OUT"; exit 1; }
    mtk_reload_policy
    echo "OK: MTK charger-cooler disabled & reloaded ($OUT)"
}

cmd_mtk_enable() {
    mtk_is_supported || { echo "ERR: MTK thermal_core not supported on this device"; exit 1; }
    rm -f "$MTK_DISABLE_FLAG" 2>/dev/null
    rm -rf "$MTK_CUSTOM_DIR" 2>/dev/null
    mtk_reload_policy
    echo "OK: MTK charger-cooler restored to factory"
}

cmd_votable_cooldown_off() {
    [ -d /proc/oplus-votable/COOL_DOWN ] || { echo "ERR: COOL_DOWN votable not found"; exit 1; }
    mkdir -p /data/adb/horae_policy 2>/dev/null
    votable_force_set COOL_DOWN 1 0 || { echo "ERR: write COOL_DOWN force_active failed"; exit 1; }
    touch /data/adb/horae_policy/votable_cooldown_off
    echo "OK: COOL_DOWN votable forced to 0 (locked 0444)"
}

cmd_votable_cooldown_on() {
    rm -f /data/adb/horae_policy/votable_cooldown_off 2>/dev/null
    votable_force_set COOL_DOWN 0 0 2>/dev/null
    echo "OK: COOL_DOWN votable restored"
}

cmd_votable_curr_set() {
    VNAME="$2"
    VVAL="$3"
    case "$VNAME" in
        VOOC_CURR|PPS_CURR|UFCS_CURR|WIRED_FCC|FCC) ;;
        *) echo "ERR: invalid votable name"; exit 1 ;;
    esac
    echo "$VVAL" | grep -qE '^[0-9]+$' || { echo "ERR: invalid current value"; exit 1; }
    [ -e "/proc/oplus-votable/$VNAME/force_active" ] || { echo "ERR: $VNAME force_active not found"; exit 1; }
    mkdir -p /data/adb/horae_policy 2>/dev/null
    votable_force_set "$VNAME" 1 "$VVAL" || { echo "ERR: write $VNAME force_active failed"; exit 1; }
    printf '%s %s\n' "$VNAME" "$VVAL" > /data/adb/horae_policy/votable_curr_override
    echo "OK: $VNAME forced to $VVAL (locked 0444)"
}

cmd_votable_curr_off() {
    rm -f /data/adb/horae_policy/votable_curr_override 2>/dev/null
    for vn in VOOC_CURR PPS_CURR UFCS_CURR WIRED_FCC FCC; do
        [ -e "/proc/oplus-votable/$vn/force_active" ] && votable_force_set "$vn" 0 "" 2>/dev/null
    done
    echo "OK: current votable override cleared"
}

cmd_other_status() {
    FBT_DIR="/sys/kernel/fpsgo/fbt"
    FBT_EXISTS="false"
    TEMP_SUP="false"
    PRL_SUP="false"
    [ -d "$FBT_DIR" ] && FBT_EXISTS="true"
    if [ -e "$FBT_DIR/thrm_temp_th" ] || [ -e "$FBT_DIR/limit_temp" ]; then
        TEMP_SUP="true"
    fi
    [ -e "$FBT_DIR/powerRL_enable" ] && PRL_SUP="true"
    THRM=$(fpsgo_read_val "$FBT_DIR/thrm_temp_th")
    LMT=$(fpsgo_read_val "$FBT_DIR/limit_temp")
    PRL_EN=$(fpsgo_read_val "$FBT_DIR/powerRL_enable")
    LMT_CF=$(fpsgo_read_val "$FBT_DIR/limit_cfreq")
    LMT_RF=$(fpsgo_read_val "$FBT_DIR/limit_rfreq")
    SAVED_FLAG="false"
    [ -f /data/adb/horae_policy/fpsgo_temp.conf ] && SAVED_FLAG="true"

    CL_PROP=$(getprop persist.vendor.enable.cpulimit 2>/dev/null | tr -d '\r\n ')
    CL_NODE_SUP="false"
    CL_NODE_VAL="-1"
    if [ -e /proc/game_opt/disable_cpufreq_limit ]; then
        CL_NODE_SUP="true"
        CL_NODE_VAL=$(fpsgo_read_val /proc/game_opt/disable_cpufreq_limit)
    fi
    CL_DIS="false"
    if [ "$CL_NODE_VAL" = "1" ] || [ "$CL_PROP" = "false" ]; then
        CL_DIS="true"
    fi

    printf '{"fpsgo_dir":%s,"fpsgo_temp_supported":%s,"thrm_temp_th":%s,"limit_temp":%s,"powerrl_supported":%s,"powerrl_enable":%s,"limit_cfreq":%s,"limit_rfreq":%s,"fpsgo_saved":%s,"cpulimit_prop":"%s","cpulimit_node_supported":%s,"cpulimit_node_val":%s,"cpulimit_disabled":%s}\n' \
        "$FBT_EXISTS" "$TEMP_SUP" "${THRM:--1}" "${LMT:--1}" "$PRL_SUP" "${PRL_EN:--1}" "${LMT_CF:--1}" "${LMT_RF:--1}" "$SAVED_FLAG" \
        "$CL_PROP" "$CL_NODE_SUP" "${CL_NODE_VAL:--1}" "$CL_DIS"
}

cmd_other_cpulimit_off() {
    mkdir -p /data/adb/horae_policy 2>/dev/null
    setprop persist.vendor.enable.cpulimit false 2>/dev/null
    [ -e /proc/game_opt/disable_cpufreq_limit ] && echo 1 > /proc/game_opt/disable_cpufreq_limit 2>/dev/null
    touch /data/adb/horae_policy/cpulimit_disabled
    echo "OK: cpulimit disabled (disable_cpufreq_limit=1)"
}

cmd_other_cpulimit_on() {
    rm -f /data/adb/horae_policy/cpulimit_disabled 2>/dev/null
    setprop persist.vendor.enable.cpulimit true 2>/dev/null
    [ -e /proc/game_opt/disable_cpufreq_limit ] && echo 0 > /proc/game_opt/disable_cpufreq_limit 2>/dev/null
    echo "OK: cpulimit enabled (disable_cpufreq_limit=0)"
}

cmd_other_apply_fpsgo() {
    THRM_VAL="$2"
    LMT_VAL="$3"
    echo "$THRM_VAL" | grep -qE '^[0-9]+$' || { echo "ERR: invalid thrm_temp_th"; exit 1; }
    echo "$LMT_VAL" | grep -qE '^[0-9]+$' || { echo "ERR: invalid limit_temp"; exit 1; }
    FBT_DIR="/sys/kernel/fpsgo/fbt"
    [ -e "$FBT_DIR/thrm_temp_th" ] || [ -e "$FBT_DIR/limit_temp" ] || { echo "ERR: 当前内核未开放 thrm_temp_th / limit_temp 节点"; exit 1; }
    mkdir -p /data/adb/horae_policy 2>/dev/null
    [ -w "$FBT_DIR/thrm_temp_th" ] && echo "$THRM_VAL" > "$FBT_DIR/thrm_temp_th" 2>/dev/null
    [ -w "$FBT_DIR/limit_temp" ] && echo "$LMT_VAL" > "$FBT_DIR/limit_temp" 2>/dev/null
    printf '%s %s\n' "$THRM_VAL" "$LMT_VAL" > /data/adb/horae_policy/fpsgo_temp.conf
    echo "OK: FPSGO temp thresholds applied ($THRM_VAL / $LMT_VAL)"
}

cmd_other_reset_fpsgo() {
    rm -f /data/adb/horae_policy/fpsgo_temp.conf 2>/dev/null
    echo "OK: FPSGO custom persistence cleared (reboot restores kernel default)"
}
