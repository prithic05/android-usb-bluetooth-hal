#!/system/bin/sh
magiskpolicy --live \
  "allow hal_bluetooth_default device dir *" \
  "allow hal_bluetooth_default usb_device dir *" \
  "allow hal_bluetooth_default usb_device chr_file *" \
  "allow hal_bluetooth_default sysfs dir *" \
  "allow hal_bluetooth_default sysfs lnk_file *" \
  "allow hal_bluetooth_default sysfs file *" \
  "allow hal_bluetooth_default sysfs_usb dir *" \
  "allow hal_bluetooth_default sysfs_usb lnk_file *" \
  "allow hal_bluetooth_default sysfs_usb file *" \
  "allow hal_bluetooth_default vendor_firmware_file dir *" \
  "allow hal_bluetooth_default vendor_firmware_file file *" 2>/dev/null

for d in /sys/bus/usb/devices/*; do
    [ -f "$d/idVendor" ] || continue
    vid=$(cat "$d/idVendor" 2>/dev/null)
    pid=$(cat "$d/idProduct" 2>/dev/null)
    if [ "$vid" = "2357" ] && [ "$pid" = "0604" ]; then
        bus=$(cat "$d/busnum" 2>/dev/null)
        dev=$(cat "$d/devnum" 2>/dev/null)
        if [ -n "$bus" ] && [ -n "$dev" ]; then
            node=$(printf "/dev/bus/usb/%03d/%03d" "$bus" "$dev")
            [ -c "$node" ] && chmod 0666 "$node" 2>/dev/null
        fi
        [ -w "$d/power/control" ] && echo on > "$d/power/control" 2>/dev/null
    fi
done
