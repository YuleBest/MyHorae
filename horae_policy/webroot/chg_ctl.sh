#!/system/bin/sh
# ============================================================
# MyHorae 充电/温控统一 CLI 分发入口（保持全部历史子命令 100% 兼容）
# 具体功能实现按职责拆分为 webroot/features/{charge_curve,svooc,mtk_other,status}.sh
# ============================================================

SCRIPT_DIR="${0%/*}"
[ "$SCRIPT_DIR" = "$0" ] && SCRIPT_DIR="."
MODDIR="${SCRIPT_DIR%/webroot}"
INJECT="$MODDIR/tools/chg_inject"
HOOK_SO="$MODDIR/tools/libchg_hook.so"
CUSTOM_DIR="/data/adb/horae_policy/curves"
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

FEATURE_DIR="$SCRIPT_DIR/features"
for _mod in charge_curve.sh svooc.sh mtk_other.sh status.sh; do
    [ -f "$FEATURE_DIR/$_mod" ] && . "$FEATURE_DIR/$_mod"
done

case "$1" in
status)               cmd_status "$@" ;;
read)                 cmd_read "$@" ;;
save)                 cmd_save "$@" ;;
restore)              cmd_restore "$@" ;;
inject)               cmd_inject "$@" ;;
enable)               cmd_enable "$@" ;;
disable)              cmd_disable "$@" ;;
reload)               cmd_reload "$@" ;;
mtk_disable)          cmd_mtk_disable "$@" ;;
mtk_enable)           cmd_mtk_enable "$@" ;;
votable_cooldown_off) cmd_votable_cooldown_off "$@" ;;
votable_cooldown_on)  cmd_votable_cooldown_on "$@" ;;
votable_curr_set)     cmd_votable_curr_set "$@" ;;
votable_curr_off)     cmd_votable_curr_off "$@" ;;
other_status)         cmd_other_status "$@" ;;
other_cpulimit_off)   cmd_other_cpulimit_off "$@" ;;
other_cpulimit_on)    cmd_other_cpulimit_on "$@" ;;
other_apply_fpsgo)    cmd_other_apply_fpsgo "$@" ;;
other_reset_fpsgo)    cmd_other_reset_fpsgo "$@" ;;
svooc_tune_reload)    cmd_svooc_tune_reload "$@" ;;
svooc_tune_apply)     cmd_svooc_tune_apply "$@" ;;
sys_wallpaper)        cmd_sys_wallpaper "$@" ;;
diag)                 shift; exec sh "$SCRIPT_DIR/diag_collect.sh" "$@" ;;
*)
    echo "Usage: $0 {status|read|save|restore|inject|enable|disable|reload|mtk_disable|mtk_enable|votable_cooldown_off|votable_cooldown_on|votable_curr_set|votable_curr_off|other_status|other_cpulimit_off|other_cpulimit_on|other_apply_fpsgo|other_reset_fpsgo|svooc_tune_reload|svooc_tune_apply|sys_wallpaper|diag}"
    exit 1
    ;;
esac
