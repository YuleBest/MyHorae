#!/system/bin/sh
# Feature module: read-only live charging, thermal, votable, and svooc_tune status aggregation
# Sourced by chg_ctl.sh.

num_or() {
    case "$1" in
        ""|*[!0-9-]*) echo "$2" ;;
        -|?*-*) echo "$2" ;;
        *) echo "$1" ;;
    esac
}

json_esc() {
    printf '%s' "$1" | tr '\r\n' '  ' | sed 's/\\/\\\\/g; s/"/\\"/g'
}

resolve_vot_active_src() {
    _r_sub="$1"
    _r_ping="${2:-0}"
    _r_ving="${3:-0}"
    _r_fast="${4:-0}"
    _r_vname="$5"
    _r_root="${6:-/proc/oplus-votable}"

    _r_is_ufcs=0
    case "$_r_sub" in
        *UFCS*|*ufcs*) _r_is_ufcs=1 ;;
    esac
    if [ "$_r_ping" = "3" ] || [ "$_r_ping" = "4" ] || { [ "$_r_fast" = "6" ] && [ "$_r_ving" != "1" ]; }; then
        _r_is_ufcs=1
    fi

    _r_is_pps=0
    case "$_r_sub" in
        *PPS*|*pps*) _r_is_pps=1 ;;
    esac
    if [ "$_r_ping" = "1" ] || [ "$_r_ping" = "2" ] || { [ "$_r_fast" = "5" ] && [ "$_r_ving" != "1" ]; }; then
        _r_is_pps=1
    fi

    if [ "$_r_is_ufcs" = "1" ] && [ -r "$_r_root/UFCS_CURR/status" ]; then
        echo "UFCS_CURR"
    elif [ "$_r_is_pps" = "1" ] && [ -r "$_r_root/PPS_CURR/status" ]; then
        echo "PPS_CURR"
    elif { [ "$_r_ving" = "1" ] || [ "$_r_ping" = "5" ] || [ "$_r_ping" = "6" ]; } && [ -r "$_r_root/VOOC_CURR/status" ]; then
        echo "VOOC_CURR"
    elif [ ! -r "$_r_root/WIRED_FCC/status" ] && [ -n "$_r_vname" ]; then
        echo "$_r_vname"
    else
        echo "WIRED_FCC"
    fi
}

