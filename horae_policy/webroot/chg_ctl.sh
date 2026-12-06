#!/system/bin/sh
SCRIPT_DIR="${0%/*}"
MODDIR="${SCRIPT_DIR%/webroot}"
INJECT="$MODDIR/tools/chg_inject"
HOOK_SO="$MODDIR/tools/libchg_hook.so"
CUSTOM_DIR="/data/oplus_lib"
ODM_DIR="/odm/firmware/fastchg"
DISABLE_FLAG="/data/adb/horae_policy/chg_disabled"
MTK_DISABLE_FLAG="/data/adb/horae_policy/mtk_chg_cooler_disabled"
MTK_VENDOR_CONF="/vendor/etc/thermal/thermal.conf"
MTK_CUSTOM_DIR="/data/vendor/thermal/custom"
MTK_CUSTOM_CONF="$MTK_CUSTOM_DIR/thermal.conf"
MTK_INTF="/vendor/bin/thermal_intf"
MTK_TARGET="/vendor/bin/thermal_core"
_KVER=$(uname -r 2>/dev/null | sed -n 's/^\([0-9]*\.[0-9]*\).*/\1/p')
_PSZ=$(getconf PAGESIZE 2>/dev/null || echo 4096)
_KTAG="$_KVER"
[ "$_PSZ" = "16384" ] && [ -n "$_KVER" ] && _KTAG="${_KVER}-16k"
if [ -n "$_KTAG" ] && [ -f "$MODDIR/tools/ko/$_KTAG/svooc_tune.ko" ]; then
    SVOOC_KO="$MODDIR/tools/ko/$_KTAG/svooc_tune.ko"
elif [ -n "$_KVER" ] && [ -f "$MODDIR/tools/ko/$_KVER/svooc_tune.ko" ]; then
    SVOOC_KO="$MODDIR/tools/ko/$_KVER/svooc_tune.ko"
else
    SVOOC_KO="$MODDIR/tools/svooc_tune.ko"
fi
SVOOC_CONF="/data/adb/horae_policy/svooc_tune.conf"
SVOOC_PARAM="/sys/module/svooc_tune/parameters"

svooc_insmod_auto() {
    [ -f "$SVOOC_KO" ] && insmod "$SVOOC_KO" 2>/dev/null && return 0
    if [ -n "$_KVER" ] && [ -d "$MODDIR/tools/ko" ]; then
        if [ "$_PSZ" = "16384" ]; then
            for _cand in "$MODDIR/tools/ko/${_KVER}-16k"-*/svooc_tune.ko; do
                [ -f "$_cand" ] || continue
                [ "$_cand" = "$SVOOC_KO" ] && continue
                insmod "$_cand" 2>/dev/null && return 0
            done
        else
            for _cand in "$MODDIR/tools/ko/${_KVER}"-*/svooc_tune.ko; do
                [ -f "$_cand" ] || continue
                case "$_cand" in
                    */"${_KVER}-16k"/svooc_tune.ko|*/"${_KVER}-16k"-*/svooc_tune.ko) continue ;;
                esac
                [ "$_cand" = "$SVOOC_KO" ] && continue
                insmod "$_cand" 2>/dev/null && return 0
            done
        fi
    fi
    return 1
}

