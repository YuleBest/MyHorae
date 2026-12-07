#!/system/bin/sh
# ============================================================
# Horae温控策略自定义 - KernelSU / Magisk / APatch 安装脚本
# 作者: 汲水拾遗
# ============================================================

SKIPUNZIP=0

_MOD_VER=$(sed -n 's/^version=//p' "$MODPATH/module.prop" 2>/dev/null | tr -d '\r')
ui_print "========================================"
ui_print "  Horae温控策略自定义 (${_MOD_VER:-v3.0})"
ui_print "  作者: 汲水拾遗"
ui_print "========================================"

# 1. 创建持久化工作目录与防重启同步日志（每关键步骤落盘 sync，意外重启后仍可排查）
STATE_DIR="/data/adb/horae_policy"
INST_LOG="$STATE_DIR/install.log"
DL_LOG="/storage/emulated/0/Download/horae_install_last.log"
mkdir -p "$STATE_DIR" 2>/dev/null
chmod 755 "$STATE_DIR" 2>/dev/null

ilog() {
    _msg="[$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo '0')] $*"
    printf '%s\n' "$_msg" >> "$INST_LOG" 2>/dev/null
    if [ -d /storage/emulated/0/Download ]; then
        printf '%s\n' "$_msg" >> "$DL_LOG" 2>/dev/null
    fi
}

: > "$DL_LOG" 2>/dev/null || true
ilog "========== INSTALL START (${_MOD_VER:-v3.5}) =========="
ilog "uname=$(uname -a 2>/dev/null)"
ilog "model=$(getprop ro.product.model 2>/dev/null) platform=$(getprop ro.board.platform 2>/dev/null) android=$(getprop ro.build.version.release 2>/dev/null) pagesize=$(getconf PAGESIZE 2>/dev/null || echo unknown)"
sync 2>/dev/null || true

# 2. 设置可执行权限
for _bin in horae_crypt chg_inject ko_probe; do
    if [ -f "$MODPATH/tools/$_bin" ]; then
        chmod 755 "$MODPATH/tools/$_bin"
        chown root:root "$MODPATH/tools/$_bin" 2>/dev/null
    fi
done

if [ -f "$MODPATH/tools/libchg_hook.so" ]; then
    chmod 644 "$MODPATH/tools/libchg_hook.so"
    chown root:root "$MODPATH/tools/libchg_hook.so" 2>/dev/null
fi

chmod 755 "$MODPATH/webroot/"*.sh 2>/dev/null
[ -d "$MODPATH/webroot/features" ] && chmod 755 "$MODPATH/webroot/features/"*.sh 2>/dev/null
[ -f "$MODPATH/service.sh" ] && chmod 755 "$MODPATH/service.sh"
[ -f "$MODPATH/uninstall.sh" ] && chmod 755 "$MODPATH/uninstall.sh"

# 3. 运行 FIPS-197 AES-128-CBC 加解密引擎自检
if [ -x "$MODPATH/tools/horae_crypt" ]; then
    RESULT=$("$MODPATH/tools/horae_crypt" selftest 2>&1)
    ui_print "- 加解密引擎自检: $RESULT"
    ilog "horae_crypt selftest: $RESULT"
    sync 2>/dev/null || true
fi

# 4. 迁移旧版 /data/oplus_lib 充电曲线至 /data/adb/horae_policy/curves/ 并安全关闭旧版 ptrace 注入机制
CURVE_DIR="$STATE_DIR/curves"
OWN_LIST="$STATE_DIR/ownership.list"
mkdir -p "$CURVE_DIR" "$STATE_DIR" 2>/dev/null
for _chg_name in charging_hyper_mode_config.txt charging_thermal_config_default.txt; do
    if [ -f "/data/oplus_lib/$_chg_name" ]; then
        if [ ! -f "$CURVE_DIR/$_chg_name" ]; then
            ui_print "- 迁移旧版 $_chg_name 至 /data/adb/horae_policy/curves/..."
            cp -f "/data/oplus_lib/$_chg_name" "$CURVE_DIR/$_chg_name"
            chmod 0644 "$CURVE_DIR/$_chg_name"
            ilog "migrated legacy curve: $_chg_name"
        fi
        if [ -f "$OWN_LIST" ] && grep -qxF "/data/oplus_lib/$_chg_name" "$OWN_LIST" 2>/dev/null; then
            rm -f "/data/oplus_lib/$_chg_name" 2>/dev/null
            ilog "removed owned legacy file: /data/oplus_lib/$_chg_name"
        fi
    fi