cmd_status() {
    PID=$(find_charger_pid)
    INJECTED="false"
    if [ -n "$PID" ] && grep -q "chg_hook" "/proc/$PID/maps" 2>/dev/null; then
        INJECTED="true"
    fi
    TEMP=$(cat /sys/class/power_supply/battery/temp 2>/dev/null || echo 0)
    VBAT=$(cat /sys/class/oplus_chg/battery/gauge_vbat 2>/dev/null || echo 0)
    UI_SOC=$(num_or "$(cat /sys/class/power_supply/battery/capacity 2>/dev/null | tr -d '\r\n ')" -1)
    CHIP_SOC=$(num_or "$(cat /sys/class/oplus_chg/battery/chip_soc 2>/dev/null | tr -d '\r\n ')" -1)
    if [ "$UI_SOC" -ge 0 ]; then
        SOC="$UI_SOC"
    elif [ "$CHIP_SOC" -ge 0 ]; then
        SOC="$CHIP_SOC"
    else
        SOC=0
    fi
    CYCLE_CNT=$(num_or "$(cat /sys/class/power_supply/battery/cycle_count 2>/dev/null | tr -d '\r\n ')" -1)
    [ "$CYCLE_CNT" -lt 0 ] && CYCLE_CNT=$(num_or "$(cat /sys/class/oplus_chg/battery/battery_cc 2>/dev/null | tr -d '\r\n ')" -1)
    CURR=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null || echo 0)
    COOL=$(cat /sys/class/oplus_chg/battery/cool_down 2>/dev/null || echo 0)
    FAST=$(cat /sys/class/oplus_chg/usb/fast_chg_type 2>/dev/null || echo 0)
    VOOC_EFF=$(cat /proc/oplus-votable/VOOC_CURR/status 2>/dev/null | grep "effective=" | sed 's/.*v=//')
    WIRED_EFF=$(cat /proc/oplus-votable/WIRED_FCC/status 2>/dev/null | grep "effective=" | sed 's/.*v=//')
    USB_ONLINE=$(cat /sys/class/power_supply/usb/online 2>/dev/null | tr -d '\r\n ')
    USB_TYPE=$(cat /sys/class/power_supply/usb/type 2>/dev/null | tr -d '\r\n ')
    USB_SUB=$(cat /sys/class/power_supply/usb/usb_type 2>/dev/null | grep -o '\[[^]]*\]' | tr -d '[]\r\n ')
    USB_VBUS_RAW=$(cat /sys/class/power_supply/usb/voltage_now 2>/dev/null | tr -d '\r\n ')
    USB_IBUS_RAW=$(cat /sys/class/power_supply/usb/current_now 2>/dev/null | tr -d '\r\n ')
    if [ "${USB_ONLINE:-0}" = "1" ]; then
        USB_VBUS=$(awk -v v="${USB_VBUS_RAW:-0}" 'BEGIN{ v+=0; if (v<0) v=-v; if (v>30000) v=int(v/1000); printf "%d", v }')
        USB_IBUS=$(awk -v v="${USB_IBUS_RAW:-0}" 'BEGIN{ v+=0; if (v<0) v=-v; if (v>20000) v=int(v/1000); printf "%d", v }')
    else
        USB_VBUS=0
        USB_IBUS=0
    fi

    HAS_DEFAULT="false"
    HAS_HYPER="false"
    [ -f "$CUSTOM_DIR/charging_thermal_config_default.txt" ] && HAS_DEFAULT="true"
    [ -f "$CUSTOM_DIR/charging_hyper_mode_config.txt" ] && HAS_HYPER="true"

    MTK_SUP="false"
    MTK_PID=""
    MTK_INJ="false"
    MTK_DIS="false"
    AP_NTC="0"
    MTK_COOL_STATE="0"
    if mtk_is_supported; then
        MTK_SUP="true"
        MTK_PID=$(find_mtk_pid)
        if [ -n "$MTK_PID" ] && grep -q "chg_hook" "/proc/$MTK_PID/maps" 2>/dev/null; then
            MTK_INJ="true"
        fi
        if [ -f "$MTK_DISABLE_FLAG" ] && [ -f "$MTK_CUSTOM_CONF" ] && [ "$MTK_INJ" = "true" ]; then
            MTK_DIS="true"
        fi
        AP_NTC=$(mtk_read_ap_ntc)
        MTK_COOL_STATE=$(mtk_read_cooler_state)
    fi

    VOT_SUP="false"
    VOT_WR="false"
    CD_ACT="0"
    CD_VAL="0"
    CD_EFF=""
    CHG_VNAME=""
    CHG_VACT="0"
    CHG_VVAL="0"
    CHG_VEFF=""
    if [ -d /proc/oplus-votable ]; then
        VOT_SUP="true"
        votable_is_writable /proc/oplus-votable/COOL_DOWN/force_active && VOT_WR="true"
        CD_ACT=$(cat /proc/oplus-votable/COOL_DOWN/force_active 2>/dev/null | tr -d '\r\n ')
        CD_VAL=$(cat /proc/oplus-votable/COOL_DOWN/force_val 2>/dev/null | tr -d '\r\n ')
        CD_EFF=$(votable_eff_str COOL_DOWN)
        CHG_VNAME=$(votable_pick_curr_name)
        if [ -n "$CHG_VNAME" ]; then
            votable_is_writable "/proc/oplus-votable/$CHG_VNAME/force_active" && VOT_WR="true"
            CHG_VACT=$(cat "/proc/oplus-votable/$CHG_VNAME/force_active" 2>/dev/null | tr -d '\r\n ')
            CHG_VVAL=$(cat "/proc/oplus-votable/$CHG_VNAME/force_val" 2>/dev/null | tr -d '\r\n ')
            CHG_VEFF=$(votable_eff_str "$CHG_VNAME")
        fi
    fi

    VOOC_ING=$(cat /sys/class/oplus_chg/battery/voocchg_ing 2>/dev/null | tr -d '\r\n ')
    PPS_ING=$(cat /sys/class/oplus_chg/battery/ppschg_ing 2>/dev/null | tr -d '\r\n ')
    VP_VOTES=""
    CP_IBUS=""
    if [ "${VOOC_ING:-0}" = "1" ]; then
        _DM_LINE=$(dmesg 2>/dev/null | tail -n 300 | awk '
            /oplus_voocphy_set_fastchg_current:max_curr/ {
                m=a=t=f=-1
                if (match($0, /max_curr\[[0-9-]+\]/))  m=substr($0,RSTART+9,RLENGTH-10)
                if (match($0, /ap_curr\[[0-9-]+\]/))   a=substr($0,RSTART+8,RLENGTH-9)
                if (match($0, /temp_curr\[[0-9-]+\]/)) t=substr($0,RSTART+10,RLENGTH-11)
                if (match($0, /full_limit\[[0-9-]+\]/))f=substr($0,RSTART+11,RLENGTH-12)
                if (m != -1) vp = m "," a "," t "," f
            }
            /oplus_voocphy_ibus_check_event_handle/ {
                s = 0
                for (i = 1; i <= NF; i++) {
                    if ($i ~ /_cp_ibus$/ && $(i+1) == "=" && $(i+2) ~ /^-?[0-9]+$/) {
                        v = $(i+2) + 0
                        if (v < 0) v = -v
                        s += v
                    }
                }
                if (s > 0) ib = s
            }
            END {
                if (vp != "" || ib > 0) printf "%s|%s\n", vp, (ib > 0 ? ib : "")
            }
        ')
        if [ -n "$_DM_LINE" ]; then
            IFS='|' read -r VP_VOTES CP_IBUS <<EOF
$_DM_LINE
EOF
        fi
    fi
    IBUS="${CP_IBUS:-${USB_IBUS:-0}}"

    VOT_ACTIVE_SRC=$(resolve_vot_active_src "${USB_SUB:-}" "${PPS_ING:-0}" "${VOOC_ING:-0}" "${FAST:-0}" "$CHG_VNAME")
    VOT_ITEMS=""
    if [ -r "/proc/oplus-votable/$VOT_ACTIVE_SRC/status" ]; then
        VOT_ITEMS=$(cat "/proc/oplus-votable/$VOT_ACTIVE_SRC/status" 2>/dev/null | awk '
            /en=1/ && /v=/ {
                n=$2; sub(/:$/, "", n)
                v=""
                for (i=1; i<=NF; i++) {
                    if ($i ~ /^v=/) { v=substr($i, 3) }
                }
                if (n != "" && v != "") {
                    if (out != "") out = out ","
                    out = out n ":" v
                }
            }
            END { printf "%s", out }
        ')
    fi

    SV_KO="false"
    SV_LOADED="false"
    SV_EN="0"
    SV_READY="0"
    SV_MIN="0"
    SV_MAX="0"
    SV_SMAX="0"
    SV_IDX="-1"
    SV_TEMP="0"
    SV_OUT="0"
    SV_STEPS="405:22,415:18,425:15,435:12"
    SV_HOLD="12"
    SV_HYST="10"
    SV_SLOPE="15"
    SV_SAFE="470"
    SV_BTEMP="480"
    SV_COOL="10"
    SV_SOC="80"
    SV_AP="700"
    SV_LED="1"
    SV_SMART="1"
    SV_FULL="1"
    SV_DEBUG="1"
    SV_MODE="1"
    SV_TARGET="440"
    SV_PROF="2"
    SV_PROTO="0"
    SV_SLOPE_NOW="0"
    SV_PWR_MW="0"
    SV_EXT_HEAT="0"
    SV_LIMIT_RSN="0"
    SV_IEQ_MA="0"
    SV_VP_OK="0"
    SV_KO_TAG="${_KTAG:-$_KVER}"
    if [ -f /data/adb/horae_policy/ko_good ]; then
        _kg_line=$(head -n 1 /data/adb/horae_policy/ko_good 2>/dev/null | tr -d '\r\n')
        _kg_ko="${_kg_line#*|}"
        _kg_dir="${_kg_ko%/svooc_tune.ko}"
        _kg_tag="${_kg_dir##*/}"
        case "$_kg_tag" in
            [0-9]*) SV_KO_TAG="$_kg_tag" ;;
        esac
    fi
    [ -f "$SVOOC_KO" ] && SV_KO="true"
    if [ -f "$SVOOC_CONF" ]; then
        load_svooc_conf
        SV_EN="${ENABLE:-1}"
        SV_STEPS="${CFG_STEPS:-$SV_STEPS}"
        SV_HOLD="${PROBE_HOLD_S:-$SV_HOLD}"
        SV_HYST="${HYST_TEMP:-$SV_HYST}"
        SV_SLOPE="${MAX_SLOPE:-$SV_SLOPE}"
        SV_SAFE="${MAX_SAFE_TEMP:-$SV_SAFE}"
        SV_BTEMP="${BATT_MAX_TEMP:-$SV_BTEMP}"
        SV_COOL="${COOL_HYST:-$SV_COOL}"
        SV_SOC="${STOP_SOC:-$SV_SOC}"
        SV_AP="${AP_MAX_TEMP:-$SV_AP}"
        SV_LED="${BYPASS_LED:-$SV_LED}"
        SV_SMART="${BYPASS_SMART:-$SV_SMART}"
        SV_FULL="${BYPASS_FULL:-$SV_FULL}"
        SV_DEBUG="${DEBUG_LOG:-$SV_DEBUG}"
        SV_MODE="${CTRL_MODE:-$SV_MODE}"
        SV_TARGET="${TARGET_TEMP:-$SV_TARGET}"
        SV_PROF="${PID_PROFILE:-$SV_PROF}"
        SV_PROTO="${PROTO_MODE:-$SV_PROTO}"
    fi
    if [ -d "$SVOOC_PARAM" ]; then
        SV_LOADED="true"
        SV_EN=$(cat "$SVOOC_PARAM/enable" 2>/dev/null | tr -d '\r\n ')
        case "$SV_EN" in Y|y|1) SV_EN="1" ;; *) SV_EN="0" ;; esac
        if [ -r "$SVOOC_PARAM/ap_max_temp" ]; then
            SV_AP=$(cat "$SVOOC_PARAM/ap_max_temp" 2>/dev/null | tr -d '\r\n ')
        fi
        if [ -r "$SVOOC_PARAM/bypass_led_on" ]; then
            SV_LED=$(cat "$SVOOC_PARAM/bypass_led_on" 2>/dev/null | tr -d '\r\n ')
            case "$SV_LED" in Y|y|1) SV_LED="1" ;; *) SV_LED="0" ;; esac
        fi
        if [ -r "$SVOOC_PARAM/bypass_smart_chg" ]; then
            SV_SMART=$(cat "$SVOOC_PARAM/bypass_smart_chg" 2>/dev/null | tr -d '\r\n ')
            case "$SV_SMART" in Y|y|1) SV_SMART="1" ;; *) SV_SMART="0" ;; esac
        fi
        if [ -r "$SVOOC_PARAM/bypass_full_limit" ]; then
            SV_FULL=$(cat "$SVOOC_PARAM/bypass_full_limit" 2>/dev/null | tr -d '\r\n ')
            case "$SV_FULL" in Y|y|1) SV_FULL="1" ;; *) SV_FULL="0" ;; esac
        fi
        if [ -r "$SVOOC_PARAM/debug_log" ]; then
            SV_DEBUG=$(cat "$SVOOC_PARAM/debug_log" 2>/dev/null | tr -d '\r\n ')
            case "$SV_DEBUG" in Y|y|1) SV_DEBUG="1" ;; *) SV_DEBUG="0" ;; esac
        fi
        if [ -r "$SVOOC_PARAM/vp_ok" ]; then
            SV_VP_OK=$(cat "$SVOOC_PARAM/vp_ok" 2>/dev/null | tr -d '\r\n ')
        fi
        if [ -r "$SVOOC_PARAM/cool_hyst" ]; then
            SV_COOL=$(cat "$SVOOC_PARAM/cool_hyst" 2>/dev/null | tr -d '\r\n ')
        fi
        if [ -r "$SVOOC_PARAM/ctrl_mode" ]; then
            SV_MODE=$(cat "$SVOOC_PARAM/ctrl_mode" 2>/dev/null | tr -d '\r\n ')
        fi
        if [ -r "$SVOOC_PARAM/target_temp" ]; then
            SV_TARGET=$(cat "$SVOOC_PARAM/target_temp" 2>/dev/null | tr -d '\r\n ')
        fi
        if [ -r "$SVOOC_PARAM/pid_profile" ]; then
            SV_PROF=$(cat "$SVOOC_PARAM/pid_profile" 2>/dev/null | tr -d '\r\n ')
        fi
        if [ -r "$SVOOC_PARAM/proto_mode" ]; then
            SV_PROTO=$(cat "$SVOOC_PARAM/proto_mode" 2>/dev/null | tr -d '\r\n ')
        fi
        if [ -r "$SVOOC_PARAM/status" ]; then
            read -r _kp SV_READY SV_MIN SV_MAX SV_SMAX SV_IDX SV_TEMP SV_OUT _c _o _cm _tt _pp SV_SLOPE_NOW SV_PWR_MW SV_EXT_HEAT SV_LIMIT_RSN SV_IEQ_MA < "$SVOOC_PARAM/status" 2>/dev/null
        fi
    fi

    TEMP=$(num_or "$TEMP" 0)
    VBAT=$(num_or "$VBAT" 0)
    SOC=$(num_or "$SOC" 0)
    CURR=$(num_or "$CURR" 0)
    USB_VBUS=$(num_or "$USB_VBUS" 0)
    IBUS=$(num_or "$IBUS" 0)
    COOL=$(num_or "$COOL" 0)
    FAST=$(num_or "$FAST" 0)
    USB_ONLINE=$(num_or "$USB_ONLINE" 0)
    AP_NTC=$(num_or "$AP_NTC" 0)
    MTK_COOL_STATE=$(num_or "$MTK_COOL_STATE" 0)
    CD_ACT=$(num_or "$CD_ACT" 0)
    CD_VAL=$(num_or "$CD_VAL" 0)
    CHG_VACT=$(num_or "$CHG_VACT" 0)
    CHG_VVAL=$(num_or "$CHG_VVAL" 0)
    VOOC_ING=$(num_or "$VOOC_ING" 0)
    PPS_ING=$(num_or "$PPS_ING" 0)
    SV_EN=$(num_or "$SV_EN" 0)
    SV_READY=$(num_or "$SV_READY" 0)
    SV_MIN=$(num_or "$SV_MIN" 0)
    SV_MAX=$(num_or "$SV_MAX" 0)
    SV_SMAX=$(num_or "$SV_SMAX" 0)
    SV_IDX=$(num_or "$SV_IDX" -1)
    SV_TEMP=$(num_or "$SV_TEMP" 0)
    SV_OUT=$(num_or "$SV_OUT" 0)
    SV_HOLD=$(num_or "$SV_HOLD" 12)
    SV_HYST=$(num_or "$SV_HYST" 4)
    SV_SLOPE=$(num_or "$SV_SLOPE" 15)
    SV_SAFE=$(num_or "$SV_SAFE" 470)
    SV_BTEMP=$(num_or "$SV_BTEMP" 470)
    SV_COOL=$(num_or "$SV_COOL" 15)
    SV_SOC=$(num_or "$SV_SOC" 80)
    SV_AP=$(num_or "$SV_AP" 680)
    SV_LED=$(num_or "$SV_LED" 0)
    SV_SMART=$(num_or "$SV_SMART" 1)
    SV_FULL=$(num_or "$SV_FULL" 1)
    SV_DEBUG=$(num_or "$SV_DEBUG" 1)
    SV_MODE=$(num_or "$SV_MODE" 1)
    SV_TARGET=$(num_or "$SV_TARGET" 425)
    SV_PROF=$(num_or "$SV_PROF" 1)
    SV_PROTO=$(num_or "$SV_PROTO" 0)
    SV_SLOPE_NOW=$(num_or "$SV_SLOPE_NOW" 0)
    SV_PWR_MW=$(num_or "$SV_PWR_MW" 0)
    SV_EXT_HEAT=$(num_or "$SV_EXT_HEAT" 0)
    SV_LIMIT_RSN=$(num_or "$SV_LIMIT_RSN" 0)
    SV_IEQ_MA=$(num_or "$SV_IEQ_MA" 0)
    SV_VP_OK=$(num_or "$SV_VP_OK" 0)

    SHELL_TEMP=0
    if [ -r /proc/shell-temp ]; then
        _st_raw=$(cat /proc/shell-temp 2>/dev/null | tr -d '\r\n ')
        case "$_st_raw" in
            ''|*[!0-9-]*) ;;
            *)
                if [ "$_st_raw" -gt 1000 ] 2>/dev/null; then
                    SHELL_TEMP=$(( (_st_raw + 50) / 100 ))
                elif [ "$_st_raw" -gt 0 ] 2>/dev/null; then
                    SHELL_TEMP="$_st_raw"
                fi
                ;;
        esac
    fi
    SHELL_TEMP=$(num_or "$SHELL_TEMP" 0)

    NEGO_PWR=$(cat /sys/class/oplus_chg/common/cpa_power 2>/dev/null)
    if [ -z "$NEGO_PWR" ] || [ "$NEGO_PWR" = "0" ]; then
        NEGO_PWR=$(cat /sys/class/oplus_chg/common/adapter_power 2>/dev/null)
    fi
    if [ -z "$NEGO_PWR" ] || [ "$NEGO_PWR" = "0" ]; then
        NEGO_PWR=$(cat /sys/class/oplus_chg/common/ui_power 2>/dev/null)
    fi
    NEGO_PWR=$(num_or "$NEGO_PWR" 0)

    PID=$(json_esc "$PID")
    USB_TYPE=$(json_esc "$USB_TYPE")
    USB_SUB=$(json_esc "$USB_SUB")
    VOOC_EFF=$(json_esc "${VOOC_EFF:-0}")
    WIRED_EFF=$(json_esc "${WIRED_EFF:-0}")
    MTK_PID=$(json_esc "$MTK_PID")
    CD_EFF=$(json_esc "$CD_EFF")
    CHG_VNAME=$(json_esc "$CHG_VNAME")
    CHG_VEFF=$(json_esc "$CHG_VEFF")
    VP_VOTES=$(json_esc "$VP_VOTES")
    VOT_ACTIVE_SRC=$(json_esc "$VOT_ACTIVE_SRC")
    VOT_ITEMS=$(json_esc "$VOT_ITEMS")
    SV_STEPS=$(json_esc "$SV_STEPS")
    SV_KO_TAG=$(json_esc "$SV_KO_TAG")

    printf '{"pid":"%s","injected":%s,"temp":%s,"shell_temp":%s,"vbat":%s,"soc":%s,"chip_soc":%s,"cycle_count":%s,"curr":%s,"vbus":%s,"ibus":%s,"nego_pwr":%s,"cool_down":%s,"fast_type":%s,"usb_online":%s,"usb_type":"%s","usb_sub":"%s","vooc_eff":"%s","wired_eff":"%s","has_default":%s,"has_hyper":%s,"mtk_supported":%s,"mtk_pid":"%s","mtk_injected":%s,"mtk_chg_disabled":%s,"ap_ntc":%s,"mtk_cooler_state":%s,"votable_supported":%s,"votable_writable":%s,"cd_force_active":%s,"cd_force_val":%s,"cd_eff":"%s","chg_vname":"%s","chg_force_active":%s,"chg_force_val":%s,"chg_eff":"%s","vooc_ing":%s,"pps_ing":%s,"vp_votes":"%s","vot_src":"%s","vot_items":"%s","sv_ko":%s,"sv_loaded":%s,"sv_en":%s,"sv_ready":%s,"sv_min":%s,"sv_max":%s,"sv_smax":%s,"sv_idx":%s,"sv_temp":%s,"sv_out":%s,"sv_steps":"%s","sv_hold":%s,"sv_hyst":%s,"sv_slope":%s,"sv_safe":%s,"sv_btemp":%s,"sv_cool":%s,"sv_soc":%s,"sv_ap":%s,"sv_led":%s,"sv_smart":%s,"sv_full":%s,"sv_mode":%s,"sv_target_t":%s,"sv_pid_prof":%s,"sv_proto":%s,"sv_slope_now":%s,"sv_pwr_mw":%s,"sv_ext_heat":%s,"sv_limit_reason":%s,"sv_ieq_ma":%s,"sv_vp_ok":%s,"sv_ko_tag":"%s","sv_debug":%s}\n' \
        "$PID" "$INJECTED" "$TEMP" "$SHELL_TEMP" "$VBAT" "$SOC" "$CHIP_SOC" "$CYCLE_CNT" "$CURR" "$USB_VBUS" "$IBUS" "$NEGO_PWR" "$COOL" "$FAST" "$USB_ONLINE" "$USB_TYPE" "$USB_SUB" "$VOOC_EFF" "$WIRED_EFF" "$HAS_DEFAULT" "$HAS_HYPER" \
        "$MTK_SUP" "$MTK_PID" "$MTK_INJ" "$MTK_DIS" "$AP_NTC" "$MTK_COOL_STATE" \
        "$VOT_SUP" "$VOT_WR" "$CD_ACT" "$CD_VAL" "$CD_EFF" "$CHG_VNAME" "$CHG_VACT" "$CHG_VVAL" "$CHG_VEFF" \
        "$VOOC_ING" "$PPS_ING" "$VP_VOTES" "$VOT_ACTIVE_SRC" "$VOT_ITEMS" \
        "$SV_KO" "$SV_LOADED" "$SV_EN" "$SV_READY" "$SV_MIN" "$SV_MAX" "$SV_SMAX" "$SV_IDX" "$SV_TEMP" "$SV_OUT" \
        "$SV_STEPS" "$SV_HOLD" "$SV_HYST" "$SV_SLOPE" "$SV_SAFE" "$SV_BTEMP" "$SV_COOL" "$SV_SOC" "$SV_AP" "$SV_LED" "$SV_SMART" "$SV_FULL" "$SV_MODE" "$SV_TARGET" "$SV_PROF" "$SV_PROTO" "$SV_SLOPE_NOW" "$SV_PWR_MW" "$SV_EXT_HEAT" "$SV_LIMIT_RSN" "$SV_IEQ_MA" "$SV_VP_OK" "$SV_KO_TAG" "$SV_DEBUG"
}
