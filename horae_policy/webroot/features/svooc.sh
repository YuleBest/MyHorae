#!/system/bin/sh
# Feature module: svooc_tune kernel module loader, safe config parser, and apply/reload handlers
# Sourced by chg_ctl.sh (expects MODDIR, SVOOC_KO, SVOOC_CONF, SVOOC_PARAM, _KVER, _PSZ).

SVOOC_STATE_DIR="${SVOOC_STATE_DIR:-/data/adb/horae_policy}"
SVOOC_INSMOD_BIN="${SVOOC_INSMOD_BIN:-insmod}"

svooc_try_one() {
    _cand="$1"
    [ -f "$_cand" ] || return 1
    _key="${_KFULL}|${_cand}"
    if [ -f "$_BAD_FILE" ] && grep -qxF "$_key" "$_BAD_FILE" 2>/dev/null; then
        return 1
    fi
    printf '%s\n' "$_key" > "$_TRY_FILE" 2>/dev/null
    sync 2>/dev/null || true
    "$SVOOC_INSMOD_BIN" "$_cand" 2>/dev/null
    _rc=$?
    rm -f "$_TRY_FILE" 2>/dev/null
    if [ "$_rc" -eq 0 ]; then
        printf '%s\n' "$_key" > "$_GOOD_FILE" 2>/dev/null
        return 0
    fi
    return 1
}

