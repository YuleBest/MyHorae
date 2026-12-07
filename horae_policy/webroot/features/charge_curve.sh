#!/system/bin/sh
# Feature module: custom charging curve file management & charger service injection/reload
# Sourced by chg_ctl.sh (expects MODDIR, INJECT, HOOK_SO, CUSTOM_DIR, ODM_DIR, DISABLE_FLAG).

sanitize_name() {
    case "$1" in
        ""|*/*|*..*) return 1 ;;
        *.txt|*.csv|*.json) return 0 ;;
        *) return 1 ;;
    esac
}

find_odm_file() {
    if [ -f "$ODM_DIR/$1" ]; then
        echo "$ODM_DIR/$1"
        return 0
    fi
    for f in "$ODM_DIR"/*/"$1"; do
        if [ -f "$f" ]; then
            echo "$f"
            return 0
        fi
    done
    if [ "$1" = "charging_hyper_mode_config.txt" ]; then
        find_odm_file "charging_thermal_config_default.txt"
    fi
}

ensure_copied() {
    NAME="$1"
    mkdir -p "$CUSTOM_DIR" 2>/dev/null
    if [ ! -f "$CUSTOM_DIR/$NAME" ]; then
        ODM_FILE=$(find_odm_file "$NAME")
        if [ -n "$ODM_FILE" ] && [ -f "$ODM_FILE" ]; then
            cp -f "$ODM_FILE" "$CUSTOM_DIR/$NAME"
            chmod 0644 "$CUSTOM_DIR/$NAME"
        fi
    fi
}

find_charger_pid() {
    pgrep -f "vendor\.oplus\.hardware\.charger.*service" 2>/dev/null | head -n 1
}

kill_charger() {
    pkill -f "vendor\.oplus\.hardware\.charger.*service" 2>/dev/null
}

cmd_read() {
    NAME="$2"
    MODE="${3:-current}"
    sanitize_name "$NAME" || { echo "ERR: invalid filename"; exit 1; }
    if [ "$MODE" = "factory" ]; then
        ODM_FILE=$(find_odm_file "$NAME")
        if [ -n "$ODM_FILE" ] && [ -f "$ODM_FILE" ]; then
            echo "SOURCE:factory"
            cat "$ODM_FILE"
        else
            echo "ERR: factory file not found"
            exit 1
        fi
        exit 0
    fi
    ensure_copied "$NAME"
    if [ -f "$CUSTOM_DIR/$NAME" ]; then
        ODM_FILE=$(find_odm_file "$NAME")
        if [ -n "$ODM_FILE" ] && cmp -s "$CUSTOM_DIR/$NAME" "$ODM_FILE"; then
            echo "SOURCE:official"
        else
            echo "SOURCE:custom"
        fi
        cat "$CUSTOM_DIR/$NAME"
    else
        echo "ERR: file not found"
        exit 1
    fi
}

cmd_save() {
    NAME="$2"
    B64="$3"
    sanitize_name "$NAME" || { echo "ERR: invalid filename"; exit 1; }
    [ -n "$B64" ] || { echo "ERR: empty payload"; exit 1; }
    mkdir -p "$CUSTOM_DIR" 2>/dev/null
    TMP="$CUSTOM_DIR/.${NAME}.tmp"
    printf '%s' "$B64" | base64 -d > "$TMP" || { rm -f "$TMP"; echo "ERR: base64 decode failed"; exit 1; }
    mv "$TMP" "$CUSTOM_DIR/$NAME"
    chmod 0644 "$CUSTOM_DIR/$NAME"
    echo "OK: saved $CUSTOM_DIR/$NAME"
}

cmd_restore() {
    NAME="$2"
    sanitize_name "$NAME" || { echo "ERR: invalid filename"; exit 1; }
    mkdir -p "$CUSTOM_DIR" 2>/dev/null
    ODM_FILE=$(find_odm_file "$NAME")
    if [ -n "$ODM_FILE" ] && [ -f "$ODM_FILE" ]; then
        cp -f "$ODM_FILE" "$CUSTOM_DIR/$NAME"
        chmod 0644 "$CUSTOM_DIR/$NAME"
        echo "OK: restored $CUSTOM_DIR/$NAME from $ODM_FILE"
    else
        rm -f "$CUSTOM_DIR/$NAME"
        echo "OK: removed $CUSTOM_DIR/$NAME"
    fi
}

cmd_inject() {
    if [ ! -x "$INJECT" ] || [ ! -f "$HOOK_SO" ]; then
        echo "ERR: injector or hook.so missing in $MODDIR/tools"
        exit 1
    fi
    "$INJECT" "$HOOK_SO"
}

cmd_enable() {
    rm -f "$DISABLE_FLAG" 2>/dev/null
    if [ ! -x "$INJECT" ] || [ ! -f "$HOOK_SO" ]; then
        echo "ERR: injector or hook.so missing in $MODDIR/tools"
        exit 1
    fi
    "$INJECT" "$HOOK_SO"
}

cmd_disable() {
    mkdir -p /data/adb/horae_policy 2>/dev/null
    touch "$DISABLE_FLAG"
    OLD_PID=$(find_charger_pid)
    kill_charger
    i=0
    NEW_PID=""
    while [ $i -lt 80 ]; do
        CAND=$(find_charger_pid)
        if [ -n "$CAND" ] && [ "$CAND" != "$OLD_PID" ]; then
            NEW_PID="$CAND"
            break
        fi
        sleep 0.05
        i=$((i + 1))
    done
    echo "OK: disabled & restarted charger service (pid=${NEW_PID:-unknown})"
}

cmd_reload() {
    OLD_PID=$(find_charger_pid)
    kill_charger
    i=0
    NEW_PID=""
    while [ $i -lt 80 ]; do
        CAND=$(find_charger_pid)
        if [ -n "$CAND" ] && [ "$CAND" != "$OLD_PID" ]; then
            NEW_PID="$CAND"
            break
        fi
        sleep 0.05
        i=$((i + 1))
    done
    if [ -z "$NEW_PID" ]; then
        echo "ERR: charger service did not restart"
        exit 1
    fi
    if [ -f "$DISABLE_FLAG" ]; then
        echo "OK: restarted without inject (disabled)"
        exit 0
    fi
    sleep 0.2
    "$INJECT" "$HOOK_SO"
}
