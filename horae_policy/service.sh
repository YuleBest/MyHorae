#!/system/bin/sh
# ============================================================
# Horae温控策略自定义 - 开机守护与禁用/卸载即时还原脚本
# 作者: 汲水拾遗
# ============================================================

MODDIR="${0%/*}"
OVL="/data/oplus_lib/horae.conf"

INJECT="$MODDIR/tools/chg_inject"
HOOK_SO="$MODDIR/tools/libchg_hook.so"
CUSTOM_DIR="/data/oplus_lib"

# 等待系统开机完成
while [ "$(getprop sys.boot_completed)" != "1" ]; do
    sleep 2
done
sleep 3

# 若模块被标记为移除或禁用，立即清理覆盖层还原原厂配置（charging_*.txt 按 ownership.list 保护原有文件）
OWN_LIST="/data/adb/horae_policy/ownership.list"
if [ -f "$MODDIR/remove" ] || [ -f "$MODDIR/disable" ]; then
    chattr -i "$OVL" 2>/dev/null
    chmod 0644 "$OVL" 2>/dev/null
    rm -f "$OVL" 2>/dev/null
    if [ -f "$OWN_LIST" ]; then
        while IFS= read -r _owned || [ -n "$_owned" ]; do
            case "$_owned" in
                "$CUSTOM_DIR"/charging_*.txt) rm -f "$_owned" 2>/dev/null ;;
            esac
        done < "$OWN_LIST"
    fi
    rm -rf /data/vendor/thermal/custom 2>/dev/null
    setprop persist.sys.horae.enable 1 2>/dev/null
    stop horae 2>/dev/null
    sleep 1
    start horae 2>/dev/null
    dumpsys horae config >/dev/null 2>&1
    pkill -f "vendor\.oplus\.hardware\.charger.*service" 2>/dev/null
    [ -x /vendor/bin/thermal_intf ] && sh "$MODDIR/webroot/chg_ctl.sh" mtk_enable >/dev/null 2>&1
    for _vn in UFCS_DISABLE PPS_DISABLE VOOC_DISABLE; do
        if [ -e "/proc/oplus-votable/$_vn/force_active" ]; then
            chmod 0644 "/proc/oplus-votable/$_vn/force_active" 2>/dev/null
            echo 0 > "/proc/oplus-votable/$_vn/force_active" 2>/dev/null
            chmod 0444 "/proc/oplus-votable/$_vn/force_active" 2>/dev/null
        fi
    done
    if [ -w /sys/module/svooc_tune/parameters/enable ]; then
        echo 0 > /sys/module/svooc_tune/parameters/enable 2>/dev/null
    fi
    grep -q '^svooc_tune ' /proc/modules 2>/dev/null && rmmod svooc_tune 2>/dev/null
    exit 0
fi

# 正常启用状态下，每次开机将自定义 horae.conf 覆盖到 /data/oplus_lib/ 并设为只读防云控篡改
mkdir -p /data/adb/horae_policy "$CUSTOM_DIR" 2>/dev/null
CUSTOM_HORAE="/data/adb/horae_policy/horae.conf.custom"
if [ ! -f "$CUSTOM_HORAE" ] && [ -f "$OVL" ]; then
    cp -f "$OVL" "$CUSTOM_HORAE" 2>/dev/null
fi
if [ -f "$CUSTOM_HORAE" ]; then
    chattr -i "$OVL" 2>/dev/null
    chmod 0644 "$OVL" 2>/dev/null
    cp -f "$CUSTOM_HORAE" "$OVL" 2>/dev/null
    chown root:root "$OVL" 2>/dev/null
    chmod 0444 "$OVL" 2>/dev/null
    touch "$OVL" 2>/dev/null
    chattr +i "$OVL" 2>/dev/null
    dumpsys horae config >/dev/null 2>&1
fi

# 清理旧版遗留在 /data/oplus_lib/ 且属于本模块的充电曲线文件，确保旧 ptrace 机制彻底退场
if [ -f "$OWN_LIST" ]; then
    for _old_cf in /data/oplus_lib/charging_hyper_mode_config.txt /data/oplus_lib/charging_thermal_config_default.txt; do
        if [ -f "$_old_cf" ] && grep -qxF "$_old_cf" "$OWN_LIST" 2>/dev/null; then
            rm -f "$_old_cf" 2>/dev/null
        fi
    done
fi
touch /data/adb/horae_policy/chg_disabled 2>/dev/null

# 初始化极速充电曲线到持久化目录 /data/adb/horae_policy/curves/（无极速表机型自动回退普通表）
CURVE_DIR="/data/adb/horae_policy/curves"
mkdir -p "$CURVE_DIR" 2>/dev/null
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
        cp -f "$_chg_src" "$CURVE_DIR/charging_hyper_mode_config.txt"
        chmod 0644 "$CURVE_DIR/charging_hyper_mode_config.txt"
    fi
fi

# 若用户已开启「关闭 MTK charger-cooler」，开机自动注入 thermal_core 并热重载
if [ -x "$INJECT" ] && [ -f "$HOOK_SO" ] && [ -f /data/adb/horae_policy/mtk_chg_cooler_disabled ] && [ -x /vendor/bin/thermal_core ]; then
    (
        i=0
        while [ $i -lt 60 ]; do
            MPID=$(pidof thermal_core 2>/dev/null | awk '{print $1}')
            if [ -n "$MPID" ]; then
                sh "$MODDIR/webroot/chg_ctl.sh" mtk_disable >/dev/null 2>&1
                break
            fi
            sleep 0.5
            i=$((i + 1))
        done
    ) &
fi

# 开机恢复持久化 FPSGO 温度阈值与 oplus-votable 强控（若内核支持）
if [ -f /data/adb/horae_policy/fpsgo_temp.conf ]; then
    read -r _THRM _LMT < /data/adb/horae_policy/fpsgo_temp.conf 2>/dev/null
    [ -n "$_THRM" ] && [ -n "$_LMT" ] && sh "$MODDIR/webroot/chg_ctl.sh" other_apply_fpsgo "$_THRM" "$_LMT" >/dev/null 2>&1
fi
if [ -f /data/adb/horae_policy/votable_cooldown_off ]; then
    sh "$MODDIR/webroot/chg_ctl.sh" votable_cooldown_off >/dev/null 2>&1
fi
if [ -f /data/adb/horae_policy/votable_curr_override ]; then
    read -r _VN _VV < /data/adb/horae_policy/votable_curr_override 2>/dev/null
    [ -n "$_VN" ] && [ -n "$_VV" ] && sh "$MODDIR/webroot/chg_ctl.sh" votable_curr_set "$_VN" "$_VV" >/dev/null 2>&1
fi
if [ -f /data/adb/horae_policy/cpulimit_disabled ]; then
    sh "$MODDIR/webroot/chg_ctl.sh" other_cpulimit_off >/dev/null 2>&1
fi

# 开机加载 SVOOC 探进提速内核模块并应用 /data/adb/horae_policy/svooc_tune.conf（零后台进程）
if [ -f "$MODDIR/tools/svooc_tune.ko" ] || [ -d "$MODDIR/tools/ko" ]; then
    sh "$MODDIR/webroot/chg_ctl.sh" svooc_tune_reload >/dev/null 2>&1
fi
