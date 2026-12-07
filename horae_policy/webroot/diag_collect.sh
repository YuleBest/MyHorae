#!/system/bin/sh
# ============================================================
# MyHorae 真机自动诊断测试与日志提取工具
# 用法: sh /data/adb/modules/horae_policy/webroot/diag_collect.sh [输出路径.log]
# 说明: 纯只读检测，不修改任何系统/用户配置，最终汇总为单个 .log 文件便于定位问题
# ============================================================

SCRIPT_DIR="${0%/*}"
[ "$SCRIPT_DIR" = "$0" ] && SCRIPT_DIR="."
MODDIR="${SCRIPT_DIR%/webroot}"
if [ ! -f "$MODDIR/module.prop" ] && [ -f "/data/adb/modules/horae_policy/module.prop" ]; then
    MODDIR="/data/adb/modules/horae_policy"
    SCRIPT_DIR="$MODDIR/webroot"
fi

STATE_DIR="/data/adb/horae_policy"
TS=$(date '+%Y%m%d_%H%M%S' 2>/dev/null || echo "unknown")

# 确定最终输出 .log 路径
if [ -n "$1" ]; then
    OUT_LOG="$1"
elif [ -d "/storage/emulated/0/Download" ] && [ -w "/storage/emulated/0/Download" ]; then
    OUT_LOG="/storage/emulated/0/Download/horae_diag_${TS}.log"
elif [ -d "$STATE_DIR" ] && [ -w "$STATE_DIR" ]; then
    OUT_LOG="$STATE_DIR/horae_diag_${TS}.log"
elif [ -n "${TMPDIR:-}" ] && [ -d "$TMPDIR" ] && [ -w "$TMPDIR" ]; then
    OUT_LOG="$TMPDIR/horae_diag_${TS}.log"
elif [ -w "." ]; then
    OUT_LOG="./horae_diag_${TS}.log"
else
    OUT_LOG="/tmp/horae_diag_${TS}.log"
fi

PASS_CNT=0
WARN_CNT=0
FAIL_CNT=0
SUMMARY_LINES=""

record_res() {
    _lvl="$1"
    _name="$2"
    _msg="$3"
    case "$_lvl" in
        PASS) PASS_CNT=$((PASS_CNT + 1)) ;;
        WARN) WARN_CNT=$((WARN_CNT + 1)) ;;
        FAIL) FAIL_CNT=$((FAIL_CNT + 1)) ;;
    esac
    SUMMARY_LINES="${SUMMARY_LINES}[${_lvl}] ${_name}: ${_msg}
"
}

sec() {
    printf '\n==================== %s ====================\n' "$1" >> "$BODY_TMP"
}

read_node() {
    [ -r "$1" ] && head -n 1 "$1" 2>/dev/null | tr -d '\r\n' || echo "<N/A>"
}

BODY_TMP="${OUT_LOG}.body.tmp"
: > "$BODY_TMP" || { echo "ERR: cannot write to $OUT_LOG"; exit 1; }

# ------------------------------------------------------------
# 1. 设备与模块基础环境
# ------------------------------------------------------------
sec "1. DEVICE & MODULE ENV"
{
    echo "Timestamp : $(date '+%Y-%m-%d %H:%M:%S %z' 2>/dev/null || echo unknown)"
    echo "UID/ID    : $(id 2>/dev/null || echo unknown)"
    echo "MODDIR    : $MODDIR"
    echo "Model     : $(getprop ro.product.model 2>/dev/null) ($(getprop ro.product.device 2>/dev/null))"
    echo "Android   : $(getprop ro.build.version.release 2>/dev/null) / SDK $(getprop ro.build.version.sdk 2>/dev/null)"
    echo "Build     : $(getprop ro.build.display.id 2>/dev/null)"
    echo "Kernel    : $(uname -a 2>/dev/null)"
    echo "PageSize  : $(getconf PAGESIZE 2>/dev/null || echo unknown)"
    echo "Selinux   : $(getenforce 2>/dev/null || echo unknown)"
    echo "--- module.prop ---"
    [ -f "$MODDIR/module.prop" ] && cat "$MODDIR/module.prop" 2>/dev/null || echo "<missing module.prop>"
} >> "$BODY_TMP"

if [ "$(id -u 2>/dev/null)" = "0" ]; then
    record_res PASS "root_env" "running as root (uid=0)"
else
    record_res WARN "root_env" "not root (uid=$(id -u 2>/dev/null)), dmesg/sysfs/votable may be incomplete"
