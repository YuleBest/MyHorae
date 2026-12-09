#!/system/bin/sh
# ============================================================
# Horae 温控策略管理 Pro (KSU WebUI Backend v2.0)
# 调用: sh horae.sh <action> [args...]
# ============================================================

SELF_DIR=$(dirname "$0")
MODDIR=$(dirname "$SELF_DIR")
BIN="$MODDIR/tools/horae_crypt"
WORK="/data/adb/horae_policy"
OVL="/data/oplus_lib/horae.conf"
find_base_conf() {
    for _p in \
        "/system_ext/etc/horae/horae.conf" \
        "/vendor/etc/horae/horae.conf" \
        "/odm/etc/horae/horae.conf" \
        "/my_product/etc/horae/horae.conf"; do
        if [ -f "$_p" ]; then
            echo "$_p"
            return 0
        fi
    done
    return 1
}

# 优先匹配新平台 ODM 多配置/专属配置文件，找不到时返回空（由上层回退到旧平台单配置模式）
find_target_conf() {
    if [ -f "/odm/etc/horae/horae_target.conf" ]; then
        echo "/odm/etc/horae/horae_target.conf"
        return 0
    fi
    for _dir in "/odm/etc/horae" "/my_product/etc/horae" "/vendor/etc/horae" "/system_ext/etc/horae"; do
        if [ -d "$_dir" ]; then
            for _f in "$_dir"/horae_target*.conf; do
                if [ -f "$_f" ]; then
                    echo "$_f"
                    return 0
                fi
            done
        fi
    done
    return 1
}

SRC_MAIN=$(find_base_conf)
[ -z "$SRC_MAIN" ] && SRC_MAIN="/system_ext/etc/horae/horae.conf"
SRC_TARGET=$(find_target_conf)

mkdir -p "$WORK" 2>/dev/null

err() { echo "ERROR: $*" >&2; exit 1; }
need_root() { [ "$(id -u)" = "0" ] || err "需要 root 权限"; }

get_prj() {
    _p=$(cat /proc/oplusVersion/prjName 2>/dev/null | tr -d '\r\n ')
    [ -z "$_p" ] && _p=$(getprop ro.separate.soft 2>/dev/null | tr -d '\r\n ')
    [ -z "$_p" ] && _p=$(getprop ro.product.device 2>/dev/null | tr -d '\r\n ')
    [ -z "$_p" ] && _p="unknown"
    echo "$_p"
}