# 安全纯数据解析 svooc_tune.conf（绝不 source / eval，仅白名单键与格式校验）
load_svooc_conf() {
    [ -f "$SVOOC_CONF" ] || return 0
    while IFS= read -r _line || [ -n "$_line" ]; do
        _line=$(printf '%s' "$_line" | tr -d '\r')
        case "$_line" in
            ""|\#*) continue ;;
            *=*) ;;
            *) continue ;;
        esac
        _k="${_line%%=*}"
        _v="${_line#*=}"
        case "$_v" in
            \"*\") _v="${_v#\"}"; _v="${_v%\"}" ;;
            \'*\') _v="${_v#\'}"; _v="${_v%\'}" ;;
        esac
        case "$_k" in
            ENABLE)        case "$_v" in 0|1) ENABLE="$_v" ;; esac ;;
            BYPASS_LED)    case "$_v" in 0|1) BYPASS_LED="$_v" ;; esac ;;
            BYPASS_SMART)  case "$_v" in 0|1) BYPASS_SMART="$_v" ;; esac ;;
            CFG_STEPS)     case "$_v" in ""|*[!0-9:,]*) ;; *) CFG_STEPS="$_v" ;; esac ;;
            PROBE_HOLD_S)  case "$_v" in ""|*[!0-9]*) ;; *) PROBE_HOLD_S="$_v" ;; esac ;;
            HYST_TEMP)     case "$_v" in ""|*[!0-9]*) ;; *) HYST_TEMP="$_v" ;; esac ;;
            MAX_SLOPE)     case "$_v" in ""|*[!0-9]*) ;; *) MAX_SLOPE="$_v" ;; esac ;;
            MAX_SAFE_TEMP) case "$_v" in ""|*[!0-9]*) ;; *) MAX_SAFE_TEMP="$_v" ;; esac ;;
            BATT_MAX_TEMP) case "$_v" in ""|*[!0-9]*) ;; *) BATT_MAX_TEMP="$_v" ;; esac ;;
            STOP_SOC)      case "$_v" in ""|*[!0-9]*) ;; *) STOP_SOC="$_v" ;; esac ;;
            AP_MAX_TEMP)   case "$_v" in ""|*[!0-9]*) ;; *) AP_MAX_TEMP="$_v" ;; esac ;;
        esac
    done < "$SVOOC_CONF"
}

sanitize_name() {
    case "$1" in
        ""|*/*|*..*) return 1 ;;
        *.txt|*.csv|*.json) return 0 ;;
        *) return 1 ;;
    esac
}

find_odm_file() {
    if [ -f "$ODM_DIR/$1" ]; then
        echo "$ODM_DIR/$1"
        return 0
    fi
    for f in "$ODM_DIR"/*/"$1"; do
        if [ -f "$f" ]; then
            echo "$f"
            return 0
        fi
    done
}

ensure_copied() {
    NAME="$1"
    if [ ! -f "$CUSTOM_DIR/$NAME" ]; then
        ODM_FILE=$(find_odm_file "$NAME")
        if [ -n "$ODM_FILE" ] && [ -f "$ODM_FILE" ]; then
            cp -f "$ODM_FILE" "$CUSTOM_DIR/$NAME"
            chmod 0644 "$CUSTOM_DIR/$NAME"
            chcon u:object_r:oplus_lib_file:s0 "$CUSTOM_DIR/$NAME" 2>/dev/null
        fi
    fi
}

find_charger_pid() {
    pgrep -f "vendor\.oplus\.hardware\.charger.*service" 2>/dev/null | head -n 1
}

kill_charger() {
    pkill -f "vendor\.oplus\.hardware\.charger.*service" 2>/dev/null
}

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
    grep "effective=" "$ST" 2>/dev/null | head -n 1 | sed 's/.*effective=//; s/type=[^ ]* //; s/[[:space:]]\+/ /g'
}

fpsgo_read_val() {
    [ -r "$1" ] && cat "$1" 2>/dev/null | tr -d '\r\n ' || echo "-1"
}

num_or() {
    case "$1" in
        ""|*[!0-9-]*) echo "$2" ;;
        -|*-?*-*) echo "$2" ;;
        *) echo "$1" ;;
    esac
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

