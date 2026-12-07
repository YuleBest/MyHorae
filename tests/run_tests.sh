#!/bin/sh
# ============================================================
# MyHorae 离线自动化回归测试套件（无 root / 无真机依赖，可接入 CI）
# 用法: sh tests/run_tests.sh [--log <output.log>]
# ============================================================

set -u

REPO_ROOT=$(CDPATH= cd -- "${0%/*}/.." && pwd)
MOD_DIR="$REPO_ROOT/horae_policy"
TS=$(date '+%Y%m%d_%H%M%S' 2>/dev/null || echo "0")
OUT_LOG=""

if [ "${1:-}" = "--log" ] && [ -n "${2:-}" ]; then
    OUT_LOG="$2"
fi

PASS=0
FAIL=0
LOG_BUF=""

log_line() {
    printf '%s\n' "$1"
    LOG_BUF="${LOG_BUF}$1
"
}

pass() {
    PASS=$((PASS + 1))
    log_line "[PASS] $1"
}

fail() {
    FAIL=$((FAIL + 1))
    log_line "[FAIL] $1"
}

TMP_DIR=$(mktemp -d 2>/dev/null || echo "/tmp/myhorae_test_$$")
mkdir -p "$TMP_DIR"
trap 'rm -rf "$TMP_DIR"' EXIT

log_line "=== MyHorae Offline Automated Test Suite ($TS) ==="
log_line "REPO_ROOT: $REPO_ROOT"

# ------------------------------------------------------------
# T1: Shell 语法检查 (sh -n)
# ------------------------------------------------------------
T1_ERR=0
for s in "$MOD_DIR/customize.sh" "$MOD_DIR/service.sh" "$MOD_DIR/uninstall.sh" \
         "$MOD_DIR/webroot/"*.sh "$MOD_DIR/webroot/features/"*.sh; do
    [ -f "$s" ] || continue
    if ! sh -n "$s" 2>"$TMP_DIR/syn.err"; then
        fail "T1 sh -n failed: ${s#$REPO_ROOT/} ($(cat "$TMP_DIR/syn.err"))"
        T1_ERR=1
    fi
done
[ "$T1_ERR" -eq 0 ] && pass "T1 all module shell scripts passed sh -n"

# ------------------------------------------------------------
# T2: 安全红线 — 严禁 source / eval SVOOC_CONF
# ------------------------------------------------------------
if grep -nE '^[[:space:]]*(\.|source)[[:space:]].*SVOOC_CONF' \
    "$MOD_DIR/webroot/chg_ctl.sh" "$MOD_DIR/webroot/features/"*.sh >/dev/null 2>&1; then
    fail "T2 forbidden SVOOC_CONF shell sourcing detected"
else
    pass "T2 no shell sourcing of SVOOC_CONF"
fi

# ------------------------------------------------------------
# T3: load_svooc_conf() 单元测试（正常值、引号、CRLF、防注入、越界与未知键）
# ------------------------------------------------------------
PWN_MARKER="$TMP_DIR/pwned"
CONF_TEST="$TMP_DIR/svooc_tune.conf"
printf 'ENABLE=1\r\nCFG_STEPS="405:22,415:18"\r\nPROBE_HOLD_S=15\nMAX_SAFE_TEMP=450\nCOOL_HYST=35\nBYPASS_LED=1\nSTOP_SOC=85\n# comment\nEVIL=$(touch %s)\nENABLE=1; touch %s\nMAX_SLOPE=not_a_number\nUNKNOWN_KEY=999\n' \
    "$PWN_MARKER" "$PWN_MARKER" > "$CONF_TEST"

T3_OUT=$(
    SVOOC_CONF="$CONF_TEST"
    ENABLE=0
    CFG_STEPS="default"
    PROBE_HOLD_S=12
    MAX_SLOPE=15
    MAX_SAFE_TEMP=445
    COOL_HYST=30
    BYPASS_LED=0
    STOP_SOC=80
    . "$MOD_DIR/webroot/features/svooc.sh"
    load_svooc_conf
    printf 'EN=%s|STEPS=%s|HOLD=%s|SLOPE=%s|SAFE=%s|COOL=%s|LED=%s|SOC=%s' \
        "$ENABLE" "$CFG_STEPS" "$PROBE_HOLD_S" "$MAX_SLOPE" "$MAX_SAFE_TEMP" "$COOL_HYST" "$BYPASS_LED" "$STOP_SOC"
)

