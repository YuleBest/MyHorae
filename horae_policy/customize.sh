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

chmod 755 "$MODPATH/webroot/"*.sh 2>/dev/null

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

# 4. 迁移旧版 /data/oplus_lib 充电曲线至 /data/adb/horae_policy/curves/ 并安全关闭旧版 ptrace 注入机制
CURVE_DIR="/data/adb/horae_policy/curves"
OWN_LIST="/data/adb/horae_policy/ownership.list"
mkdir -p "$CURVE_DIR" /data/adb/horae_policy 2>/dev/null
for _chg_name in charging_hyper_mode_config.txt charging_thermal_config_default.txt; do
    if [ -f "/data/oplus_lib/$_chg_name" ]; then
        if [ ! -f "$CURVE_DIR/$_chg_name" ]; then
            ui_print "- 迁移旧版 $_chg_name 至 /data/adb/horae_policy/curves/..."
            cp -f "/data/oplus_lib/$_chg_name" "$CURVE_DIR/$_chg_name"
            chmod 0644 "$CURVE_DIR/$_chg_name"
        fi
        if [ -f "$OWN_LIST" ] && grep -qxF "/data/oplus_lib/$_chg_name" "$OWN_LIST" 2>/dev/null; then
            rm -f "/data/oplus_lib/$_chg_name" 2>/dev/null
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
    fi
fi
touch /data/adb/horae_policy/chg_disabled 2>/dev/null
_OLD_CHG_PID=$(pgrep -f "vendor\.oplus\.hardware\.charger.*service" 2>/dev/null | head -n 1)
if [ -n "$_OLD_CHG_PID" ] && grep -q "chg_hook" "/proc/$_OLD_CHG_PID/maps" 2>/dev/null; then
    ui_print "- 安全关闭旧版充电 HAL 注入，重启原厂充电服务..."
    kill "$_OLD_CHG_PID" 2>/dev/null
fi

ui_print "- 卸载本模块时将自动清除覆盖层并还原原厂温控配置"
ui_print "- 安装完成，正在跳转 QQ 交流群: 1098137020 ..."
echo "[horae_policy] 安装完成 ($(date '+%Y-%m-%d %H:%M:%S'))" >> /data/adb/horae_policy/install.log

# 4. 安装完成后自动跳转到 QQ 群 1098137020 的加群界面
am start -a android.intent.action.VIEW -d "mqqapi://card/show_pslcard?src_type=internal&version=1&uin=1098137020&card_type=group&source=qrcode" >/dev/null 2>&1 &