case "$1" in
status)
    PID=$(find_charger_pid)
    INJECTED="false"
    if [ -n "$PID" ] && grep -q "chg_hook" "/proc/$PID/maps" 2>/dev/null; then
        INJECTED="true"
    fi
    TEMP=$(cat /sys/class/power_supply/battery/temp 2>/dev/null || echo 0)
    VBAT=$(cat /sys/class/oplus_chg/battery/gauge_vbat 2>/dev/null || echo 0)
    SOC=$(cat /sys/class/oplus_chg/battery/chip_soc 2>/dev/null || echo 0)
    CURR=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null || echo 0)
    COOL=$(cat /sys/class/oplus_chg/battery/cool_down 2>/dev/null || echo 0)
    FAST=$(cat /sys/class/oplus_chg/usb/fast_chg_type 2>/dev/null || echo 0)
    VOOC_EFF=$(grep "effective=" /proc/oplus-votable/VOOC_CURR/status 2>/dev/null | sed 's/.*v=//')
    WIRED_EFF=$(grep "effective=" /proc/oplus-votable/WIRED_FCC/status 2>/dev/null | sed 's/.*v=//')
    USB_ONLINE=$(cat /sys/class/power_supply/usb/online 2>/dev/null | tr -d '\r\n ')
    USB_TYPE=$(cat /sys/class/power_supply/usb/type 2>/dev/null | tr -d '\r\n ')
    USB_SUB=$(grep -o '\[[^]]*\]' /sys/class/power_supply/usb/usb_type 2>/dev/null | tr -d '[]\r\n ')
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
        eval "$(dmesg 2>/dev/null | tail -n 300 | awk '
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
                if (vp != "") printf "VP_VOTES=\x27%s\x27\n", vp
                if (ib > 0)   printf "CP_IBUS=\x27%d\x27\n", ib
            }
        ')"
    fi
    IBUS="${CP_IBUS:-${USB_IBUS:-0}}"

    VOT_ACTIVE_SRC="WIRED_FCC"
    if [ "${USB_SUB:-}" = "UFCS" ] && [ -r /proc/oplus-votable/UFCS_CURR/status ]; then
        VOT_ACTIVE_SRC="UFCS_CURR"
    elif [ "${PPS_ING:-0}" = "1" ] && [ -r /proc/oplus-votable/PPS_CURR/status ]; then
        VOT_ACTIVE_SRC="PPS_CURR"
    elif [ "${VOOC_ING:-0}" = "1" ] && [ -r /proc/oplus-votable/VOOC_CURR/status ]; then
        VOT_ACTIVE_SRC="VOOC_CURR"
    elif [ ! -r /proc/oplus-votable/WIRED_FCC/status ] && [ -n "$CHG_VNAME" ]; then
        VOT_ACTIVE_SRC="$CHG_VNAME"
    fi
    VOT_ITEMS=""
    if [ -r "/proc/oplus-votable/$VOT_ACTIVE_SRC/status" ]; then
        VOT_ITEMS=$(awk '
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
        ' "/proc/oplus-votable/$VOT_ACTIVE_SRC/status" 2>/dev/null)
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
    SV_HYST="4"
    SV_SLOPE="15"
    SV_SAFE="445"
    SV_BTEMP="480"
    SV_SOC="80"
    SV_AP="620"
    SV_LED="0"
    SV_SMART="1"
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
        SV_SOC="${STOP_SOC:-$SV_SOC}"
        SV_AP="${AP_MAX_TEMP:-$SV_AP}"
        SV_LED="${BYPASS_LED:-$SV_LED}"
        SV_SMART="${BYPASS_SMART:-$SV_SMART}"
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
        if [ -r "$SVOOC_PARAM/status" ]; then
            read -r _kp SV_READY SV_MIN SV_MAX SV_SMAX SV_IDX SV_TEMP SV_OUT _c _o < "$SVOOC_PARAM/status" 2>/dev/null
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
    SV_SAFE=$(num_or "$SV_SAFE" 445)
    SV_BTEMP=$(num_or "$SV_BTEMP" 480)
    SV_SOC=$(num_or "$SV_SOC" 80)
    SV_AP=$(num_or "$SV_AP" 620)
    SV_LED=$(num_or "$SV_LED" 0)
    SV_SMART=$(num_or "$SV_SMART" 1)

    NEGO_PWR=$(cat /sys/class/oplus_chg/common/cpa_power 2>/dev/null)
    if [ -z "$NEGO_PWR" ] || [ "$NEGO_PWR" = "0" ]; then
        NEGO_PWR=$(cat /sys/class/oplus_chg/common/adapter_power 2>/dev/null)
    fi
    if [ -z "$NEGO_PWR" ] || [ "$NEGO_PWR" = "0" ]; then
        NEGO_PWR=$(cat /sys/class/oplus_chg/common/ui_power 2>/dev/null)
    fi
    NEGO_PWR=$(num_or "$NEGO_PWR" 0)

    printf '{"pid":"%s","injected":%s,"temp":%s,"vbat":%s,"soc":%s,"curr":%s,"vbus":%s,"ibus":%s,"nego_pwr":%s,"cool_down":%s,"fast_type":%s,"usb_online":%s,"usb_type":"%s","usb_sub":"%s","vooc_eff":"%s","wired_eff":"%s","has_default":%s,"has_hyper":%s,"mtk_supported":%s,"mtk_pid":"%s","mtk_injected":%s,"mtk_chg_disabled":%s,"ap_ntc":%s,"mtk_cooler_state":%s,"votable_supported":%s,"votable_writable":%s,"cd_force_active":%s,"cd_force_val":%s,"cd_eff":"%s","chg_vname":"%s","chg_force_active":%s,"chg_force_val":%s,"chg_eff":"%s","vooc_ing":%s,"pps_ing":%s,"vp_votes":"%s","vot_src":"%s","vot_items":"%s","sv_ko":%s,"sv_loaded":%s,"sv_en":%s,"sv_ready":%s,"sv_min":%s,"sv_max":%s,"sv_smax":%s,"sv_idx":%s,"sv_temp":%s,"sv_out":%s,"sv_steps":"%s","sv_hold":%s,"sv_hyst":%s,"sv_slope":%s,"sv_safe":%s,"sv_btemp":%s,"sv_soc":%s,"sv_ap":%s,"sv_led":%s,"sv_smart":%s}\n' \
        "$PID" "$INJECTED" "$TEMP" "$VBAT" "$SOC" "$CURR" "$USB_VBUS" "$IBUS" "$NEGO_PWR" "$COOL" "$FAST" "$USB_ONLINE" "$USB_TYPE" "$USB_SUB" "${VOOC_EFF:-0}" "${WIRED_EFF:-0}" "$HAS_DEFAULT" "$HAS_HYPER" \
        "$MTK_SUP" "$MTK_PID" "$MTK_INJ" "$MTK_DIS" "$AP_NTC" "$MTK_COOL_STATE" \
        "$VOT_SUP" "$VOT_WR" "$CD_ACT" "$CD_VAL" "$CD_EFF" "$CHG_VNAME" "$CHG_VACT" "$CHG_VVAL" "$CHG_VEFF" \
        "$VOOC_ING" "$PPS_ING" "$VP_VOTES" "$VOT_ACTIVE_SRC" "$VOT_ITEMS" \
        "$SV_KO" "$SV_LOADED" "$SV_EN" "$SV_READY" "$SV_MIN" "$SV_MAX" "$SV_SMAX" "$SV_IDX" "$SV_TEMP" "$SV_OUT" \
        "$SV_STEPS" "$SV_HOLD" "$SV_HYST" "$SV_SLOPE" "$SV_SAFE" "$SV_BTEMP" "$SV_SOC" "$SV_AP" "$SV_LED" "$SV_SMART"
    ;;

read)
    NAME="$2"
    MODE="${3:-current}"
    sanitize_name "$NAME" || { echo "ERR: invalid filename"; exit 1; }
    if [ "$MODE" = "factory" ]; then
        ODM_FILE=$(find_odm_file "$NAME")
        if [ -n "$ODM_FILE" ] && [ -f "$ODM_FILE" ]; then
            echo "SOURCE:factory"
            cat "$ODM_FILE"
        else
            echo "ERR: factory file not found"
            exit 1
        fi
        exit 0
    fi
    ensure_copied "$NAME"
    if [ -f "$CUSTOM_DIR/$NAME" ]; then
        ODM_FILE=$(find_odm_file "$NAME")
        if [ -n "$ODM_FILE" ] && cmp -s "$CUSTOM_DIR/$NAME" "$ODM_FILE"; then
            echo "SOURCE:official"
        else
            echo "SOURCE:custom"
        fi
        cat "$CUSTOM_DIR/$NAME"
    else
        echo "ERR: file not found"
        exit 1
    fi
    ;;