do_status() {
    _svc=$(getprop init.svc.horae)
    _en=$(getprop persist.sys.horae.enable)
    _log=$(getprop persist.sys.horae.loglevel)
    [ -z "$_log" ] && _log="0"
    _dc=$(getprop persist.sys.horae.dc)
    [ -z "$_dc" ] && _dc="1"
    _prj=$(get_prj)
    _model=$(getprop ro.product.model)
    _plat=$(getprop ro.board.platform)
    _st=$(cat /proc/shell-temp 2>/dev/null | tr -d '\r\n ')
    [ -z "$_st" ] && _st="0"

    # 从 dumpsys horae 快速提取实时 Temp 和 ThrottlingLevel
    _dump=$(dumpsys horae 2>/dev/null | head -n 12)
    _temp=$(echo "$_dump" | grep "^Temp:" | cut -d: -f2 | tr -d '\r\n ')
    _lvl=$(echo "$_dump" | grep "^ThrottlingLevel:" | cut -d: -f2 | tr -d '\r\n ')
    _git=$(echo "$_dump" | grep "^Git version:" | cut -d: -f2 | tr -d '\r\n ')

    if [ -z "$_temp" ] && [ "$_st" -gt 0 ] 2>/dev/null; then
        _temp=$(awk -v t="$_st" 'BEGIN { printf "%.2f", t / 1000.0 }')
    fi
    [ -z "$_temp" ] && _temp="N/A"
    [ -z "$_lvl" ] && _lvl="N/A"

    if [ -f "$OVL" ]; then
        _ov_size=$(stat -c %s "$OVL" 2>/dev/null)
        _ov_time=$(date -r "$OVL" "+%Y-%m-%d %H:%M:%S" 2>/dev/null)
        _ov="deployed"
    else
        _ov_size="0"
        _ov_time="-"
        _ov="factory"
    fi

    _monet=$(settings get secure theme_customization_overlay_packages 2>/dev/null | grep -oE '"android\.theme\.customization\.(system_palette|accent_color)":"[0-9a-fA-F]+"' | head -n 1 | cut -d'"' -f4)
    _night=$(settings get secure ui_night_mode 2>/dev/null | tr -d '\r\n ')

    echo "service=$_svc"
    echo "enable=$_en"
    echo "loglevel=$_log"
    echo "dc=$_dc"
    echo "project=$_prj"
    echo "model=$_model"
    echo "platform=$_plat"
    echo "shell_temp_raw=$_st"
    echo "temp_celsius=$_temp"
    echo "throttling_level=$_lvl"
    echo "git_version=$_git"
    echo "overlay_state=$_ov"
    echo "overlay_size=$_ov_size"
    echo "overlay_time=$_ov_time"
    echo "monet_seed=$_monet"
    echo "ui_night_mode=$_night"
    if [ -n "$SRC_TARGET" ] && [ -f "$SRC_TARGET" ]; then
        echo "has_target_conf=1"
        echo "target_conf_path=$SRC_TARGET"
    else
        echo "has_target_conf=0"
        echo "target_conf_path="
    fi
    if [ -x "$BIN" ]; then echo "bin_ok=yes"; else echo "bin_ok=no"; fi
}

# 读取当前生效配置（若存在覆盖层则解密覆盖层，否则通过 dumpsys horae config 获取合并后的完整配置）
do_dump() {
    need_root
    if [ -f "$OVL" ]; then
        "$BIN" dec "$OVL" "$WORK/current.json" || err "解密覆盖层失败"
        cat "$WORK/current.json"
        return 0
    fi
    # 若无覆盖层，优先从运行中的 horae 服务导出已合并 ODM 的完整配置
    _live=$(dumpsys horae config 2>/dev/null | sed '1s/^getHoraeConfig result://')
    if echo "$_live" | grep -q '"thermal_status_model"'; then
        echo "$_live" > "$WORK/current.json"
        cat "$WORK/current.json"
        return 0
    fi
    [ -f "$SRC_MAIN" ] || err "未找到基础配置: $SRC_MAIN"
    "$BIN" dec "$SRC_MAIN" "$WORK/.base.json" || err "解密基础层失败"
    cat "$WORK/.base.json"
}

# 分别导出 Base (system_ext) 与 Target (odm) 原始 JSON，供前端深度合并出完整原厂基准配置
do_dump_base() {
    need_root
    [ -f "$SRC_MAIN" ] || err "未找到基础配置: $SRC_MAIN"
    "$BIN" dec "$SRC_MAIN" "$WORK/origin_base.json" || err "解密 $SRC_MAIN 失败"
    cat "$WORK/origin_base.json"
}

do_dump_target() {
    need_root
    if [ -n "$SRC_TARGET" ] && [ -f "$SRC_TARGET" ]; then
        "$BIN" dec "$SRC_TARGET" "$WORK/origin_target.json" || err "解密 $SRC_TARGET 失败"
        cat "$WORK/origin_target.json"
    else
        # 旧平台无 ODM target 文件，返回空对象，由前端回退为单层基础配置模式
        echo "{}"
    fi
}

do_dump_saved() {
    need_root
    if [ -f "$WORK/last_saved.json" ]; then
        cat "$WORK/last_saved.json"
    elif [ -f "$WORK/pending.json" ]; then
        cat "$WORK/pending.json"
    fi
}