if [ -e "$PWN_MARKER" ]; then
    fail "T3 load_svooc_conf command injection executed!"
elif [ "$T3_OUT" = "EN=1|STEPS=405:22,415:18|HOLD=15|SLOPE=15|SAFE=450|COOL=35|LED=1|SOC=85" ]; then
    pass "T3 load_svooc_conf allowlist parser (CRLF, quotes, injection-safe, rejects malformed)"
else
    fail "T3 load_svooc_conf unexpected output: $T3_OUT"
fi

# ------------------------------------------------------------
# T4: 真实 uninstall.sh 资源所有权卸载测试（保护已有文件 + 清理自有文件与模块覆盖层）
# ------------------------------------------------------------
SIM_OPLUS="$TMP_DIR/oplus_lib"
SIM_WORK="$TMP_DIR/work"
SIM_MTK="$TMP_DIR/mtk_custom"
SIM_ODM="$TMP_DIR/odm_fastchg"
SIM_OWN="$SIM_WORK/ownership.list"
mkdir -p "$SIM_OPLUS" "$SIM_WORK" "$SIM_MTK" "$SIM_ODM"
echo "preexisting_user_curve" > "$SIM_OPLUS/charging_thermal_config_default.txt"
echo "module_horae_overlay" > "$SIM_OPLUS/horae.conf"
echo "mtk_conf" > "$SIM_MTK/thermal.conf"
echo "odm_default" > "$SIM_ODM/charging_thermal_config_default.txt"
echo "odm_hyper" > "$SIM_ODM/charging_hyper_mode_config.txt"

# 模拟两次安装（含重复安装去重），只登记模块新建的 charging_*.txt
for _run in 1 2; do
    touch "$SIM_OWN"
    for _n in charging_thermal_config_default.txt charging_hyper_mode_config.txt; do
        if [ ! -f "$SIM_OPLUS/$_n" ] && [ -f "$SIM_ODM/$_n" ]; then
            cp -f "$SIM_ODM/$_n" "$SIM_OPLUS/$_n"
            grep -qxF "$SIM_OPLUS/$_n" "$SIM_OWN" 2>/dev/null || echo "$SIM_OPLUS/$_n" >> "$SIM_OWN"
        fi
    done
done

OWN_LINES=$(wc -l < "$SIM_OWN" | tr -d ' ')
# 执行真实的 horae_policy/uninstall.sh（DRY_SKIP_SYS=1 跳过真机系统服务）
OPLUS_LIB_DIR="$SIM_OPLUS" WORK="$SIM_WORK" MTK_CUSTOM_DIR="$SIM_MTK" DRY_SKIP_SYS=1 \
    sh "$MOD_DIR/uninstall.sh"

if [ "$OWN_LINES" = "1" ] && \
   [ -f "$SIM_OPLUS/charging_thermal_config_default.txt" ] && \
   [ "$(cat "$SIM_OPLUS/charging_thermal_config_default.txt")" = "preexisting_user_curve" ] && \
   [ ! -f "$SIM_OPLUS/charging_hyper_mode_config.txt" ] && \
   [ ! -f "$SIM_OPLUS/horae.conf" ] && \
   [ ! -d "$SIM_MTK" ] && \
   [ ! -d "$SIM_WORK" ]; then
    pass "T4 real uninstall.sh preserves pre-existing curve, deduplicates reinstall, cleans owned/overlay files"
else
    fail "T4 real uninstall.sh ownership test failed (lines=$OWN_LINES)"
fi

