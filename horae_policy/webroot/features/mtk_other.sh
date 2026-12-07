#!/system/bin/sh
# Feature module: MTK thermal_core, OPLUS votable overrides, FPSGO, and cpulimit handlers
# Sourced by chg_ctl.sh.

find_mtk_pid() {
    pidof thermal_core 2>/dev/null | awk '{print $1}'
}

mtk_is_supported() {
    [ -x "$MTK_TARGET" ] && [ -f "$MTK_VENDOR_CONF" ] && [ -x "$MTK_INTF" ]
}

mtk_read_ap_ntc() {
    _T=$(grep -lx "ap_ntc" /sys/class/thermal/thermal_zone*/type 2>/dev/null | head -n 1)
    [ -n "$_T" ] && cat "${_T%/type}/temp" 2>/dev/null || echo 0
}

mtk_read_cooler_state() {
    _C=$(grep -lx "charger-cooler" /sys/class/thermal/cooling_device*/type 2>/dev/null | head -n 1)
    [ -n "$_C" ] && cat "${_C%/type}/cur_state" 2>/dev/null || echo 0
}

votable_pick_curr_name() {
    for vn in VOOC_CURR PPS_CURR UFCS_CURR WIRED_FCC FCC; do
        if [ -d "/proc/oplus-votable/$vn" ]; then
            echo "$vn"
            return 0
        fi
    done
    echo ""
}

votable_eff_str() {
    ST="/proc/oplus-votable/$1/status"
    [ -r "$ST" ] || { echo ""; return; }
    cat "$ST" 2>/dev/null | grep "effective=" | head -n 1 | sed 's/.*effective=//; s/type=[^ ]* //; s/[[:space:]]\+/ /g'
}

fpsgo_read_val() {
    [ -r "$1" ] && cat "$1" 2>/dev/null | tr -d '\r\n ' || echo "-1"
}

votable_is_writable() {
    [ -e "$1" ] || return 1
    case "$(ls -l "$1" 2>/dev/null)" in
        -??w*|-?????w*|-????????w*) return 0 ;;
    esac
    _ACT=$(cat "$1" 2>/dev/null | tr -d '\r\n ')
    if [ "$_ACT" = "1" ]; then
        case "$1" in
            */COOL_DOWN/force_active) [ -f /data/adb/horae_policy/votable_cooldown_off ] && return 0 ;;
            */force_active) [ -f /data/adb/horae_policy/votable_curr_override ] && return 0 ;;
        esac
    fi
    return 1
}

votable_force_set() {
    _VN="$1"
    _ACT="$2"
    _VAL="$3"
    _FA="/proc/oplus-votable/$_VN/force_active"
    _FV="/proc/oplus-votable/$_VN/force_val"
    [ -e "$_FA" ] || return 1
    chmod 0644 "$_FV" "$_FA" 2>/dev/null
    if [ -n "$_VAL" ]; then
        echo "$_VAL" > "$_FV" 2>/dev/null || { chmod 0444 "$_FA" 2>/dev/null; return 1; }
    fi
    echo "$_ACT" > "$_FA" 2>/dev/null || { chmod 0444 "$_FA" 2>/dev/null; return 1; }
    chmod 0444 "$_FA" 2>/dev/null
    return 0
}

mtk_get_active_policy() {
    CUR=$(cat /data/vendor/thermal/.current_tp 2>/dev/null | tr -d '\r\n ')
    CUR="${CUR##*/}"
    [ -n "$CUR" ] || CUR="thermal.conf"
    echo "$CUR"
}

mtk_find_alt_policy() {
    CUR="$1"
    for f in /vendor/etc/thermal/thermal_policy_*.conf /vendor/etc/thermal/*.conf; do
        [ -f "$f" ] || continue
        BN="${f##*/}"
        case "$BN" in
            "$CUR"|disable_thermal*|thermal_evb.conf|thermal_mtbf.conf|thermal_options.conf) continue ;;
            *) echo "$BN"; return 0 ;;
        esac
    done
    return 1
}

