#!/system/bin/sh
# ============================================================
# Horae温控策略自定义 - 卸载还原脚本
# 作者: 汲水拾遗
# 作用: 卸载模块时删除 /data/oplus_lib/horae.conf 覆盖层并还原至原厂温控状态
# ============================================================

OPLUS_LIB_DIR="${OPLUS_LIB_DIR:-/data/oplus_lib}"
OVL="$OPLUS_LIB_DIR/horae.conf"
WORK="${WORK:-/data/adb/horae_policy}"
MTK_CUSTOM_DIR="${MTK_CUSTOM_DIR:-/data/vendor/thermal/custom}"

# 1. 移除本模块专属运行时覆盖层；charging_*.txt 严格按 ownership.list 清理，保护安装前已存在的用户文件
chattr -i "$OVL" 2>/dev/null
chmod 0644 "$OVL" 2>/dev/null
rm -f "$OVL" \
      "$OPLUS_LIB_DIR/chg_inject" \
      "$OPLUS_LIB_DIR/libchg_hook.so" 2>/dev/null
if [ -f "$WORK/ownership.list" ]; then
    while IFS= read -r _owned || [ -n "$_owned" ]; do
        case "$_owned" in
            "$OPLUS_LIB_DIR"/charging_*.txt) rm -f "$_owned" 2>/dev/null ;;
        esac
    done < "$WORK/ownership.list"
else
    rm -f "$OPLUS_LIB_DIR/charging_thermal_config_default.txt" \
          "$OPLUS_LIB_DIR/charging_hyper_mode_config.txt" 2>/dev/null
fi
rm -rf "$MTK_CUSTOM_DIR" 2>/dev/null

# 离线单元测试模式：仅验证文件清理与所有权逻辑，跳过真机系统服务调用
if [ "${DRY_SKIP_SYS:-0}" = "1" ]; then
    rm -rf "$WORK" 2>/dev/null
    exit 0
fi

# 2. 清理模块工作目录与运行时节点状态
for vn in COOL_DOWN VOOC_CURR PPS_CURR UFCS_CURR WIRED_FCC FCC UFCS_DISABLE PPS_DISABLE VOOC_DISABLE; do
    if [ -e "/proc/oplus-votable/$vn/force_active" ]; then
        chmod 0644 "/proc/oplus-votable/$vn/force_active" 2>/dev/null
        echo 0 > "/proc/oplus-votable/$vn/force_active" 2>/dev/null
        chmod 0444 "/proc/oplus-votable/$vn/force_active" 2>/dev/null
    fi
done
setprop persist.vendor.enable.cpulimit true 2>/dev/null
[ -e /proc/game_opt/disable_cpufreq_limit ] && echo 0 > /proc/game_opt/disable_cpufreq_limit 2>/dev/null
[ -w /sys/module/svooc_tune/parameters/enable ] && echo 0 > /sys/module/svooc_tune/parameters/enable 2>/dev/null
grep -q '^svooc_tune ' /proc/modules 2>/dev/null && rmmod svooc_tune 2>/dev/null
rm -rf "$WORK" 2>/dev/null

# 3. 恢复原厂温控与充电服务状态并重载配置
setprop persist.sys.horae.enable 1 2>/dev/null
stop horae 2>/dev/null
sleep 1
start horae 2>/dev/null
dumpsys horae config >/dev/null 2>&1
pkill -f "vendor\.oplus\.hardware\.charger.*service" 2>/dev/null
if [ -x /vendor/bin/thermal_intf ]; then
    CUR_TP=$(cat /data/vendor/thermal/.current_tp 2>/dev/null | tr -d '\r\n ')
    CUR_TP="${CUR_TP##*/}"
    [ -n "$CUR_TP" ] || CUR_TP="thermal.conf"
    for f in /vendor/etc/thermal/thermal_policy_*.conf /vendor/etc/thermal/*.conf; do
        [ -f "$f" ] || continue
        BN="${f##*/}"
        case "$BN" in
            "$CUR_TP"|disable_thermal*|thermal_evb.conf|thermal_mtbf.conf|thermal_options.conf) continue ;;
            *) /vendor/bin/thermal_intf apply "$BN" >/dev/null 2>&1; sleep 0.15; break ;;
        esac
    done
    /vendor/bin/thermal_intf apply "$CUR_TP" >/dev/null 2>&1
fi