svooc_insmod_auto() {
    mkdir -p "$SVOOC_STATE_DIR" 2>/dev/null
    _KFULL="${_KFULL_OVERRIDE:-$(uname -r 2>/dev/null || echo unknown)}"
    _TRY_FILE="$SVOOC_STATE_DIR/ko_trying"
    _BAD_FILE="$SVOOC_STATE_DIR/ko_bad.list"
    _GOOD_FILE="$SVOOC_STATE_DIR/ko_good"
    _MANIFEST="$SVOOC_STATE_DIR/ko_manifest.conf"

    # 预检清单门禁：OTA 升级驱动变更时自动重算；未通过安全匹配校验则拒绝加载 .ko
    if [ -f "$_MANIFEST" ]; then
        _m_blocked=$(sed -n 's/^KO_BLOCKED=//p' "$_MANIFEST" 2>/dev/null | head -n 1 | tr -d '\r')
        _m_path=$(sed -n 's/^KO_PATH=//p' "$_MANIFEST" 2>/dev/null | head -n 1 | tr -d '\r')
        _m_sha=$(sed -n 's/^KO_SHA256=//p' "$_MANIFEST" 2>/dev/null | head -n 1 | tr -d '\r')
        if [ -n "$_m_path" ] && [ -r "$_m_path" ] && [ -x "$MODDIR/tools/ko_probe" ]; then
            _cur_sha=$(sha256sum "$_m_path" 2>/dev/null | awk '{print $1}')
            if [ -n "$_cur_sha" ] && [ "$_cur_sha" != "$_m_sha" ]; then
                _p_out=$("$MODDIR/tools/ko_probe" "$_m_path" 2>&1)
                _p_rc=$?
                {
                    printf '%s\n' "$_p_out"
                    printf 'KO_SHA256=%s\n' "$_cur_sha"
                    printf 'KO_BLOCKED=%d\n' "$([ "$_p_rc" -eq 0 ] && echo 0 || echo 1)"
                } > "$_MANIFEST" 2>/dev/null
                _m_blocked=$([ "$_p_rc" -eq 0 ] && echo 0 || echo 1)
            fi
        fi
        if [ "$_m_blocked" = "1" ]; then
            return 1
        fi
    fi

    # 防卡米熔断：若上次 insmod 触发内核重启导致 ko_trying 残留，永久拉黑该 .ko（绑定当前内核版本）
    if [ -f "$_TRY_FILE" ]; then
        _prev_try=$(head -n 1 "$_TRY_FILE" 2>/dev/null | tr -d '\r\n')
        if [ -n "$_prev_try" ]; then
            touch "$_BAD_FILE" 2>/dev/null
            grep -qxF "$_prev_try" "$_BAD_FILE" 2>/dev/null || printf '%s\n' "$_prev_try" >> "$_BAD_FILE"
        fi
        rm -f "$_TRY_FILE" 2>/dev/null
    fi

    # 1. 优先加载当前内核已验证成功的缓存 .ko
    if [ -f "$_GOOD_FILE" ]; then
        _good_line=$(head -n 1 "$_GOOD_FILE" 2>/dev/null | tr -d '\r\n')
        case "$_good_line" in
            "${_KFULL}|"*)
                _good_ko="${_good_line#*|}"
                svooc_try_one "$_good_ko" && return 0
                ;;
        esac
    fi

    # 2. 天玑平台优先尝试对应 -mtk 变体，减少跨平台探测
    _PLAT=$(getprop ro.board.platform 2>/dev/null | tr -d '\r\n ')
    _HW=$(getprop ro.hardware 2>/dev/null | tr -d '\r\n ')
    _MTK_FIRST=""
    case "${_PLAT}|${_HW}" in
        mt*|MT*|*"|mt"*|*"|MT"*)
            if [ -n "${_KTAG:-}" ] && [ -f "$MODDIR/tools/ko/${_KTAG}-mtk/svooc_tune.ko" ]; then
                _MTK_FIRST="$MODDIR/tools/ko/${_KTAG}-mtk/svooc_tune.ko"
                svooc_try_one "$_MTK_FIRST" && return 0
            fi
            ;;
    esac

    # 3. 尝试首选默认 .ko
    svooc_try_one "$SVOOC_KO" && return 0

    # 4. 按相同内核大版本与页大小遍历其余 KMI 变体（自动跳过已拉黑项）
    if [ -n "$_KVER" ] && [ -d "$MODDIR/tools/ko" ]; then
        if [ "$_PSZ" = "16384" ]; then
            for _cand in "$MODDIR/tools/ko/${_KVER}-16k"-*/svooc_tune.ko; do
                [ -f "$_cand" ] || continue
                [ "$_cand" = "$SVOOC_KO" ] && continue
                [ "$_cand" = "$_MTK_FIRST" ] && continue
                svooc_try_one "$_cand" && return 0
            done
        else
            for _cand in "$MODDIR/tools/ko/${_KVER}"-*/svooc_tune.ko; do
                [ -f "$_cand" ] || continue
                case "$_cand" in
                    */"${_KVER}-16k"/svooc_tune.ko|*/"${_KVER}-16k"-*/svooc_tune.ko) continue ;;
                esac
                [ "$_cand" = "$SVOOC_KO" ] && continue
                [ "$_cand" = "$_MTK_FIRST" ] && continue
                svooc_try_one "$_cand" && return 0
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
            BYPASS_FULL)   case "$_v" in 0|1) BYPASS_FULL="$_v" ;; esac ;;
            DEBUG_LOG)     case "$_v" in 0|1) DEBUG_LOG="$_v" ;; esac ;;
            CFG_STEPS)     case "$_v" in ""|*[!0-9:,]*) ;; *) CFG_STEPS="$_v" ;; esac ;;
            CFG_CURVE)     case "$_v" in ""|*[!0-9:,]*) ;; *) CFG_CURVE="$_v" ;; esac ;;
            CFG_PUC_CURVE) case "$_v" in ""|*[!0-9:,]*) ;; *) CFG_PUC_CURVE="$_v" ;; esac ;;
            PROBE_HOLD_S)  case "$_v" in ""|*[!0-9]*) ;; *) PROBE_HOLD_S="$_v" ;; esac ;;
            HYST_TEMP)     case "$_v" in ""|*[!0-9]*) ;; *) HYST_TEMP="$_v" ;; esac ;;
            MAX_SLOPE)     case "$_v" in ""|*[!0-9]*) ;; *) MAX_SLOPE="$_v" ;; esac ;;
            MAX_SAFE_TEMP) case "$_v" in ""|*[!0-9]*) ;; *) MAX_SAFE_TEMP="$_v" ;; esac ;;
            BATT_MAX_TEMP) case "$_v" in ""|*[!0-9]*) ;; *) BATT_MAX_TEMP="$_v" ;; esac ;;
            COOL_HYST)     case "$_v" in ""|*[!0-9]*) ;; *) COOL_HYST="$_v" ;; esac ;;
            STOP_SOC)      case "$_v" in ""|*[!0-9]*) ;; *) STOP_SOC="$_v" ;; esac ;;
            AP_MAX_TEMP)   case "$_v" in ""|*[!0-9]*) ;; *) AP_MAX_TEMP="$_v" ;; esac ;;
            CTRL_MODE)     case "$_v" in 0|1) CTRL_MODE="$_v" ;; esac ;;
            TARGET_TEMP)   case "$_v" in ""|*[!0-9]*) ;; *) TARGET_TEMP="$_v" ;; esac ;;
            PID_PROFILE)   case "$_v" in 0|1|2) PID_PROFILE="$_v" ;; esac ;;
            PROTO_MODE)    case "$_v" in 0|1|2|3|4) PROTO_MODE="$_v" ;; esac ;;
        esac
    done < "$SVOOC_CONF"
}