# ------------------------------------------------------------
# T5: WebUI 拆分资源引用与防源码泄漏检查
# ------------------------------------------------------------
T5_ERR=0
for req in "$MOD_DIR/webroot/index.html" "$MOD_DIR/webroot/assets/styles.css" "$MOD_DIR/webroot/assets/app.js" \
           "$MOD_DIR/webroot/diag_collect.sh" "$MOD_DIR/webroot/features/charge_curve.sh" \
           "$MOD_DIR/webroot/features/svooc.sh" "$MOD_DIR/webroot/features/mtk_other.sh" \
           "$MOD_DIR/webroot/features/status.sh"; do
    if [ ! -s "$req" ]; then
        fail "T5 missing or empty required file: ${req#$REPO_ROOT/}"
        T5_ERR=1
    fi
done
if ! grep -q './assets/styles.css' "$MOD_DIR/webroot/index.html" || \
   ! grep -q './assets/app.js' "$MOD_DIR/webroot/index.html"; then
    fail "T5 index.html missing split asset references"
    T5_ERR=1
fi
if [ "$T5_ERR" -eq 0 ]; then
    pass "T5 WebUI split assets & all 4 feature modules integrity verified"
fi

# ------------------------------------------------------------
# T6: chg_ctl.sh 加载子模块与 CLI 入口冒烟测试
# ------------------------------------------------------------
_usage=$(sh "$MOD_DIR/webroot/chg_ctl.sh" __invalid_cmd__ 2>&1 || true)
case "$_usage" in
    *"other_cpulimit_off"*"svooc_tune_apply"*"diag"*)
        pass "T6 chg_ctl.sh sources all feature modules and dispatches cleanly"
        ;;
    *)
        fail "T6 chg_ctl.sh dispatch smoke test failed: $_usage"
        ;;
esac

# ------------------------------------------------------------
# T7: sanitize_name() 路径穿越与非法后缀拦截单测
# ------------------------------------------------------------
T7_RES=$(
    . "$MOD_DIR/webroot/features/charge_curve.sh"
    _ok=1
    sanitize_name "charging_thermal_config_default.txt" || _ok=0
    sanitize_name "charging_hyper_mode_config.txt" || _ok=0
    sanitize_name "../etc/passwd" && _ok=0
    sanitize_name "foo/bar.txt" && _ok=0
    sanitize_name "evil.sh" && _ok=0
    sanitize_name "" && _ok=0
    echo "$_ok"
)
if [ "$T7_RES" = "1" ]; then
    pass "T7 sanitize_name blocks path traversal and non-allowlisted extensions"
else
    fail "T7 sanitize_name validation failed"
fi

# ------------------------------------------------------------
# T8: svooc_insmod_auto() 防卡米熔断器与已知可用缓存测试
# ------------------------------------------------------------
SIM_KO_MOD="$TMP_DIR/sim_mod"
SIM_KO_STATE="$TMP_DIR/sim_state"
SIM_TRIED="$TMP_DIR/tried.log"
mkdir -p "$SIM_KO_MOD/tools/ko/6.12" "$SIM_KO_MOD/tools/ko/6.12-kmi1" "$SIM_KO_STATE"
echo "bad" > "$SIM_KO_MOD/tools/ko/6.12/svooc_tune.ko"
echo "good" > "$SIM_KO_MOD/tools/ko/6.12-kmi1/svooc_tune.ko"
# 模拟上次开机尝试 6.12/svooc_tune.ko 时崩溃重启残留 ko_trying
printf '6.12.0-test|%s\n' "$SIM_KO_MOD/tools/ko/6.12/svooc_tune.ko" > "$SIM_KO_STATE/ko_trying"

T8_RC=0
(
    mock_insmod() {
        echo "$1" >> "$SIM_TRIED"
        case "$1" in
            */6.12-kmi1/svooc_tune.ko) return 0 ;;
            *) return 1 ;;
        esac
    }
    MODDIR="$SIM_KO_MOD"
    SVOOC_KO="$SIM_KO_MOD/tools/ko/6.12/svooc_tune.ko"
    SVOOC_STATE_DIR="$SIM_KO_STATE"
    SVOOC_INSMOD_BIN="mock_insmod"
    _KVER="6.12"
    _KTAG="6.12"
    _PSZ="4096"
    _KFULL_OVERRIDE="6.12.0-test"
    . "$MOD_DIR/webroot/features/svooc.sh"
    svooc_insmod_auto
) || T8_RC=$?