# 读取实时各 Thermal Zone 硬件传感器温度 (单进程批量读取，仅需 ~20ms，避免 fork 卡顿)
do_zones() {
    grep -H . /sys/class/thermal/thermal_zone*/type /sys/class/thermal/thermal_zone*/temp 2>/dev/null | awk -F'[:/]' '
    $6 == "type" { t[$5] = $7 }
    $6 == "temp" { v[$5] = $7 }
    END {
        for (z in t) {
            if (t[z] != "" && v[z] != "") {
                print t[z] "=" v[z]
            }
        }
    }'
}

unlock_ovl() {
    if [ -e "$OVL" ]; then
        chattr -i "$OVL" 2>/dev/null
        chmod 644 "$OVL" 2>/dev/null
    fi
}

lock_ovl() {
    if [ -f "$OVL" ]; then
        chown root:root "$OVL" 2>/dev/null
        chmod 444 "$OVL" 2>/dev/null
        touch "$OVL" 2>/dev/null
        chattr +i "$OVL" 2>/dev/null
    fi
}

do_apply() {
    need_root
    _json="$1"
    [ -f "$_json" ] || err "找不到 JSON: $_json"
    grep -q '"temp_threshold"' "$_json" || err "JSON 缺少 temp_threshold"
    grep -q '"thermal_status_model"' "$_json" || err "JSON 缺少 thermal_status_model"
    grep -q '"shell_temp_fitting_model"' "$_json" || err "JSON 缺少 shell_temp_fitting_model"

    _jsize=$(stat -c %s "$_json" 2>/dev/null || wc -c < "$_json")
    if [ -n "$SRC_TARGET" ] && [ -f "$SRC_TARGET" ]; then
        # 新平台（存在 ODM target 拟合文件）：严格拦截过小 JSON，防止丢失拟合模型
        if [ "$_jsize" -lt 3200 ] 2>/dev/null; then
            err "新平台 JSON 体积过小 (${_jsize} B)，疑似丢失机型专属拟合模型，已拦截部署！"
        fi
    else
        # 旧平台回退（无 ODM target 文件，如 Ace 3V 等基础 ~2592B 配置）：仅校验基本完整性
        if [ "$_jsize" -lt 1000 ] 2>/dev/null; then
            err "JSON 体积异常过小 (${_jsize} B)，已拦截部署！"
        fi
    fi

    if [ -f "$OVL" ]; then
        cp -f "$OVL" "$WORK/backup_$(date +%Y%m%d_%H%M%S).bin" 2>/dev/null
        # 只保留最近 10 份备份
        ls -1t "$WORK"/backup_*.bin 2>/dev/null | tail -n +11 | xargs rm -f 2>/dev/null
    fi

    "$BIN" enc "$_json" "$WORK/.new.bin" || err "AES-128-CBC 加密失败"
    unlock_ovl
    cp -f "$WORK/.new.bin" "$WORK/horae.conf.custom" 2>/dev/null
    cp -f "$WORK/.new.bin" "$OVL" || err "写入 $OVL 失败"
    lock_ovl

    # 记录最后一次用户在 WebUI 保存部署的配置，供下次打开 WebUI 时比对是否被系统重置或篡改
    cp -f "$_json" "$WORK/last_saved.json" 2>/dev/null

    setprop persist.sys.horae.enable 1
    stop horae 2>/dev/null
    sleep 1
    start horae 2>/dev/null
    sleep 2

    # 同时触发一次在线 config reload 确保万无一失
    dumpsys horae config >/dev/null 2>&1

    _ok=$(logcat -d -s horae -t 200 2>/dev/null | grep -c "decryptConfig: $OVL success")
    _bad=$(logcat -d -s horae -t 200 2>/dev/null | grep -cE "Read config file failed|no temp_level_config|No thermal status model|Parse thermal status config faild")

    echo "deployed=1"
    echo "json_size=$_jsize"
    echo "decrypt_ok=$_ok"
    echo "errors=$_bad"
    [ "$_bad" -gt 0 ] && echo "WARN=检测到配置异常日志，请检查或回滚"
    return 0
}