save)
    NAME="$2"
    B64="$3"
    sanitize_name "$NAME" || { echo "ERR: invalid filename"; exit 1; }
    [ -n "$B64" ] || { echo "ERR: empty payload"; exit 1; }
    TMP="$CUSTOM_DIR/.${NAME}.tmp"
    printf '%s' "$B64" | base64 -d > "$TMP" || { rm -f "$TMP"; echo "ERR: base64 decode failed"; exit 1; }
    mv "$TMP" "$CUSTOM_DIR/$NAME"
    chmod 0644 "$CUSTOM_DIR/$NAME"
    chcon u:object_r:oplus_lib_file:s0 "$CUSTOM_DIR/$NAME" 2>/dev/null
    echo "OK: saved $CUSTOM_DIR/$NAME"
    ;;

restore)
    NAME="$2"
    sanitize_name "$NAME" || { echo "ERR: invalid filename"; exit 1; }
    ODM_FILE=$(find_odm_file "$NAME")
    if [ -n "$ODM_FILE" ] && [ -f "$ODM_FILE" ]; then
        cp -f "$ODM_FILE" "$CUSTOM_DIR/$NAME"
        chmod 0644 "$CUSTOM_DIR/$NAME"
        chcon u:object_r:oplus_lib_file:s0 "$CUSTOM_DIR/$NAME" 2>/dev/null
        echo "OK: restored $CUSTOM_DIR/$NAME from $ODM_FILE"
    else
        rm -f "$CUSTOM_DIR/$NAME"
        echo "OK: removed $CUSTOM_DIR/$NAME"
    fi
    ;;