if [ "$T8_RC" -eq 0 ] && \
   [ ! -f "$SIM_KO_STATE/ko_trying" ] && \
   grep -qxF "6.12.0-test|$SIM_KO_MOD/tools/ko/6.12/svooc_tune.ko" "$SIM_KO_STATE/ko_bad.list" && \
   ! grep -q "/6.12/svooc_tune.ko" "$SIM_TRIED" && \
   grep -qxF "6.12.0-test|$SIM_KO_MOD/tools/ko/6.12-kmi1/svooc_tune.ko" "$SIM_KO_STATE/ko_good"; then
    pass "T8 svooc_insmod_auto blacklists crashed .ko via ko_trying and caches working .ko"
else
    fail "T8 svooc_insmod_auto circuit breaker test failed (rc=$T8_RC)"
fi

# ------------------------------------------------------------
# T9: svooc_extract_curve_proto() 分协议普通充电曲线提取单测
# ------------------------------------------------------------
SIM_CURVE="$TMP_DIR/charging_thermal_config_default.txt"
printf 'SCREENOFF_START\r\nSVOOC_THERMAL_CONTROL_START\r\n344,6100,02\r\n388,2500,04\r\n388,2400,04\r\n415,1500,03\r\nSVOOC_THERMAL_CONTROL_END\r\nPPS_THERMAL_CONTROL_START\r\n360,4000,04\r\n405,2000,05\r\nPPS_THERMAL_CONTROL_END\r\n' > "$SIM_CURVE"

T9_RES=$(
    . "$MOD_DIR/webroot/features/svooc.sh"
    _sv=$(svooc_extract_curve_proto "$SIM_CURVE" "SVOOC")
    _pps=$(svooc_extract_curve_proto "$SIM_CURVE" "PPS")
    echo "${_sv}|${_pps}"
)
if [ "$T9_RES" = "344:6100:2,388:2500:4,415:1500:3|360:4000:4,405:2000:5" ]; then
    pass "T9 svooc_extract_curve_proto parses SVOOC/PPS curves cleanly (CRLF & dedup safe)"
else
    fail "T9 svooc_extract_curve_proto mismatch: got '$T9_RES'"
fi

# ------------------------------------------------------------
# T10: resolve_vot_active_src() 协议与 Votable 源选择测试（含 UFCS/DCP 误判回归）
# ------------------------------------------------------------
SIM_VOT="$TMP_DIR/sim_vot"
mkdir -p "$SIM_VOT/UFCS_CURR" "$SIM_VOT/PPS_CURR" "$SIM_VOT/VOOC_CURR" "$SIM_VOT/WIRED_FCC"
for _vn in UFCS_CURR PPS_CURR VOOC_CURR WIRED_FCC; do
    : > "$SIM_VOT/$_vn/status"
done

T10_RES=$(
    . "$MOD_DIR/webroot/features/status.sh"
    _a=$(resolve_vot_active_src "DCP" "3" "0" "6" "" "$SIM_VOT")
    _b=$(resolve_vot_active_src "DCP" "4" "0" "6" "" "$SIM_VOT")
    _c=$(resolve_vot_active_src "DCP" "0" "0" "6" "" "$SIM_VOT")
    _d=$(resolve_vot_active_src "DCP" "2" "0" "5" "" "$SIM_VOT")
    _e=$(resolve_vot_active_src "DCP" "0" "1" "2" "" "$SIM_VOT")
    _f=$(resolve_vot_active_src "DCP" "0" "0" "0" "" "$SIM_VOT")
    echo "${_a}|${_b}|${_c}|${_d}|${_e}|${_f}"
)
if [ "$T10_RES" = "UFCS_CURR|UFCS_CURR|UFCS_CURR|PPS_CURR|VOOC_CURR|WIRED_FCC" ]; then
    pass "T10 resolve_vot_active_src selects UFCS_CURR/PPS_CURR/VOOC_CURR accurately even when usb_sub is DCP"