# 从普通充电曲线文件提取指定协议的 temp01:ma:hyst01 点阵（按温度严格升序，最多 24 点）
svooc_extract_curve_proto() {
    _cfile="$1"
    _proto="$2"
    [ -r "$_cfile" ] || return 0
    awk -v proto="$_proto" '
        BEGIN { in_blk = 0; n = 0; last_t = -9999; start_tag = proto "_THERMAL_CONTROL_START"; end_tag = proto "_THERMAL_CONTROL_END" }
        {
            gsub(/\r/, "")
            if ($0 == start_tag) { in_blk = 1; next }
            if ($0 == end_tag)   { in_blk = 0; exit }
            if (!in_blk) next
            if ($0 ~ /^[[:space:]]*$/ || $0 ~ /^[[:space:]]*#/) next
            cnt = split($0, a, ",")
            if (cnt < 2) next
            t = int(a[1] + 0)
            ma = int(a[2] + 0)
            h = (cnt >= 3) ? int(a[3] + 0) : 4
            if (t < 200 || t > 600 || ma < 500 || ma > 12000) next
            if (h < 0) h = 0
            if (h > 50) h = 50
            if (t <= last_t) next
            if (n >= 24) next
            item = t ":" ma ":" h
            next_len = length(out) + (out != "" ? 1 : 0) + length(item)
            if (next_len > 360) next
            last_t = t
            n++
            if (out != "") out = out ","
            out = out item
        }
        END { printf "%s", out }
    ' "$_cfile" 2>/dev/null
}

svooc_resolve_curve_file() {
    _cdir="${CUSTOM_DIR:-/data/adb/horae_policy/curves}"
    for _cname in charging_hyper_mode_config.txt charging_thermal_config_default.txt; do
        if [ -r "$_cdir/$_cname" ]; then
            printf '%s' "$_cdir/$_cname"
            return 0
        fi
    done
    if command -v find_odm_file >/dev/null 2>&1; then
        _odm=$(find_odm_file "charging_hyper_mode_config.txt")
        if [ -n "$_odm" ] && [ -r "$_odm" ]; then
            printf '%s' "$_odm"
            return 0
        fi
    fi
    return 1
}

cmd_svooc_tune_reload() {
    mkdir -p /data/adb/horae_policy 2>/dev/null
    ENABLE=0
    CFG_STEPS="405:22,415:18,425:15,435:12"
    CFG_CURVE=""
    CFG_PUC_CURVE=""
    PROBE_HOLD_S=12
    HYST_TEMP=10
    MAX_SLOPE=15
    MAX_SAFE_TEMP=470
    BATT_MAX_TEMP=480
    COOL_HYST=10
    STOP_SOC=80
    AP_MAX_TEMP=700
    BYPASS_LED=1
    BYPASS_SMART=1
    BYPASS_FULL=1
    CTRL_MODE=1
    TARGET_TEMP=440
    PID_PROFILE=2
    PROTO_MODE=0
    DEBUG_LOG=1
    if [ -f "$SVOOC_CONF" ]; then
        load_svooc_conf
    else
        cat > "$SVOOC_CONF" <<'EOF'
ENABLE=0
CFG_STEPS="405:22,415:18,425:15,435:12"
PROBE_HOLD_S=12
HYST_TEMP=10
MAX_SLOPE=15
MAX_SAFE_TEMP=470
BATT_MAX_TEMP=480
COOL_HYST=10
STOP_SOC=80
AP_MAX_TEMP=700
BYPASS_LED=1
BYPASS_SMART=1
BYPASS_FULL=1
CTRL_MODE=1
TARGET_TEMP=440
PID_PROFILE=2
PROTO_MODE=0
DEBUG_LOG=1
EOF
    fi
    # 优先从普通充电分协议曲线文件提取 SVOOC / PPS / UFCS 独立曲线
    CFG_UFCS_CURVE=""
    _CFILE=$(svooc_resolve_curve_file)
    if [ -n "$_CFILE" ] && [ -r "$_CFILE" ]; then
        _EX_SV=$(svooc_extract_curve_proto "$_CFILE" "SVOOC")
        [ -z "$_EX_SV" ] && _EX_SV=$(svooc_extract_curve_proto "$_CFILE" "VOOC")
        [ -n "$_EX_SV" ] && CFG_CURVE="$_EX_SV"
        _EX_PPS=$(svooc_extract_curve_proto "$_CFILE" "PPS")
        _EX_UFCS=$(svooc_extract_curve_proto "$_CFILE" "UFCS")
        [ -n "$_EX_PPS" ] && CFG_PUC_CURVE="$_EX_PPS"
        [ -n "$_EX_UFCS" ] && CFG_UFCS_CURVE="$_EX_UFCS"
    fi
    if [ ! -d "$SVOOC_PARAM" ]; then
        svooc_insmod_auto || { echo "ERR: insmod svooc_tune.ko failed (kernel mismatch)"; exit 1; }
    fi
    # 兼容旧版单 cfg_puc_curve 内核模块：若无 cfg_ufcs_curve 节点则沿用 PPS->UFCS 回退
    if [ ! -w "$SVOOC_PARAM/cfg_ufcs_curve" ] && [ -z "$CFG_PUC_CURVE" ] && [ -n "$CFG_UFCS_CURVE" ]; then
        CFG_PUC_CURVE="$CFG_UFCS_CURVE"
    fi
    # 注意：必须使用 shell 内建 echo 单次 write() 写入 sysfs；Android Toybox printf '%s\n' 会拆成两次 write()，第二次单独写 "\n" 会导致 int/bool 参数返回 -EINVAL
    echo "$CFG_STEPS" > "$SVOOC_PARAM/cfg_steps" || { echo "ERR: invalid cfg_steps"; exit 1; }
    [ -w "$SVOOC_PARAM/cfg_curve" ] && echo "$CFG_CURVE" > "$SVOOC_PARAM/cfg_curve" 2>/dev/null || true
    [ -w "$SVOOC_PARAM/cfg_puc_curve" ] && echo "$CFG_PUC_CURVE" > "$SVOOC_PARAM/cfg_puc_curve" 2>/dev/null || true
    [ -w "$SVOOC_PARAM/cfg_ufcs_curve" ] && echo "$CFG_UFCS_CURVE" > "$SVOOC_PARAM/cfg_ufcs_curve" 2>/dev/null || true
    echo "$PROBE_HOLD_S" > "$SVOOC_PARAM/probe_hold_s" || { echo "ERR: write probe_hold_s failed"; exit 1; }
    echo "$HYST_TEMP" > "$SVOOC_PARAM/hyst_temp" || { echo "ERR: write hyst_temp failed"; exit 1; }
    echo "$MAX_SLOPE" > "$SVOOC_PARAM/max_slope" || { echo "ERR: write max_slope failed"; exit 1; }
    echo "$MAX_SAFE_TEMP" > "$SVOOC_PARAM/max_safe_temp" || { echo "ERR: write max_safe_temp failed"; exit 1; }
    echo "$BATT_MAX_TEMP" > "$SVOOC_PARAM/batt_max_temp" || { echo "ERR: write batt_max_temp failed"; exit 1; }
    [ -w "$SVOOC_PARAM/cool_hyst" ] && echo "${COOL_HYST:-15}" > "$SVOOC_PARAM/cool_hyst" 2>/dev/null || true
    echo "$STOP_SOC" > "$SVOOC_PARAM/stop_soc" || { echo "ERR: write stop_soc failed"; exit 1; }
    [ -w "$SVOOC_PARAM/ap_max_temp" ] && echo "${AP_MAX_TEMP:-680}" > "$SVOOC_PARAM/ap_max_temp" 2>/dev/null || true
    [ -w "$SVOOC_PARAM/bypass_led_on" ] && echo "${BYPASS_LED:-0}" > "$SVOOC_PARAM/bypass_led_on" 2>/dev/null || true
    [ -w "$SVOOC_PARAM/bypass_smart_chg" ] && echo "${BYPASS_SMART:-1}" > "$SVOOC_PARAM/bypass_smart_chg" 2>/dev/null || true
    [ -w "$SVOOC_PARAM/bypass_full_limit" ] && echo "${BYPASS_FULL:-1}" > "$SVOOC_PARAM/bypass_full_limit" 2>/dev/null || true
    [ -w "$SVOOC_PARAM/ctrl_mode" ] && echo "${CTRL_MODE:-1}" > "$SVOOC_PARAM/ctrl_mode" 2>/dev/null || true
    [ -w "$SVOOC_PARAM/target_temp" ] && echo "${TARGET_TEMP:-425}" > "$SVOOC_PARAM/target_temp" 2>/dev/null || true
    [ -w "$SVOOC_PARAM/pid_profile" ] && echo "${PID_PROFILE:-1}" > "$SVOOC_PARAM/pid_profile" 2>/dev/null || true
    [ -w "$SVOOC_PARAM/proto_mode" ] && echo "${PROTO_MODE:-0}" > "$SVOOC_PARAM/proto_mode" 2>/dev/null || true
    [ -w "$SVOOC_PARAM/debug_log" ] && echo "${DEBUG_LOG:-1}" > "$SVOOC_PARAM/debug_log" 2>/dev/null || true
    echo "1" > "$SVOOC_PARAM/reload" || { echo "ERR: kernel reload rejected"; exit 1; }
    echo "$ENABLE" > "$SVOOC_PARAM/enable" || { echo "ERR: write enable failed"; exit 1; }
    svooc_sync_proto_votables "$ENABLE" "${PROTO_MODE:-0}"
    echo "OK: svooc_tune reloaded (enable=$ENABLE mode=${CTRL_MODE:-1} target=${TARGET_TEMP:-425} prof=${PID_PROFILE:-1} proto=${PROTO_MODE:-0} cool=${COOL_HYST:-15} stop_soc=$STOP_SOC ap_max=${AP_MAX_TEMP:-680})"
}

svooc_sync_proto_votables() {
    _sp_en="${1:-0}"
    _sp_mode="${2:-0}"
    [ "$_sp_en" = "1" ] || _sp_mode="0"
    _sp_ufcs=0
    _sp_pps=0
    _sp_vooc=0
    case "$_sp_mode" in
        1) _sp_ufcs=1 ;;
        2) _sp_ufcs=1; _sp_pps=1 ;;
        3) _sp_vooc=1; _sp_ufcs=1 ;;
        4) _sp_vooc=1; _sp_pps=1 ;;
    esac
    for _sp_pair in "UFCS_DISABLE:$_sp_ufcs" "PPS_DISABLE:$_sp_pps" "VOOC_DISABLE:$_sp_vooc"; do
        _sp_vn="${_sp_pair%%:*}"
        _sp_want="${_sp_pair#*:}"
        _sp_fa="/proc/oplus-votable/$_sp_vn/force_active"
        [ -e "$_sp_fa" ] || continue
        _sp_cur=$(cat "$_sp_fa" 2>/dev/null | tr -d '\r\n ')
        if [ "$_sp_want" = "1" ]; then
            command -v votable_force_set >/dev/null 2>&1 && votable_force_set "$_sp_vn" 1 1 >/dev/null 2>&1 || true
        elif [ "$_sp_cur" = "1" ]; then
            command -v votable_force_set >/dev/null 2>&1 && votable_force_set "$_sp_vn" 0 0 >/dev/null 2>&1 || true
        fi
    done
}

