# android-usb-bluetooth-hal

Userspace USB-HCI Bluetooth HAL (`android.hardware.bluetooth@1.0`) and Magisk module for rooted Android devices. Routes Android’s native Bluetooth stack — including software **LHDC v5 (192 kHz / 24-bit / 1000 kbps)** — through an external **TP-Link UB500 Plus** (`2357:0604`, Realtek `RTL8761BU`) USB Bluetooth adapter over Linux `usbfs` (`/dev/bus/usb/...`) with **zero kernel recompilation** and **automatic fallback** to internal Qualcomm Bluetooth when unplugged.

---

## Tested Environment

| Component | Details |
| :--- | :--- |
| **Device** | Xiaomi Redmi Note 8 (`ginkgo`) |
| **Custom ROM** | Infinity-X (**Android 17**, build `CP2A.260605.016`) |
| **Kernel** | `4.14.357-openela-perf` (`CONFIG_BT_HCIBTUSB` not set, `CONFIG_MODULE_SIG_FORCE=y`) |
| **Root** | Magisk `31.1` |
| **Audio Codec Mod** | Modded **LHDC v5 192 kHz / 24-bit / 1000 kbps** software A2DP (`lhdc-v5-ginkgo-192k` + `android17-lhdc-a2dp-universal`) |
| **USB Bluetooth Adapter** | TP-Link UB500 Plus (`VID:PID 2357:0604`, Realtek `RTL8761BU`, firmware `0xDFC6D922`) |
| **Bluetooth Audio Sink** | OnePlus Buds 4 (LHDC v5) |

---

## Why This Exists

Older Qualcomm devices like the Redmi Note 8 (`ginkgo`) use an older internal Bluetooth radio (`WCN3990`) that shares the 2.4 GHz antenna with Wi-Fi, causing severe audio stuttering at high bitrates (such as LHDC v5 192 kHz / 1000 kbps).

Android kernels rarely enable `CONFIG_BT_HCIBTUSB`, and kernels with `CONFIG_MODULE_SIG_FORCE=y` reject out-of-tree `.ko` modules. This project bypasses the kernel Bluetooth driver layer completely by talking to the USB dongle directly from userspace inside the Android Bluetooth HAL via Linux `usbfs` (`USBDEVFS_CONTROL`, `USBDEVFS_BULK`, and async `USBDEVFS_SUBMITURB` / `USBDEVFS_REAPURBNDELAY`).

---

## How It Works

1. **HIDL Vtable Proxy (`btusb_hal.cpp`)**
   * Replaces `/vendor/lib64/hw/android.hardware.bluetooth@1.0-impl-qti.so` via Magisk while keeping the original Qualcomm library alongside it as `android.hardware.bluetooth@1.0-impl-qti-orig.so`.
   * Intercepts `HIDL_FETCH_IBluetoothHci` and patches the 5 `IBluetoothHci` methods (`initialize`, `sendHciCommand`, `sendAclData`, `sendScoData`, `close`) without breaking Android’s `RefBase` / `IBase` / `libhidlbase` ABI.
   * When the TP-Link UB500 Plus (`2357:0604`) is connected via OTG, `initialize()` claims USB Interface 0, uploads `rtl8761bu_fw.bin` + `rtl8761bu_config.bin` via Realtek vendor HCI command `0xFC20`, starts an async URB RX thread for Interrupt IN (`0x81`, HCI Events) and Bulk IN (`0x82`, ACL Data), and notifies Android’s Bluetooth stack.
   * When the USB dongle is unplugged, `initialize()` falls back cleanly to the original Qualcomm Bluetooth HAL.
2. **Magisk Module (`magisk_module/`)**
   * `post-fs-data.sh` & `sepolicy.rule`: Grants `hal_bluetooth_default` access to `/dev/bus/usb`, `/sys/bus/usb/devices`, and `/vendor/firmware/rtl_bt` via `magiskpolicy --live`.
   * `service.sh`: Watches for `2357:0604` plug-in / unplug transitions every 2 seconds, sets permissions (`0666`), disables USB autosuspend (`power/control = on`) on the dongle and parent USB hubs, forces `persist.bluetooth.a2dp_offload.disabled=true`, and automatically restarts the Bluetooth HAL so plugging or unplugging switches between the TP-Link UB500 Plus and internal Qualcomm Bluetooth in ~3–4 seconds without rebooting.
   * `system.prop`: Disables Qualcomm hardware A2DP offload so Android’s software A2DP encoder (including LHDC v5) streams raw ACL packets over USB HCI.