fi

# ------------------------------------------------------------
# 2. 文件完整性、权限与脚本语法自检
# ------------------------------------------------------------
sec "2. FILES, PERMISSIONS & SYNTAX"
PERM_FAIL=""
for _f in "$MODDIR/tools/horae_crypt" "$MODDIR/tools/chg_inject" "$MODDIR/service.sh" "$MODDIR/uninstall.sh" "$MODDIR/webroot/horae.sh" "$MODDIR/webroot/chg_ctl.sh"; do
    if [ ! -f "$_f" ]; then
        PERM_FAIL="${PERM_FAIL}missing:${_f##*/} "
    elif [ ! -x "$_f" ]; then
        PERM_FAIL="${PERM_FAIL}no+x:${_f##*/} "
    fi
done
if [ -z "$PERM_FAIL" ]; then
    record_res PASS "exec_perms" "core binaries and scripts present & executable"
else
    record_res FAIL "exec_perms" "$PERM_FAIL"
fi

ASSET_FAIL=""
for _a in "$MODDIR/webroot/index.html" "$MODDIR/webroot/assets/styles.css" "$MODDIR/webroot/assets/app.js" "$MODDIR/webroot/features/svooc.sh" "$MODDIR/webroot/features/mtk_other.sh"; do
    [ -s "$_a" ] || ASSET_FAIL="${ASSET_FAIL}${_a#$MODDIR/} "
done
if [ -z "$ASSET_FAIL" ]; then
    record_res PASS "webui_assets" "split assets & feature scripts present"
else
    record_res FAIL "webui_assets" "missing/empty: $ASSET_FAIL"
fi

SYN_FAIL=""
for _s in "$MODDIR/customize.sh" "$MODDIR/service.sh" "$MODDIR/uninstall.sh" "$MODDIR/webroot/"*.sh "$MODDIR/webroot/features/"*.sh; do
    [ -f "$_s" ] || continue
    if ! sh -n "$_s" >> "$BODY_TMP" 2>&1; then
        SYN_FAIL="${SYN_FAIL}${_s#$MODDIR/} "
    fi
done
if [ -z "$SYN_FAIL" ]; then
    record_res PASS "sh_syntax" "all shell scripts passed sh -n"
else
    record_res FAIL "sh_syntax" "syntax error in: $SYN_FAIL"
fi

{
    echo "--- ls -la MODDIR/tools ---"
    ls -la "$MODDIR/tools" 2>/dev/null
    echo "--- ls -la MODDIR/tools/ko ---"
    ls -la "$MODDIR/tools/ko" 2>/dev/null
    echo "--- ls -la MODDIR/webroot & subdirs ---"
    ls -la "$MODDIR/webroot" "$MODDIR/webroot/assets" "$MODDIR/webroot/features" 2>/dev/null
} >> "$BODY_TMP"

# ------------------------------------------------------------
# 3. horae_crypt 加解密引擎自检
# ------------------------------------------------------------
sec "3. HORAE_CRYPT SELFTEST"
if [ -x "$MODDIR/tools/horae_crypt" ]; then
    _hc_out=$("$MODDIR/tools/horae_crypt" selftest 2>&1)
    _hc_rc=$?
    echo "rc=$_hc_rc output=$_hc_out" >> "$BODY_TMP"
    if [ "$_hc_rc" = "0" ]; then
        record_res PASS "horae_crypt" "$_hc_out"
    else
        record_res FAIL "horae_crypt" "rc=$_hc_rc $_hc_out"
    fi
else
    echo "horae_crypt not executable or missing" >> "$BODY_TMP"
    record_res FAIL "horae_crypt" "missing or not executable"
fi

