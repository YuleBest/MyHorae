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

# 1. 创建持久化工作目录（存放备份快照与上次保存配置）
mkdir -p /data/adb/horae_policy 2>/dev/null
chmod 755 /data/adb/horae_policy 2>/dev/null

# 2. 设置可执行权限
if [ -f "$MODPATH/tools/horae_crypt" ]; then
    chmod 755 "$MODPATH/tools/horae_crypt"
    chown root:root "$MODPATH/tools/horae_crypt" 2>/dev/null
fi

if [ -f "$MODPATH/tools/chg_inject" ]; then
    chmod 755 "$MODPATH/tools/chg_inject"
    chown root:root "$MODPATH/tools/chg_inject" 2>/dev/null
fi

if [ -f "$MODPATH/tools/libchg_hook.so" ]; then
    chmod 644 "$MODPATH/tools/libchg_hook.so"
    chown root:root "$MODPATH/tools/libchg_hook.so" 2>/dev/null
fi

if [ -f "$MODPATH/webroot/horae.sh" ]; then
    chmod 755 "$MODPATH/webroot/horae.sh"
fi

if [ -f "$MODPATH/webroot/chg_ctl.sh" ]; then
    chmod 755 "$MODPATH/webroot/chg_ctl.sh"
fi

if [ -d "$MODPATH/webroot/features" ]; then
    chmod 755 "$MODPATH/webroot/features/"*.sh 2>/dev/null
fi

if [ -f "$MODPATH/service.sh" ]; then
    chmod 755 "$MODPATH/service.sh"
fi

if [ -f "$MODPATH/uninstall.sh" ]; then
    chmod 755 "$MODPATH/uninstall.sh"
fi

# 3. 运行 FIPS-197 AES-128-CBC 加解密引擎自检
if [ -x "$MODPATH/tools/horae_crypt" ]; then
    RESULT=$("$MODPATH/tools/horae_crypt" selftest 2>&1)
    ui_print "- 加解密引擎自检: $RESULT"
    echo "[horae_policy] 加密自检: $RESULT" >> /data/adb/horae_policy/install.log
fi

# 4. 初始化充电温控自定义表到 /data/oplus_lib/（并记录资源所有权，卸载仅清理本模块创建的文件）
mkdir -p /data/oplus_lib 2>/dev/null
OWN_LIST="/data/adb/horae_policy/ownership.list"
touch "$OWN_LIST" 2>/dev/null
for _chg_name in charging_thermal_config_default.txt charging_hyper_mode_config.txt; do
    if [ ! -f "/data/oplus_lib/$_chg_name" ]; then
        _chg_src=""
        if [ -f "/odm/firmware/fastchg/$_chg_name" ]; then
            _chg_src="/odm/firmware/fastchg/$_chg_name"
        else
            for f in /odm/firmware/fastchg/*/"$_chg_name"; do
                if [ -f "$f" ]; then
                    _chg_src="$f"
                    break
                fi
            done
        fi
        if [ -n "$_chg_src" ]; then
            ui_print "- 复制官方 $_chg_name 到 /data/oplus_lib/..."
            cp -f "$_chg_src" "/data/oplus_lib/$_chg_name"
            chmod 0644 "/data/oplus_lib/$_chg_name"
            chcon u:object_r:oplus_lib_file:s0 "/data/oplus_lib/$_chg_name" 2>/dev/null
            grep -qxF "/data/oplus_lib/$_chg_name" "$OWN_LIST" 2>/dev/null || echo "/data/oplus_lib/$_chg_name" >> "$OWN_LIST"
        fi
    fi
done

ui_print "- 卸载本模块时将自动清除覆盖层并还原原厂温控配置"
ui_print "- 安装完成，正在跳转 QQ 交流群: 1098137020 ..."
echo "[horae_policy] 安装完成 ($(date '+%Y-%m-%d %H:%M:%S'))" >> /data/adb/horae_policy/install.log

# 4. 安装完成后自动跳转到 QQ 群 1098137020 的加群界面
am start -a android.intent.action.VIEW -d "mqqapi://card/show_pslcard?src_type=internal&version=1&uin=1098137020&card_type=group&source=qrcode" >/dev/null 2>&1 &