---

## Known Notes / Tips

* **Direct OTG Adapter Recommended:** Multi-port USB-C PD hubs (e.g., 8-in-1 hubs reporting `Powered cable w/ sink`) can cause the Redmi Note 8 (`ginkgo`) 4.14 `msm-dwc3` kernel driver to get stuck in `host` mode after hot-unplugging without re-starting `xhci-hcd`. Using a simple passive USB-C OTG adapter avoids this and draws significantly less battery. If a PD hub gets stuck, briefly plugging in a standard USB-C charger for 1–2 seconds resets the controller out of stuck host mode.

---

## Repository Structure

* `btusb_hal.cpp` — Userspace USB-HCI `IBluetoothHci` HIDL 1.0 wrapper + RTL8761BU firmware loader.
* `magisk_module/` — Magisk module scripts & metadata (`module.prop`, `system.prop`, `sepolicy.rule`, `post-fs-data.sh`, `service.sh`).
* `firmware/` — Realtek `rtl8761bu_fw.bin` and `rtl8761bu_config.bin` from `linux-firmware`.
* `probe_btusb.c` — Standalone USB-HCI diagnostic tool (reads HCI/LMP version, Realtek ROM version, BD_ADDR, ACL MTU).
* `test_fwload.c` — Standalone Realtek `RTL8761BU` firmware download test tool.
* `build.ps1` — Windows NDK build script (`arm64-v8a`).

---

## Building

Requires **Android NDK** (tested with NDK `27.0.12077973`):

```powershell
.\build.ps1
```

Or manually with `aarch64-linux-android29-clang++`:

```bash
aarch64-linux-android29-clang++ -shared -fPIC -O2 -std=c++17 -static-libstdc++ \
  -llog -ldl -o android.hardware.bluetooth@1.0-impl-qti.so btusb_hal.cpp
```

---

## Installation (Magisk)

1. Copy the module files to `/data/adb/modules/btusb-ub500-hal/`.
2. Place your compiled `android.hardware.bluetooth@1.0-impl-qti.so` into:
   `/data/adb/modules/btusb-ub500-hal/system/vendor/lib64/hw/android.hardware.bluetooth@1.0-impl-qti.so`
3. Copy your device’s **original** `/vendor/lib64/hw/android.hardware.bluetooth@1.0-impl-qti.so` to:
   `/data/adb/modules/btusb-ub500-hal/system/vendor/lib64/hw/android.hardware.bluetooth@1.0-impl-qti-orig.so`
4. Copy `firmware/rtl8761bu_fw.bin` and `firmware/rtl8761bu_config.bin` into:
   `/data/adb/modules/btusb-ub500-hal/system/vendor/firmware/rtl_bt/`
5. Set SELinux contexts (`vendor_file` for `.so`, `vendor_firmware_file` for `.bin`) and reboot.
6. Re-pair your Bluetooth earbuds once (since the adapter MAC address now comes from the TP-Link UB500 Plus).

---

## Verification

Check `logcat -s BtUsbHal` and `dumpsys bluetooth_manager`:

```text
BtUsbHal: Detected TP-Link UB500 Plus at /dev/bus/usb/001/007 — initializing USB-HCI backend!
BtUsbHal: RTL8761BU firmware download complete (120 fragments)!
BtUsbHal: USB-HCI backend ACTIVE! Notifying Android BT stack...
```

`dumpsys bluetooth_manager` will report `manufacturer_name: 93` (Realtek), `A2dpOffloadEnabled: false`, and your UB500 Plus MAC address.

---

## Credits

* Realtek `rtl8761bu_fw.bin` & `rtl8761bu_config.bin` from [linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware).
* Realtek firmware download protocol based on Linux kernel `drivers/bluetooth/btrtl.c`.