# ------------------------------------------------------------
# 4. chg_ctl.sh 状态接口自检（含耗时与基础 JSON 结构校验）
# ------------------------------------------------------------
sec "4. CHG_CTL STATUS & OTHER_STATUS"
if [ -f "$MODDIR/webroot/chg_ctl.sh" ]; then
    _t0=$(date +%s 2>/dev/null || echo 0)
    _st_out=$(sh "$MODDIR/webroot/chg_ctl.sh" status 2>&1)
    _st_rc=$?
    _t1=$(date +%s 2>/dev/null || echo 0)
    _dt=$((_t1 - _t0))
    echo "--- chg_ctl.sh status (rc=$_st_rc, elapsed=${_dt}s) ---" >> "$BODY_TMP"
    printf '%s\n' "$_st_out" >> "$BODY_TMP"
    case "$_st_out" in
        \{*\})
            [ "$_st_rc" = "0" ] && record_res PASS "chg_ctl_status" "valid JSON object (${_dt}s)" || record_res WARN "chg_ctl_status" "rc=$_st_rc"
            ;;
        *)
            record_res FAIL "chg_ctl_status" "non-JSON output or error (rc=$_st_rc)"
            ;;
    esac

    _ot_out=$(sh "$MODDIR/webroot/chg_ctl.sh" other_status 2>&1)
    _ot_rc=$?
    echo "--- chg_ctl.sh other_status (rc=$_ot_rc) ---" >> "$BODY_TMP"
    printf '%s\n' "$_ot_out" >> "$BODY_TMP"
    case "$_ot_out" in
        \{*\})
            [ "$_ot_rc" = "0" ] && record_res PASS "chg_ctl_other" "valid JSON object" || record_res WARN "chg_ctl_other" "rc=$_ot_rc"
            ;;
        *)
            record_res FAIL "chg_ctl_other" "non-JSON output or error (rc=$_ot_rc)"
            ;;
    esac
else
    record_res FAIL "chg_ctl" "chg_ctl.sh missing"
fi

# ------------------------------------------------------------
# 5. svooc_tune 内核模块、Hook 挂载与函数拦截实测
# ------------------------------------------------------------
sec "5. SVOOC_TUNE KERNEL MODULE & HOOK INTERCEPTION"
SVOOC_PARAM="/sys/module/svooc_tune/parameters"
_USB_ON=$(read_node /sys/class/power_supply/usb/online)
_VOOC_ING=$(read_node /sys/class/oplus_chg/battery/voocchg_ing)
_PPS_ING=$(read_node /sys/class/oplus_chg/battery/ppschg_ing)

{
    echo "--- lsmod | grep svooc ---"
    lsmod 2>/dev/null | grep -i svooc || echo "(not loaded)"
    if [ -d "$SVOOC_PARAM" ]; then
        echo "--- $SVOOC_PARAM ---"
        for _p in "$SVOOC_PARAM"/*; do
            [ -r "$_p" ] || continue
            printf '%s = %s\n' "${_p##*/}" "$(cat "$_p" 2>/dev/null | tr '\n' ' ')"
        done
    else
        echo "$SVOOC_PARAM not present"
    fi
    echo "--- dmesg svooc_tune hook registration ---"
    dmesg 2>/dev/null | grep -i 'svooc_tune:' | tail -n 30 || echo "<none>"
    echo "--- kallsyms (voocphy / fastchg / strategy) ---"
    grep -iE 'voocphy.*set_fastchg|fastchg_curr|cgcl_strategy|puc[0-9]?_strategy|oplus_chglib_get_shell_temp' /proc/kallsyms 2>/dev/null | head -n 40 || echo "<none>"
    if [ -r /sys/kernel/debug/kprobes/list ]; then
        echo "--- debugfs kprobes/list (oplus/cgcl/puc/vote/thermal) ---"
        grep -iE 'oplus|cgcl|puc|vote|vooc|chg|thermal_zone_get_temp' /sys/kernel/debug/kprobes/list 2>/dev/null | head -n 30 || echo "<none>"
    fi
} >> "$BODY_TMP"