# 免重启热重载（利用逆向出的 dumpsys horae config 触发 MessageHandle case 2）
do_reload() {
    need_root
    dumpsys horae config >/dev/null 2>&1
    echo "reloaded=1"
    do_status
}

do_rollback() {
    need_root
    unlock_ovl
    rm -f "$OVL" "$WORK/horae.conf.custom"
    stop horae 2>/dev/null
    sleep 1
    start horae 2>/dev/null
    sleep 2
    echo "rolled_back=1"
    do_status
}

do_service() {
    need_root
    _act="$1"
    case "$_act" in
        start|enable)
            setprop persist.sys.horae.enable 1
            start horae 2>/dev/null
            sleep 1
            ;;
        stop|disable)
            setprop persist.sys.horae.enable 0
            stop horae 2>/dev/null
            sleep 1
            ;;
        restart)
            stop horae 2>/dev/null
            sleep 1
            start horae 2>/dev/null
            sleep 1
            ;;
        loglevel)
            setprop persist.sys.horae.loglevel "${2:-0}"
            ;;
        dc)
            setprop persist.sys.horae.dc "${2:-1}"
            ;;
    esac
    do_status
}

do_backup_global() {
    need_root
    _dir="$WORK/gbackup_$(date +%Y%m%d_%H%M%S)"
    mkdir -p "$_dir" || err "创建备份目录失败"
    _cnt=0
    if [ -f "$OVL" ]; then
        cp -f "$OVL" "$_dir/horae.conf" && _cnt=$((_cnt + 1))
    fi
    for _cf in charging_hyper_mode_config.txt charging_thermal_config_default.txt; do
        if [ -f "/data/adb/horae_policy/curves/$_cf" ]; then
            cp -f "/data/adb/horae_policy/curves/$_cf" "$_dir/$_cf" && _cnt=$((_cnt + 1))
        fi
    done
    if [ -f "/data/adb/horae_policy/svooc_tune.conf" ]; then
        cp -f "/data/adb/horae_policy/svooc_tune.conf" "$_dir/svooc_tune.conf" && _cnt=$((_cnt + 1))
    fi
    if [ "$_cnt" -eq 0 ]; then
        rm -rf "$_dir"
        err "当前没有可备份的自定义配置文件"
    fi
    ls -1dt "$WORK"/gbackup_* 2>/dev/null | tail -n +11 | xargs rm -rf 2>/dev/null
    echo "created=$(basename "$_dir")"
}

do_backups() {
    need_root
    for d in $(ls -1dt "$WORK"/gbackup_* 2>/dev/null); do
        [ -d "$d" ] || continue
        _bn=$(basename "$d")
        _bs=$(du -sb "$d" 2>/dev/null | awk '{print $1}')
        [ -z "$_bs" ] && _bs=0
        _bt=$(date -r "$d" "+%Y-%m-%d %H:%M:%S" 2>/dev/null)
        _tags=""
        [ -f "$d/horae.conf" ] && _tags="Horae"
        if [ -f "$d/charging_hyper_mode_config.txt" ] || [ -f "$d/charging_thermal_config_default.txt" ] || [ -f "$d/svooc_tune.conf" ]; then
            [ -n "$_tags" ] && _tags="$_tags+充电曲线" || _tags="充电曲线"
        fi
        echo "$_bn|$_bs|$_bt|$_tags"
    done
    for b in $(ls -1t "$WORK"/backup_*.bin 2>/dev/null); do
        [ -f "$b" ] || continue
        _bn=$(basename "$b")
        _bs=$(stat -c %s "$b" 2>/dev/null)
        _bt=$(date -r "$b" "+%Y-%m-%d %H:%M:%S" 2>/dev/null)
        echo "$_bn|$_bs|$_bt|Horae(旧)"
    done
}