inject)
    if [ ! -x "$INJECT" ] || [ ! -f "$HOOK_SO" ]; then
        echo "ERR: injector or hook.so missing in $MODDIR/tools"
        exit 1
    fi
    "$INJECT" "$HOOK_SO"
    ;;

enable)
    rm -f "$DISABLE_FLAG" 2>/dev/null
    if [ ! -x "$INJECT" ] || [ ! -f "$HOOK_SO" ]; then
        echo "ERR: injector or hook.so missing in $MODDIR/tools"
        exit 1
    fi
    "$INJECT" "$HOOK_SO"
    ;;

disable)
    mkdir -p /data/adb/horae_policy 2>/dev/null
    touch "$DISABLE_FLAG"
    OLD_PID=$(find_charger_pid)
    kill_charger
    i=0
    NEW_PID=""
    while [ $i -lt 80 ]; do
        CAND=$(find_charger_pid)
        if [ -n "$CAND" ] && [ "$CAND" != "$OLD_PID" ]; then
            NEW_PID="$CAND"
            break
        fi
        sleep 0.05
        i=$((i + 1))
    done
    echo "OK: disabled & restarted charger service (pid=${NEW_PID:-unknown})"
    ;;

reload)
    OLD_PID=$(find_charger_pid)
    kill_charger
    i=0
    NEW_PID=""
    while [ $i -lt 80 ]; do
        CAND=$(find_charger_pid)
        if [ -n "$CAND" ] && [ "$CAND" != "$OLD_PID" ]; then
            NEW_PID="$CAND"
            break
        fi
        sleep 0.05
        i=$((i + 1))
    done
    if [ -z "$NEW_PID" ]; then
        echo "ERR: charger service did not restart"
        exit 1
    fi
    if [ -f "$DISABLE_FLAG" ]; then
        echo "OK: restarted without inject (disabled)"
        exit 0
    fi
    sleep 0.2
    "$INJECT" "$HOOK_SO"
    ;;

mtk_disable)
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
    ;;

mtk_enable)
    mtk_is_supported || { echo "ERR: MTK thermal_core not supported on this device"; exit 1; }
    rm -f "$MTK_DISABLE_FLAG" 2>/dev/null
    rm -rf "$MTK_CUSTOM_DIR" 2>/dev/null
    mtk_reload_policy
    echo "OK: MTK charger-cooler restored to factory"
    ;;