mtk_patch_conf_file() {
    SRC="$1"
    DST="$2"
    [ -f "$SRC" ] || return 1
    awk '
        BEGIN {
            for (i = 0; i < 128; i++) ord[sprintf("%c", i)] = i
            enc_mode = -1
            in_cc = 0
        }
        function dec(s,  r,i,c) {
            r = ""
            for (i = 1; i <= length(s); i++) {
                c = substr(s, i, 1)
                r = r sprintf("%c", ord[c] - ((i - 1) % 10))
            }
            return r
        }
        function enc(s,  r,i,c) {
            r = ""
            for (i = 1; i <= length(s); i++) {
                c = substr(s, i, 1)
                r = r sprintf("%c", ord[c] + ((i - 1) % 10))
            }
            return r
        }
        {
            line = $0
            sub(/\r$/, "", line)
            if (enc_mode == -1) {
                if (line ~ /^\[[A-Za-z0-9_.-]+\][[:space:]]*$/) enc_mode = 0
                else if (dec(line) ~ /^\[[A-Za-z0-9_.-]+\][[:space:]]*$/) enc_mode = 1
            }
            plain = (enc_mode == 1) ? dec(line) : line
            if (plain ~ /^\[/) {
                in_cc = (plain ~ /^\[charger-cooler\][[:space:]]*$/) ? 1 : 0
            }
            if (in_cc && plain ~ /^[[:space:]]*mode[[:space:]]*=[[:space:]]*enabled[[:space:]]*$/) {
                sub(/enabled[[:space:]]*$/, "disabled", plain)
                print (enc_mode == 1) ? enc(plain) : plain
            } else {
                print line
            }
        }
    ' "$SRC" > "${DST}.tmp" || { rm -f "${DST}.tmp"; return 1; }
    mv -f "${DST}.tmp" "$DST"
    chmod 0644 "$DST"
    return 0
}

mtk_build_disabled_conf() {
    mkdir -p "$MTK_CUSTOM_DIR" 2>/dev/null
    chmod 0755 "$MTK_CUSTOM_DIR" 2>/dev/null
    mtk_patch_conf_file "$MTK_VENDOR_CONF" "$MTK_CUSTOM_CONF" || return 1
    CUR_TP=$(mtk_get_active_policy)
    if [ "$CUR_TP" != "thermal.conf" ] && [ -f "/vendor/etc/thermal/$CUR_TP" ]; then
        mtk_patch_conf_file "/vendor/etc/thermal/$CUR_TP" "$MTK_CUSTOM_DIR/$CUR_TP"
    fi
    SECTX=$(ls -Zd /data/vendor/thermal 2>/dev/null | awk '{print $1}')
    if [ -n "$SECTX" ]; then
        chcon "$SECTX" "$MTK_CUSTOM_DIR" "$MTK_CUSTOM_DIR"/*.conf 2>/dev/null
    fi
    return 0
}

mtk_reload_policy() {
    if [ -x "$MTK_INTF" ]; then
        CUR_TP=$(mtk_get_active_policy)
        ALT_TP=$(mtk_find_alt_policy "$CUR_TP")
        if [ -n "$ALT_TP" ]; then
            "$MTK_INTF" apply "$ALT_TP" >/dev/null 2>&1
            sleep 0.15
        fi
        "$MTK_INTF" apply "$CUR_TP" >/dev/null 2>&1
    fi
}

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

cmd_sys_wallpaper() {
    _SRC=""
    if [ -s /data/system/users/0/wallpaper ]; then
        _SRC="/data/system/users/0/wallpaper"
    elif [ -s /data/system/users/0/wallpaper_orig ]; then
        _SRC="/data/system/users/0/wallpaper_orig"
    elif [ -s /data/system/users/0/wallpaper_screenshot.png ]; then
        _SRC="/data/system/users/0/wallpaper_screenshot.png"
    fi
    if [ -z "$_SRC" ]; then
        echo "NONE"
        return 0
    fi
    _DST_DIR="$MODDIR/webroot/assets"
    _DST="$_DST_DIR/sys_wallpaper.img"
    _STAMP_FILE="$_DST_DIR/.sys_wallpaper.stamp"
    _STAMP=$(stat -c '%Y_%s' "$_SRC" 2>/dev/null | tr -d '\r\n ')
    if [ -z "$_STAMP" ]; then
        _STAMP=$(ls -l "$_SRC" 2>/dev/null | awk '{print $5}')
    fi
    _STAMP="${_STAMP:-1}"
    _OLD_STAMP=""
    [ -f "$_STAMP_FILE" ] && _OLD_STAMP=$(head -n 1 "$_STAMP_FILE" 2>/dev/null | tr -d '\r\n ')
    if [ ! -s "$_DST" ] || [ "$_OLD_STAMP" != "$_STAMP" ]; then
        mkdir -p "$_DST_DIR" 2>/dev/null
        cp -f "$_SRC" "${_DST}.tmp" 2>/dev/null || { rm -f "${_DST}.tmp" 2>/dev/null; echo "ERR: copy wallpaper failed"; return 1; }
        chmod 0644 "${_DST}.tmp" 2>/dev/null
        mv -f "${_DST}.tmp" "$_DST" 2>/dev/null || { rm -f "${_DST}.tmp" 2>/dev/null; echo "ERR: move wallpaper failed"; return 1; }
        printf '%s\n' "$_STAMP" > "$_STAMP_FILE" 2>/dev/null
    fi
    printf 'OK:%s\n' "$_STAMP"
}