do_del_backup() {
    need_root
    case "$1" in
        */*|*..*) err "非法备份名称" ;;
        gbackup_*|backup_*.bin) ;;
        *) err "非法备份名称" ;;
    esac
    rm -rf "$WORK/$1"
    echo "deleted=$1"
}

do_restore_backup() {
    need_root
    case "$1" in
        */*|*..*) err "非法备份名称" ;;
        gbackup_*|backup_*.bin) ;;
        *) err "非法备份名称" ;;
    esac
    _b="$WORK/$1"
    if [ -d "$_b" ]; then
        if [ -f "$_b/horae.conf" ]; then
            "$BIN" dec "$_b/horae.conf" "$WORK/.restore_test.json" || err "Horae 备份解密校验失败"
            unlock_ovl
            cp -f "$_b/horae.conf" "$WORK/horae.conf.custom" 2>/dev/null
            cp -f "$_b/horae.conf" "$OVL" || err "恢复 horae.conf 失败"
            cp -f "$WORK/.restore_test.json" "$WORK/last_saved.json" 2>/dev/null
            lock_ovl
            stop horae 2>/dev/null
            sleep 1
            start horae 2>/dev/null
        fi
        _chg_restored=0
        mkdir -p /data/adb/horae_policy/curves 2>/dev/null
        for _cf in charging_hyper_mode_config.txt charging_thermal_config_default.txt; do
            if [ -f "$_b/$_cf" ]; then
                cp -f "$_b/$_cf" "/data/adb/horae_policy/curves/$_cf" || err "恢复 $_cf 失败"
                chmod 0644 "/data/adb/horae_policy/curves/$_cf"
                _chg_restored=1
            fi
        done
        if [ -f "$_b/svooc_tune.conf" ]; then
            cp -f "$_b/svooc_tune.conf" "/data/adb/horae_policy/svooc_tune.conf" || err "恢复 svooc_tune.conf 失败"
            chmod 0644 "/data/adb/horae_policy/svooc_tune.conf"
            _chg_restored=1
        fi
        if [ "$_chg_restored" -eq 1 ] && [ -f "$MODDIR/webroot/chg_ctl.sh" ]; then
            sh "$MODDIR/webroot/chg_ctl.sh" svooc_tune_reload >/dev/null 2>&1
        fi
        sleep 1
        echo "restored=$1"
        do_status
        return 0
    fi
    [ -f "$_b" ] || err "备份文件不存在: $_b"
    "$BIN" dec "$_b" "$WORK/.restore_test.json" || err "备份文件解密校验失败"
    unlock_ovl
    cp -f "$_b" "$WORK/horae.conf.custom" 2>/dev/null
    cp -f "$_b" "$OVL" || err "恢复备份失败"
    cp -f "$WORK/.restore_test.json" "$WORK/last_saved.json" 2>/dev/null
    lock_ovl
    stop horae 2>/dev/null
    sleep 1
    start horae 2>/dev/null
    sleep 2
    echo "restored=$1"
    do_status
}

case "$1" in
    status)         need_root; do_status ;;
    dump)           do_dump ;;
    dump_base)      do_dump_base ;;
    dump_target)    do_dump_target ;;
    dump_saved)     do_dump_saved ;;
    zones)          do_zones ;;
    apply)          do_apply "$2" ;;
    reload)         do_reload ;;
    rollback)       do_rollback ;;
    service)        do_service "$2" "$3" ;;
    backups)        do_backups ;;
    backup_global)  do_backup_global ;;
    del_backup)     do_del_backup "$2" ;;
    restore)        do_restore_backup "$2" ;;
    disable)        do_service stop ;;
    selftest)       need_root; "$BIN" selftest ;;
    *)
        echo "usage: $0 {status|dump|dump_base|dump_target|dump_saved|zones|apply <json>|reload|rollback|service <start|stop|restart|loglevel|dc>|backups|backup_global|del_backup <name>|restore <name>|selftest}"
        ;;
esac