votable_cooldown_off)
    [ -d /proc/oplus-votable/COOL_DOWN ] || { echo "ERR: COOL_DOWN votable not found"; exit 1; }
    mkdir -p /data/adb/horae_policy 2>/dev/null
    votable_force_set COOL_DOWN 1 0 || { echo "ERR: write COOL_DOWN force_active failed"; exit 1; }
    touch /data/adb/horae_policy/votable_cooldown_off
    echo "OK: COOL_DOWN votable forced to 0 (locked 0444)"
    ;;

votable_cooldown_on)
    rm -f /data/adb/horae_policy/votable_cooldown_off 2>/dev/null
    votable_force_set COOL_DOWN 0 0 2>/dev/null
    echo "OK: COOL_DOWN votable restored"
    ;;

votable_curr_set)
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
    ;;

votable_curr_off)
    VNAME="${2:-VOOC_CURR}"
    rm -f /data/adb/horae_policy/votable_curr_override 2>/dev/null
    for vn in VOOC_CURR PPS_CURR UFCS_CURR WIRED_FCC FCC; do
        [ -e "/proc/oplus-votable/$vn/force_active" ] && votable_force_set "$vn" 0 "" 2>/dev/null
    done
    echo "OK: current votable override cleared"
    ;;

other_status)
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
    ;;

other_cpulimit_off)
    mkdir -p /data/adb/horae_policy 2>/dev/null
    setprop persist.vendor.enable.cpulimit false 2>/dev/null
    [ -e /proc/game_opt/disable_cpufreq_limit ] && echo 1 > /proc/game_opt/disable_cpufreq_limit 2>/dev/null
    touch /data/adb/horae_policy/cpulimit_disabled
    echo "OK: cpulimit disabled (disable_cpufreq_limit=1)"
    ;;

other_cpulimit_on)
    rm -f /data/adb/horae_policy/cpulimit_disabled 2>/dev/null
    setprop persist.vendor.enable.cpulimit true 2>/dev/null
    [ -e /proc/game_opt/disable_cpufreq_limit ] && echo 0 > /proc/game_opt/disable_cpufreq_limit 2>/dev/null
    echo "OK: cpulimit enabled (disable_cpufreq_limit=0)"
    ;;

other_apply_fpsgo)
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
    ;;

other_reset_fpsgo)
    rm -f /data/adb/horae_policy/fpsgo_temp.conf 2>/dev/null
    echo "OK: FPSGO custom persistence cleared (reboot restores kernel default)"
    ;;

svooc_tune_reload)
    mkdir -p /data/adb/horae_policy 2>/dev/null
    ENABLE=0
    CFG_STEPS="405:22,415:18,425:15,435:12"
    PROBE_HOLD_S=12
    HYST_TEMP=4
    MAX_SLOPE=15
    MAX_SAFE_TEMP=445
    BATT_MAX_TEMP=480
    STOP_SOC=80
    BYPASS_LED=0
    BYPASS_SMART=1
    if [ -f "$SVOOC_CONF" ]; then
        load_svooc_conf
    else
        cat > "$SVOOC_CONF" <<'EOF'
