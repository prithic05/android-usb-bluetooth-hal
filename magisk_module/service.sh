#!/system/bin/sh
setprop persist.bluetooth.a2dp_offload.disabled true

find_ub500() {
    for d in /sys/bus/usb/devices/*; do
        [ -f "$d/idVendor" ] || continue
        vid=$(cat "$d/idVendor" 2>/dev/null)
        pid=$(cat "$d/idProduct" 2>/dev/null)
        if [ "$vid" = "2357" ] && [ "$pid" = "0604" ]; then
            echo "$d"
            return 0
        fi
    done
    return 1
}

prep_ub500() {
    d="$1"
    bus=$(cat "$d/busnum" 2>/dev/null)
    dev=$(cat "$d/devnum" 2>/dev/null)
    if [ -n "$bus" ] && [ -n "$dev" ]; then
        node=$(printf "/dev/bus/usb/%03d/%03d" "$bus" "$dev")
        [ -c "$node" ] && chmod 0666 "$node" 2>/dev/null
    fi
    [ -w "$d/power/control" ] && echo on > "$d/power/control" 2>/dev/null
    [ -w "$d/power/autosuspend_delay_ms" ] && echo -1 > "$d/power/autosuspend_delay_ms" 2>/dev/null
    # Only keep parent USB hubs awake (must have idVendor) — NEVER touch platform ssusb/dwc3!
    parent=$(dirname "$(readlink -f "$d")")
    while [ "$parent" != "/" ] && [ -f "$parent/idVendor" ]; do
        [ -w "$parent/power/control" ] && echo on > "$parent/power/control" 2>/dev/null
        parent=$(dirname "$parent")
    done
}

restart_bt_hal() {
    bt_on=$(settings get global bluetooth_on 2>/dev/null)
    cmd bluetooth_manager disable >/dev/null 2>&1
    sleep 1
    killall com.android.bluetooth 2>/dev/null
    stop vendor.bluetooth-1-0-qti 2>/dev/null
    sleep 1
    start vendor.bluetooth-1-0-qti 2>/dev/null
    sleep 1
    if [ "$bt_on" = "1" ] || [ "$bt_on" = "2" ]; then
        cmd bluetooth_manager enable >/dev/null 2>&1
    fi
}

# Wait for boot to complete
while [ "$(getprop sys.boot_completed)" != "1" ]; do
    sleep 2
done

INIT_DEV=$(find_ub500)
if [ -n "$INIT_DEV" ]; then
    prep_ub500 "$INIT_DEV"
    PREV_STATE=1
    # If BT booted on internal Qualcomm before USB enumerated, switch to UB500 now
    if ! dumpsys bluetooth_manager 2>/dev/null | grep -q "manufacturer_name: 93"; then
        restart_bt_hal
    fi
else
    PREV_STATE=0
fi

# Hotplug watcher: auto-switch Bluetooth HAL on plug/unplug without reboot
(
    while true; do
        DEV=$(find_ub500)
        if [ -n "$DEV" ]; then
            prep_ub500 "$DEV"
            CUR_STATE=1
        else
            CUR_STATE=0
        fi

        if [ "$CUR_STATE" != "$PREV_STATE" ]; then
            PREV_STATE="$CUR_STATE"
            sleep 1
            if [ "$CUR_STATE" = "1" ]; then
                DEV=$(find_ub500)
                [ -n "$DEV" ] && prep_ub500 "$DEV"
            fi
            restart_bt_hal
        fi
        sleep 2
    done
) &