else
    fail "T10 resolve_vot_active_src mismatch: got '$T10_RES'"
fi

# ------------------------------------------------------------
# T11: PROTO_MODE 白名单解析与越界拦截测试
# ------------------------------------------------------------
CONF_PMODE="$TMP_DIR/proto_mode.conf"
printf 'PROTO_MODE=2\n' > "$CONF_PMODE"
T11_OK=$(
    SVOOC_CONF="$CONF_PMODE"
    PROTO_MODE=0
    . "$MOD_DIR/webroot/features/svooc.sh"
    load_svooc_conf
    echo "$PROTO_MODE"
)
printf 'PROTO_MODE=9\n' > "$CONF_PMODE"
T11_BAD=$(
    SVOOC_CONF="$CONF_PMODE"
    PROTO_MODE=1
    . "$MOD_DIR/webroot/features/svooc.sh"
    load_svooc_conf
    echo "$PROTO_MODE"
)
if [ "$T11_OK" = "2" ] && [ "$T11_BAD" = "1" ]; then
    pass "T11 load_svooc_conf accepts valid PROTO_MODE (0..4) and rejects out-of-range values"
else
    fail "T11 PROTO_MODE allowlist test failed: ok='$T11_OK' bad='$T11_BAD'"
fi

# ------------------------------------------------------------
# T12: PPS/UFCS 独立曲线提取与 CLI 边界对齐测试
# ------------------------------------------------------------
SIM_CURVE2="$TMP_DIR/charging_thermal_config_dual.txt"
printf 'SCREENOFF_START\r\nPPS_THERMAL_CONTROL_START\r\n360,4000,04\r\n405,2000,05\r\nPPS_THERMAL_CONTROL_END\r\nUFCS_THERMAL_CONTROL_START\r\n370,5500,03\r\n410,3000,04\r\nUFCS_THERMAL_CONTROL_END\r\n' > "$SIM_CURVE2"
T12_RES=$(
    . "$MOD_DIR/webroot/features/svooc.sh"
    _pps=$(svooc_extract_curve_proto "$SIM_CURVE2" "PPS")
    _ufcs=$(svooc_extract_curve_proto "$SIM_CURVE2" "UFCS")
    echo "${_pps}|${_ufcs}"
)
T12_CLI_OK=1
(
    SVOOC_CONF="$TMP_DIR/t12.conf"
    . "$MOD_DIR/webroot/features/svooc.sh"
    cmd_svooc_tune_apply svooc_tune_apply 1 "405:22,415:18" 12 4 15 470 350 80 680 0 1 1 15 1 425 1 0 >/dev/null 2>&1
) && T12_CLI_OK=0
(
    SVOOC_CONF="$TMP_DIR/t12.conf"
    . "$MOD_DIR/webroot/features/svooc.sh"
    cmd_svooc_tune_apply svooc_tune_apply 1 "405:22,415:18" 12 4 15 470 470 80 850 0 1 1 15 1 425 1 0 >/dev/null 2>&1
) && T12_CLI_OK=0
if [ "$T12_RES" = "360:4000:4,405:2000:5|370:5500:3,410:3000:4" ] && [ "$T12_CLI_OK" -eq 1 ]; then
    pass "T12 PPS/UFCS curves extract independently and CLI enforces 380..520 batt_max / 450..750 ap_max"
else
    fail "T12 PPS/UFCS separation or CLI bounds test failed: res='$T12_RES' cli_ok=$T12_CLI_OK"
fi

log_line "========================================"
log_line "Summary: PASS=$PASS  FAIL=$FAIL"

if [ -n "$OUT_LOG" ]; then
    printf '%s' "$LOG_BUF" > "$OUT_LOG"
    echo "Test log written to: $OUT_LOG"
fi

[ "$FAIL" -eq 0 ]