ENABLE=0
CFG_STEPS="405:22,415:18,425:15,435:12"
PROBE_HOLD_S=12
HYST_TEMP=4
MAX_SLOPE=15
MAX_SAFE_TEMP=445
BATT_MAX_TEMP=480
STOP_SOC=80
AP_MAX_TEMP=620
BYPASS_LED=0
BYPASS_SMART=1
EOF
    fi
    if [ ! -d "$SVOOC_PARAM" ]; then
        svooc_insmod_auto || { echo "ERR: insmod svooc_tune.ko failed (kernel mismatch)"; exit 1; }
    fi
    printf '%s\n' "$CFG_STEPS" > "$SVOOC_PARAM/cfg_steps" || { echo "ERR: invalid cfg_steps"; exit 1; }
    printf '%s\n' "$PROBE_HOLD_S" > "$SVOOC_PARAM/probe_hold_s" || exit 1
    printf '%s\n' "$HYST_TEMP" > "$SVOOC_PARAM/hyst_temp" || exit 1
    printf '%s\n' "$MAX_SLOPE" > "$SVOOC_PARAM/max_slope" || exit 1
    printf '%s\n' "$MAX_SAFE_TEMP" > "$SVOOC_PARAM/max_safe_temp" || exit 1
    printf '%s\n' "$BATT_MAX_TEMP" > "$SVOOC_PARAM/batt_max_temp" || exit 1
    printf '%s\n' "$STOP_SOC" > "$SVOOC_PARAM/stop_soc" || exit 1
    [ -w "$SVOOC_PARAM/ap_max_temp" ] && printf '%s\n' "${AP_MAX_TEMP:-620}" > "$SVOOC_PARAM/ap_max_temp" 2>/dev/null || true
    [ -w "$SVOOC_PARAM/bypass_led_on" ] && printf '%s\n' "${BYPASS_LED:-0}" > "$SVOOC_PARAM/bypass_led_on" 2>/dev/null || true
    [ -w "$SVOOC_PARAM/bypass_smart_chg" ] && printf '%s\n' "${BYPASS_SMART:-1}" > "$SVOOC_PARAM/bypass_smart_chg" 2>/dev/null || true
    printf '1\n' > "$SVOOC_PARAM/reload" || { echo "ERR: kernel reload rejected"; exit 1; }
    printf '%s\n' "$ENABLE" > "$SVOOC_PARAM/enable" || exit 1
    echo "OK: svooc_tune reloaded (enable=$ENABLE stop_soc=$STOP_SOC ap_max=${AP_MAX_TEMP:-620} led=${BYPASS_LED:-0} smart=${BYPASS_SMART:-1})"
    ;;

svooc_tune_apply)
    _EN="${2:-1}"
    _STEPS="${3:-405:22,415:18,425:15,435:12}"
    _HOLD="${4:-12}"
    _HYST="${5:-4}"
    _SLOPE="${6:-15}"
    _SAFE="${7:-445}"
    _BTEMP="${8:-480}"
    _SOC="${9:-80}"
    _AP="${10:-620}"
    _LED="${11:-0}"
    _SMART="${12:-1}"
    echo "$_EN" | grep -qE '^[01]$' || { echo "ERR: invalid enable"; exit 1; }
    echo "$_LED" | grep -qE '^[01]$' || { echo "ERR: invalid bypass_led"; exit 1; }
    echo "$_SMART" | grep -qE '^[01]$' || { echo "ERR: invalid bypass_smart"; exit 1; }
    echo "$_STEPS" | grep -qE '^[0-9:,]+$' || { echo "ERR: invalid steps format"; exit 1; }
    for _n in "$_HOLD" "$_HYST" "$_SLOPE" "$_SAFE" "$_BTEMP" "$_SOC" "$_AP"; do
        echo "$_n" | grep -qE '^[0-9]+$' || { echo "ERR: non-numeric param"; exit 1; }
    done
    mkdir -p /data/adb/horae_policy 2>/dev/null
    cat > "$SVOOC_CONF.tmp" <<EOF
ENABLE=$_EN
CFG_STEPS="$_STEPS"
PROBE_HOLD_S=$_HOLD
HYST_TEMP=$_HYST
MAX_SLOPE=$_SLOPE
MAX_SAFE_TEMP=$_SAFE
BATT_MAX_TEMP=$_BTEMP
STOP_SOC=$_SOC
AP_MAX_TEMP=$_AP
BYPASS_LED=$_LED
BYPASS_SMART=$_SMART
EOF
    mv -f "$SVOOC_CONF.tmp" "$SVOOC_CONF"
    if [ -d "$SVOOC_PARAM" ] || [ -f "$SVOOC_KO" ]; then
        sh "$0" svooc_tune_reload
    else
        echo "OK: saved $SVOOC_CONF (svooc_tune.ko not present yet)"
    fi
    ;;

*)
    echo "Usage: $0 {status|read|save|restore|inject|enable|disable|reload|mtk_disable|mtk_enable|votable_cooldown_off|votable_cooldown_on|votable_curr_set|votable_curr_off|other_status|other_apply_fpsgo|other_reset_fpsgo|svooc_tune_reload|svooc_tune_apply}"
    exit 1
    ;;
esac