if [ -d "$SVOOC_PARAM" ]; then
    _en=$(read_node "$SVOOC_PARAM/enable")
    case "$_en" in Y|y|1) _en=1 ;; *) _en=0 ;; esac

    _kp=0; _rdy=0; _min=0; _max=0; _smax=0; _idx=-1; _ltemp=0; _lout=0; _calls1=0; _ovr1=0
    if [ -r "$SVOOC_PARAM/status" ]; then
        read -r _kp _rdy _min _max _smax _idx _ltemp _lout _calls1 _ovr1 < "$SVOOC_PARAM/status" 2>/dev/null
    fi

    # 解析 dmesg 中最近一次 svooc_tune ready/get_data 行，确认具体挂钩函数
    _ready_line=$(dmesg 2>/dev/null | grep 'svooc_tune: ready (' | tail -n 1 | sed 's/.*svooc_tune: //')
    _getdata_lines=$(dmesg 2>/dev/null | grep 'svooc_tune: .*get_data=' | tail -n 4 | sed 's/.*svooc_tune: //' | tr '\n' '; ')

    if [ "$_kp" = "1" ]; then
        record_res PASS "svooc_hook_reg" "kp_ok=1 enable=$_en ${_ready_line:-probes registered} ${_getdata_lines:+| $_getdata_lines}"
    else
        record_res FAIL "svooc_hook_reg" "kp_ok=$_kp (no compatible charging probes registered!)"
    fi

    # 采样 2 次（间隔 1.5s）验证函数是否正在实时触发并拦截
    _calls2="$_calls1"; _ovr2="$_ovr1"
    if [ "$_kp" = "1" ] && [ "$_en" = "1" ] && { [ "$_USB_ON" = "1" ] || [ "$_VOOC_ING" = "1" ] || [ "$_PPS_ING" = "1" ] || [ "$_calls1" -gt 0 ] 2>/dev/null; }; then
        sleep 1.5
        if [ -r "$SVOOC_PARAM/status" ]; then
            read -r _kp _rdy _min _max _smax _idx _ltemp _lout _calls2 _ovr2 < "$SVOOC_PARAM/status" 2>/dev/null
        fi
    fi
    _dc=$((${_calls2:-0} - ${_calls1:-0}))
    _do=$((${_ovr2:-0} - ${_ovr1:-0}))
    {
        echo "--- svooc_tune live interception probe (1.5s window) ---"
        echo "usb_online=$_USB_ON voocchg_ing=$_VOOC_ING ppschg_ing=$_PPS_ING"
        echo "kp_ok=$_kp bounds_ready=$_rdy lvl=[$_min..$_max] smax=$_smax idx=$_idx temp=$_ltemp out=$_lout"
        echo "calls: $_calls1 -> $_calls2 (delta=+$_dc), overrides: $_ovr1 -> $_ovr2 (delta=+$_do)"
    } >> "$BODY_TMP"

    if [ "$_kp" != "1" ]; then
        record_res FAIL "svooc_intercept" "cannot intercept (kp_ok=$_kp)"
    elif [ "${_calls2:-0}" -gt 0 ] 2>/dev/null && [ "${_ovr2:-0}" -gt 0 ] 2>/dev/null; then
        record_res PASS "svooc_intercept" "active! ready=$_rdy calls=$_calls2(+$_dc) overrides=$_ovr2(+$_do) temp=$_ltemp out=$_lout"
    elif [ "${_calls2:-0}" -gt 0 ] 2>/dev/null && [ "$_en" = "0" ]; then
        record_res PASS "svooc_intercept" "hook hit (calls=$_calls2) while enable=0 (bypassed as expected)"
    elif [ "${_calls2:-0}" -gt 0 ] 2>/dev/null; then
        record_res WARN "svooc_intercept" "hook hit (calls=$_calls2, +$_dc) but overrides=0 (ready=$_rdy temp=$_ltemp)"
    elif [ "$_VOOC_ING" = "1" ] || [ "$_PPS_ING" = "1" ]; then
        record_res FAIL "svooc_intercept" "fastchg active (vooc=$_VOOC_ING pps=$_PPS_ING) but calls=0 — target function NOT intercepted!"
    else
        record_res PASS "svooc_intercept" "standby (unplugged/idle, kp_ok=1 ready for fastchg)"
    fi
else
    record_res WARN "svooc_hook_reg" "svooc_tune module not loaded in kernel"
    record_res WARN "svooc_intercept" "skipped (module not loaded)"
fi

# ------------------------------------------------------------
# 6. 充电/温控/Votable 硬件节点快照
# ------------------------------------------------------------
sec "6. CHARGING, THERMAL & VOTABLE SNAPSHOT"
{
    echo "--- /sys/class/power_supply/battery ---"
    printf 'proc/shell-temp = %s\n' "$(read_node "/proc/shell-temp")"
    for _n in status capacity voltage_now current_now temp charge_type; do
        printf 'battery/%s = %s\n' "$_n" "$(read_node "/sys/class/power_supply/battery/$_n")"
    done
    echo "--- /sys/class/oplus_chg/common ---"
    for _n in cool_down cpa_power adapter_power ui_power voocchg_ing fastchg_status batt_fcc; do
        [ -e "/sys/class/oplus_chg/common/$_n" ] && printf 'common/%s = %s\n' "$_n" "$(read_node "/sys/class/oplus_chg/common/$_n")"
    done
    echo "--- /proc/oplus-votable ---"
    for _v in COOL_DOWN VOOC_CURR PPS_CURR UFCS_CURR WIRED_FCC FCC VOOC_DISABLE VOOC_NOT_ALLOW; do
        if [ -d "/proc/oplus-votable/$_v" ]; then
            echo "[$_v]"
            [ -r "/proc/oplus-votable/$_v/status" ] && cat "/proc/oplus-votable/$_v/status" 2>/dev/null | head -n 20
        fi
    done
    echo "--- horae / charger / thermal processes ---"
    ps -A 2>/dev/null | grep -iE 'horae|oplus_chg|charger|thermal_core' | grep -v grep || true
} >> "$BODY_TMP"