cmd_svooc_tune_apply() {
    _EN="${2:-1}"
    _STEPS="${3:-405:22,415:18,425:15,435:12}"
    _HOLD="${4:-12}"
    _HYST="${5:-10}"
    _SLOPE="${6:-15}"
    _SAFE="${7:-470}"
    _BTEMP="${8:-480}"
    _SOC="${9:-80}"
    _AP="${10:-700}"
    _LED="${11:-1}"
    _SMART="${12:-1}"
    _FULL="${13:-1}"
    _COOL="${14:-10}"
    _MODE="${15:-1}"
    _TARGET="${16:-440}"
    _PROF="${17:-2}"
    _PMODE="${18:-0}"
    _DBG="${19:-1}"
    echo "$_EN" | grep -qE '^[01]$' || { echo "ERR: invalid enable"; exit 1; }
    echo "$_LED" | grep -qE '^[01]$' || { echo "ERR: invalid bypass_led"; exit 1; }
    echo "$_SMART" | grep -qE '^[01]$' || { echo "ERR: invalid bypass_smart"; exit 1; }
    echo "$_FULL" | grep -qE '^[01]$' || { echo "ERR: invalid bypass_full"; exit 1; }
    echo "$_MODE" | grep -qE '^[01]$' || { echo "ERR: invalid ctrl_mode"; exit 1; }
    echo "$_PROF" | grep -qE '^[012]$' || { echo "ERR: invalid pid_profile"; exit 1; }
    echo "$_PMODE" | grep -qE '^[0-4]$' || { echo "ERR: invalid proto_mode"; exit 1; }
    echo "$_DBG" | grep -qE '^[01]$' || { echo "ERR: invalid debug_log"; exit 1; }
    echo "$_STEPS" | grep -qE '^[0-9:,]+$' || { echo "ERR: invalid steps format"; exit 1; }
    for _n in "$_HOLD" "$_HYST" "$_SLOPE" "$_SAFE" "$_BTEMP" "$_SOC" "$_AP" "$_COOL" "$_TARGET"; do
        echo "$_n" | grep -qE '^[0-9]+$' || { echo "ERR: non-numeric param"; exit 1; }
    done
    [ "$_SAFE" -ge 350 ] && [ "$_SAFE" -le 500 ] || { echo "ERR: max_safe_temp out of range (350..500)"; exit 1; }
    [ "$_BTEMP" -ge 380 ] && [ "$_BTEMP" -le 520 ] || { echo "ERR: batt_max_temp out of range (380..520)"; exit 1; }
    [ "$_COOL" -ge 0 ] && [ "$_COOL" -le 100 ] || { echo "ERR: cool_hyst out of range (0..100)"; exit 1; }
    [ "$_TARGET" -ge 350 ] && [ "$_TARGET" -le 470 ] || { echo "ERR: target_temp out of range (350..470)"; exit 1; }
    [ "$_SOC" -ge 1 ] && [ "$_SOC" -le 100 ] || { echo "ERR: stop_soc out of range (1..100)"; exit 1; }
    if [ "$_AP" -ne 0 ]; then
        [ "$_AP" -ge 450 ] && [ "$_AP" -le 750 ] || { echo "ERR: ap_max_temp out of range (0 or 450..750)"; exit 1; }
    fi
    mkdir -p /data/adb/horae_policy 2>/dev/null
    cat > "$SVOOC_CONF.tmp" <<EOF
ENABLE=$_EN
CFG_STEPS="$_STEPS"
PROBE_HOLD_S=$_HOLD
HYST_TEMP=$_HYST
MAX_SLOPE=$_SLOPE
MAX_SAFE_TEMP=$_SAFE
BATT_MAX_TEMP=$_BTEMP
COOL_HYST=$_COOL
STOP_SOC=$_SOC
AP_MAX_TEMP=$_AP
BYPASS_LED=$_LED
BYPASS_SMART=$_SMART
BYPASS_FULL=$_FULL
CTRL_MODE=$_MODE
TARGET_TEMP=$_TARGET
PID_PROFILE=$_PROF
PROTO_MODE=$_PMODE
DEBUG_LOG=$_DBG
EOF
    mv -f "$SVOOC_CONF.tmp" "$SVOOC_CONF"
    if [ -d "$SVOOC_PARAM" ] || [ -f "$SVOOC_KO" ]; then
        cmd_svooc_tune_reload
    else
        echo "OK: saved $SVOOC_CONF (svooc_tune.ko not present yet)"
    fi
}