done
if [ ! -f "$CURVE_DIR/charging_hyper_mode_config.txt" ]; then
    _chg_src=""
    for _cname in charging_hyper_mode_config.txt charging_thermal_config_default.txt; do
        if [ -f "/odm/firmware/fastchg/$_cname" ]; then
            _chg_src="/odm/firmware/fastchg/$_cname"
            break
        fi
        for f in /odm/firmware/fastchg/*/"$_cname"; do
            if [ -f "$f" ]; then
                _chg_src="$f"
                break 2
            fi
        done
    done
    if [ -n "$_chg_src" ]; then
        ui_print "- 初始化官方极速充电曲线至 /data/adb/horae_policy/curves/..."
        cp -f "$_chg_src" "$CURVE_DIR/charging_hyper_mode_config.txt"
        chmod 0644 "$CURVE_DIR/charging_hyper_mode_config.txt"
        ilog "initialized curve from: $_chg_src"
    fi
fi
touch "$STATE_DIR/chg_disabled" 2>/dev/null
_OLD_CHG_PID=$(pgrep -f "vendor\.oplus\.hardware\.charger.*service" 2>/dev/null | head -n 1)
if [ -n "$_OLD_CHG_PID" ] && grep -q "chg_hook" "/proc/$_OLD_CHG_PID/maps" 2>/dev/null; then
    ui_print "- 安全关闭旧版充电 HAL 注入，重启原厂充电服务..."
    kill "$_OLD_CHG_PID" 2>/dev/null
    ilog "restarted legacy injected charger pid=$_OLD_CHG_PID"
fi

# 5. 纯用户态只读预检本机 oplus_chg_v2.ko 偏移清单（零 insmod，全部匹配才放行 svooc_tune.ko）
MANIFEST="$STATE_DIR/ko_manifest.conf"
_CHG_KO=""
for _kdir in /vendor_dlkm/lib/modules /vendor/lib/modules /odm/lib/modules /system_dlkm/lib/modules; do
    [ -d "$_kdir" ] || continue
    _found=$(find "$_kdir" -maxdepth 4 -name "oplus_chg_v2.ko" 2>/dev/null | head -n 1)
    if [ -n "$_found" ] && [ -r "$_found" ]; then
        _CHG_KO="$_found"
        break
    fi
done

if [ -x "$MODPATH/tools/ko_probe" ] && [ -n "$_CHG_KO" ]; then
    ui_print "- 只读预检本机充电驱动: $_CHG_KO"
    _PROBE_OUT=$("$MODPATH/tools/ko_probe" "$_CHG_KO" 2>&1)
    _PROBE_RC=$?
    _KO_SHA=$(sha256sum "$_CHG_KO" 2>/dev/null | awk '{print $1}')
    {
        printf '%s\n' "$_PROBE_OUT"
        printf 'KO_SHA256=%s\n' "${_KO_SHA:-unknown}"
        if [ "$_PROBE_RC" -eq 0 ]; then
            printf 'KO_BLOCKED=0\n'
        else
            printf 'KO_BLOCKED=1\n'
        fi
    } > "$MANIFEST" 2>/dev/null
    chmod 0644 "$MANIFEST" 2>/dev/null
    ilog "ko_probe rc=$_PROBE_RC sha=${_KO_SHA:-unknown}"
    printf '%s\n' "$_PROBE_OUT" | while IFS= read -r _pl; do
        [ -z "$_pl" ] && continue
        ilog "  $_pl"
        case "$_pl" in
            VOOCPHY_*|CGCL_*|PUC_*|VOTE_*|SHELL_*|MANIFEST_*) ui_print "  $_pl" ;;
        esac
    done
    _VP_OK=$(printf '%s\n' "$_PROBE_OUT" | sed -n 's/^VOOCPHY_OK=//p' | head -n 1 | tr -d '\r')
    if [ "$_PROBE_RC" -eq 0 ] && [ "$_VP_OK" = "1" ]; then
        ui_print "- [PASS] 驱动点位匹配通过，已放行 svooc_tune.ko"
    else
        if [ "$_PROBE_RC" -eq 0 ]; then
            ui_print "- [WARN] voocphy 未命中（将退回 cgcl 兼容模式），正在打包本机驱动便于适配..."
        else
            ui_print "- [WARN] 驱动未通过安全匹配校验，已自动锁定禁止加载 svooc_tune.ko（Horae 正常可用）"
        fi
        _M=$(getprop ro.product.model 2>/dev/null | tr -cd 'A-Za-z0-9_-')
        [ -z "$_M" ] && _M="unknown"
        _K=$(uname -r 2>/dev/null | cut -d- -f1 | tr -cd '0-9.')
        [ -z "$_K" ] && _K="k"
        _ADAPT_TMP="/data/local/tmp/horae_adapt_$$"
        _ADAPT_TAR="/storage/emulated/0/horae_adapt_needed_${_M}_${_K}.tar.gz"
        mkdir -p "$_ADAPT_TMP" 2>/dev/null
        cp -f "$MANIFEST" "$_ADAPT_TMP/ko_manifest.conf" 2>/dev/null
        cp -f "$INST_LOG" "$_ADAPT_TMP/install.log" 2>/dev/null
        cp -f "$_CHG_KO" "$_ADAPT_TMP/oplus_chg_v2.ko" 2>/dev/null
        if tar -czf "$_ADAPT_TAR" -C "$_ADAPT_TMP" . 2>/dev/null; then
            ui_print "- 已自动打包适配所需文件: $_ADAPT_TAR"
            ilog "packaged adapt archive: $_ADAPT_TAR"
        fi
        rm -rf "$_ADAPT_TMP" 2>/dev/null
    fi
    sync 2>/dev/null || true
else
    printf 'KO_MODE=builtin_fallback\nKO_BLOCKED=0\n' > "$MANIFEST" 2>/dev/null
    ilog "ko_probe skipped (ko=${_CHG_KO:-builtin_or_missing}), using kernel canary fallback"
    sync 2>/dev/null || true
fi

ui_print "- 安装日志已同步落盘: /sdcard/Download/horae_install_last.log"
ui_print "- 卸载本模块时将自动清除覆盖层并还原原厂温控配置"
ui_print "- 安装完成，正在跳转 QQ 交流群: 1098137020 ..."
ilog "========== INSTALL DONE =========="
sync 2>/dev/null || true

# 6. 安装完成后自动跳转到 QQ 群 1098137020 的加群界面
am start -a android.intent.action.VIEW -d "mqqapi://card/show_pslcard?src_type=internal&version=1&uin=1098137020&card_type=group&source=qrcode" >/dev/null 2>&1 &