# ------------------------------------------------------------
# 7. 持久化配置、资源所有权与 /data/oplus_lib 审计
# ------------------------------------------------------------
sec "7. PERSISTENCE, OWNERSHIP & OPLUS_LIB"
{
    echo "--- $STATE_DIR ---"
    ls -la "$STATE_DIR" 2>/dev/null || echo "<missing>"
    echo "--- $STATE_DIR/curves ---"
    ls -la "$STATE_DIR/curves" 2>/dev/null || echo "<missing>"
    echo "--- ko_manifest.conf ---"
    [ -f "$STATE_DIR/ko_manifest.conf" ] && cat "$STATE_DIR/ko_manifest.conf" 2>/dev/null || echo "<missing>"
    echo "--- ko_bad.list ---"
    [ -f "$STATE_DIR/ko_bad.list" ] && cat "$STATE_DIR/ko_bad.list" 2>/dev/null || echo "<none>"
    echo "--- svooc_tune.conf ---"
    [ -f "$STATE_DIR/svooc_tune.conf" ] && cat "$STATE_DIR/svooc_tune.conf" 2>/dev/null || echo "<missing>"
    echo "--- ownership.list ---"
    [ -f "$STATE_DIR/ownership.list" ] && cat "$STATE_DIR/ownership.list" 2>/dev/null || echo "<missing>"
    echo "--- /data/oplus_lib ---"
    ls -laZ /data/oplus_lib 2>/dev/null || ls -la /data/oplus_lib 2>/dev/null || echo "<missing>"
} >> "$BODY_TMP"

# ------------------------------------------------------------
# 8. 内核 dmesg、pstore 崩溃残留与模块历史日志（有界提取）
# ------------------------------------------------------------
sec "8. KERNEL DMESG, PSTORE & MODULE LOGS"
{
    echo "--- dmesg (svooc/oplus_chg/horae/thermal, tail 200) ---"
    dmesg 2>/dev/null | grep -iE 'svooc_tune|oplus_chg|vooc|cgcl|puc|horae|thermal_core' | tail -n 200 || echo "<dmesg unavailable>"
    for _ps in /sys/fs/pstore/console-ramoops*; do
        [ -r "$_ps" ] || continue
        echo "--- pstore ($_ps, filtered tail 120) ---"
        grep -iE 'svooc_tune|oplus_chg|BUG:|Unable to handle|Oops:|Panic|Call Trace|pc :|lr :' "$_ps" 2>/dev/null | tail -n 120 || echo "<no match>"
    done
    for _lf in "$STATE_DIR"/*.log; do
        [ -f "$_lf" ] || continue
        echo "--- tail -n 80 $_lf ---"
        tail -n 80 "$_lf" 2>/dev/null
    done
} >> "$BODY_TMP"

# ------------------------------------------------------------
# 组装最终单个 .log 文件（顶部摘要 + 详细诊断正文）
# ------------------------------------------------------------
{
    echo "============================================================"
    echo "  MyHorae Automated Diagnostic & Log Report"
    echo "  Generated: $(date '+%Y-%m-%d %H:%M:%S %z' 2>/dev/null || echo unknown)"
    echo "  Result   : PASS=$PASS_CNT  WARN=$WARN_CNT  FAIL=$FAIL_CNT"
    echo "============================================================"
    printf '%s' "$SUMMARY_LINES"
    cat "$BODY_TMP"
} > "$OUT_LOG"
rm -f "$BODY_TMP" 2>/dev/null

# 终端回显简洁摘要与日志路径
echo "========================================"
echo "  MyHorae 自动诊断完成"
echo "  PASS=$PASS_CNT  WARN=$WARN_CNT  FAIL=$FAIL_CNT"
echo "========================================"
printf '%s' "$SUMMARY_LINES"
echo "----------------------------------------"
echo "日志文件已生成: $OUT_LOG"

[ "$FAIL_CNT" -eq 0 ] || exit 1
