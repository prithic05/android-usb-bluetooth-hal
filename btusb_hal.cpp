#include <android/log.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <atomic>
#include <mutex>

#define LOG_TAG "BtUsbHal"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

static constexpr uint16_t TARGET_VID = 0x2357; // TP-Link
static constexpr uint16_t TARGET_PID = 0x0604; // UB500 / UB500 Plus (RTL8761BU)

static constexpr int NUM_EVT_URBS = 4;
static constexpr int NUM_ACL_URBS = 4;
static constexpr size_t EVT_URB_BUF_SIZE = 272;  // Multiple of 16, > 257 max HCI event
static constexpr size_t ACL_URB_BUF_SIZE = 2048; // Multiple of 64, > 1025 max ACL

// Exact AArch64 HIDL ABI structs verified against device's android.hardware.bluetooth@1.0.so
struct HidlReturnVoid {
    uint8_t data[40];
};

struct HidlVecU8 {
    uint8_t* mBuffer;
    uint32_t mSize;
    bool mOwnsBuffer;
    uint8_t _pad[3];
};

struct SpRaw {
    void* ptr;
};

// Function pointer types for IBluetoothHci vtable slots
using FnInit = HidlReturnVoid (*)(void* self, const SpRaw* cb);
using FnSendVec = HidlReturnVoid (*)(void* self, const HidlVecU8* data);
using FnClose = HidlReturnVoid (*)(void* self);

// Function pointer types for IBluetoothHciCallbacks vtable slots
using FnCbInitComplete = HidlReturnVoid (*)(void* cb, int32_t status);
using FnCbRecvVec = HidlReturnVoid (*)(void* cb, const HidlVecU8* data);

// RefBase & return_status helpers resolved dynamically from process
using FnRefStrong = void (*)(const void* refbase, const void* id);
using FnReturnStatusDtor = void (*)(void* ret_status);

static FnRefStrong g_incStrong = nullptr;
static FnRefStrong g_decStrong = nullptr;
static FnReturnStatusDtor g_returnStatusDtor = nullptr;

// Original QTI implementation fallback
static void* g_orig_dl = nullptr;
static void* g_custom_vtable[34] = {nullptr};
static FnInit g_orig_initialize = nullptr;
static FnSendVec g_orig_sendHciCommand = nullptr;
static FnSendVec g_orig_sendAclData = nullptr;
static FnSendVec g_orig_sendScoData = nullptr;
static FnClose g_orig_close = nullptr;

// USB-HCI state
static std::mutex g_state_mutex;
static std::mutex g_cmd_mutex;
static std::mutex g_acl_tx_mutex;
static std::mutex g_cb_mutex;
static std::atomic<bool> g_usb_active{false};
static std::atomic<bool> g_running{false};
static int g_usb_fd = -1;
static int g_wake_pipe[2] = {-1, -1};
static void* g_cb_ptr = nullptr;
static pthread_t g_rx_thread;
static bool g_rx_thread_started = false;

static HidlReturnVoid make_ok_return() {
    HidlReturnVoid r;
    memset(&r, 0, sizeof(r));
    return r;
}

static void destroy_return_status(HidlReturnVoid* r) {
    // Mark checked (byte 32 = 1) so destructor never aborts, then call ~return_status()
    r->data[32] = 1;
    if (g_returnStatusDtor) {
        g_returnStatusDtor(r);
    }
}

static void* get_refbase(void* hidl_obj) {
    if (!hidl_obj) return nullptr;
    uintptr_t vptr = *(uintptr_t*)hidl_obj;
    int64_t vbase_off = *(int64_t*)(vptr - 0x18);
    return (void*)((uintptr_t)hidl_obj + vbase_off);
}

static void cb_inc_strong(void* cb) {
    if (cb && g_incStrong) {
        g_incStrong(get_refbase(cb), &g_cb_ptr);
    }
}

static void cb_dec_strong(void* cb) {
    if (cb && g_decStrong) {
        g_decStrong(get_refbase(cb), &g_cb_ptr);
    }
}

static void invoke_cb_init_complete(void* cb, int32_t status) {
    if (!cb) return;
    void** vptr = *(void***)cb;
    auto fn = reinterpret_cast<FnCbInitComplete>(vptr[13]);
    HidlReturnVoid r = fn(cb, status);
    destroy_return_status(&r);
}

static void invoke_cb_hci_event(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lk(g_cb_mutex);
    if (!g_cb_ptr) return;
    HidlVecU8 vec{const_cast<uint8_t*>(data), static_cast<uint32_t>(len), false, {0, 0, 0}};
    void** vptr = *(void***)g_cb_ptr;
    auto fn = reinterpret_cast<FnCbRecvVec>(vptr[14]);
    HidlReturnVoid r = fn(g_cb_ptr, &vec);
    destroy_return_status(&r);
}

static void invoke_cb_acl_data(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lk(g_cb_mutex);
    if (!g_cb_ptr) return;
    HidlVecU8 vec{const_cast<uint8_t*>(data), static_cast<uint32_t>(len), false, {0, 0, 0}};
    void** vptr = *(void***)g_cb_ptr;
    auto fn = reinterpret_cast<FnCbRecvVec>(vptr[15]);
    HidlReturnVoid r = fn(g_cb_ptr, &vec);
    destroy_return_status(&r);
}

static uint16_t rd_le16(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int find_usb_device(uint16_t vid, uint16_t pid, char* devpath, size_t len) {
    DIR* d = opendir("/sys/bus/usb/devices");
    if (!d) {
        ALOGE("opendir(/sys/bus/usb/devices) failed: %s", strerror(errno));
        return -1;
    }
    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char path[512], vbuf[16] = {0}, pbuf[16] = {0};
        FILE* f;

        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idVendor", de->d_name);
        f = fopen(path, "r");
        if (!f) continue;
        if (!fgets(vbuf, sizeof(vbuf), f)) { fclose(f); continue; }
        fclose(f);

        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idProduct", de->d_name);
        f = fopen(path, "r");
        if (!f) continue;
        if (!fgets(pbuf, sizeof(pbuf), f)) { fclose(f); continue; }
        fclose(f);

        if ((uint16_t)strtoul(vbuf, NULL, 16) == vid &&
            (uint16_t)strtoul(pbuf, NULL, 16) == pid) {
            int bus = 0, dev = 0;
            snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/busnum", de->d_name);
            f = fopen(path, "r"); if (f) { fscanf(f, "%d", &bus); fclose(f); }
            snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/devnum", de->d_name);
            f = fopen(path, "r"); if (f) { fscanf(f, "%d", &dev); fclose(f); }
            closedir(d);
            snprintf(devpath, len, "/dev/bus/usb/%03d/%03d", bus, dev);
            return 0;
        }
    }
    closedir(d);
    return -1;
}

static int usb_send_hci_cmd_raw(int fd, const uint8_t* data, size_t len) {
    struct usbdevfs_ctrltransfer ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.bRequestType = 0x20; // Class | Interface | Host-to-Device
    ctrl.bRequest = 0x00;
    ctrl.wValue = 0x0000;
    ctrl.wIndex = 0x0000;
    ctrl.wLength = static_cast<uint16_t>(len);
    ctrl.timeout = 2000;
    ctrl.data = const_cast<uint8_t*>(data);
    return ioctl(fd, USBDEVFS_CONTROL, &ctrl);
}

static int sync_send_hci_cmd(int fd, uint16_t opcode, const uint8_t* params, uint8_t plen) {
    uint8_t buf[260];
    buf[0] = opcode & 0xFF;
    buf[1] = (opcode >> 8) & 0xFF;
    buf[2] = plen;
    if (plen && params) memcpy(buf + 3, params, plen);
    return usb_send_hci_cmd_raw(fd, buf, 3 + plen);
}

static int sync_read_hci_evt(int fd, uint8_t* buf, size_t maxlen, int timeout_ms) {
    struct usbdevfs_urb urb;
    memset(&urb, 0, sizeof(urb));
    urb.type = USBDEVFS_URB_TYPE_INTERRUPT;
    urb.endpoint = 0x81;
    urb.buffer = buf;
    urb.buffer_length = static_cast<int>(maxlen);
    urb.usercontext = (void*)0x1111;
    if (ioctl(fd, USBDEVFS_SUBMITURB, &urb) < 0) return -1;

    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLOUT;
    int pr = poll(&pfd, 1, timeout_ms);
    struct usbdevfs_urb* reaped = nullptr;
    if (pr > 0) {
        if (ioctl(fd, USBDEVFS_REAPURBNDELAY, &reaped) == 0 && reaped) {
            return reaped->actual_length;
        }
    }
    ioctl(fd, USBDEVFS_DISCARDURB, &urb);
    ioctl(fd, USBDEVFS_REAPURB, &reaped);
    return 0;
}

static int sync_cmd_wait(int fd, uint16_t opcode, const uint8_t* params, uint8_t plen,
                         uint8_t* out, size_t outlen) {
    if (sync_send_hci_cmd(fd, opcode, params, plen) < 0) return -1;
    for (int tries = 0; tries < 25; tries++) {
        int n = sync_read_hci_evt(fd, out, outlen, 1000);
        if (n <= 0) continue;
        if (out[0] == 0x0E && n >= 6) {
            uint16_t resp_op = rd_le16(out + 3);
            if (resp_op == opcode) return n;
        }
    }
    return -1;
}

static uint8_t* read_file_all(const char* path, size_t* out_len) {
    FILE* f = fopen(path, "rb");
    if (!f) return nullptr;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return nullptr; }
    uint8_t* buf = (uint8_t*)malloc(sz);
    if (!buf) { fclose(f); return nullptr; }
    if (fread(buf, 1, sz, f) != (size_t)sz) { free(buf); fclose(f); return nullptr; }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static bool rtl8761bu_load_firmware(int fd) {
    uint8_t evt[260];
    int n = sync_cmd_wait(fd, 0x1001, nullptr, 0, evt, sizeof(evt));
    if (n < 14 || evt[5] != 0) {
        ALOGE("HCI_Read_Local_Version_Information failed (n=%d)", n);
        return false;
    }
    uint16_t hci_rev = rd_le16(evt + 7);
    uint16_t lmp_subver = rd_le16(evt + 12);
    ALOGI("UB500 Plus version: HCI_Ver=0x%02X HCI_Rev=0x%04X LMP_Ver=0x%02X LMP_Subver=0x%04X",
          evt[6], hci_rev, evt[9], lmp_subver);

    if (lmp_subver == 0x8761 && hci_rev == 0x000B) {
        n = sync_cmd_wait(fd, 0xFC6D, nullptr, 0, evt, sizeof(evt));
        if (n < 7 || evt[5] != 0) {
            ALOGE("Realtek Read ROM Version failed");
            return false;
        }
        uint8_t rom_ver = evt[6];
        ALOGI("Realtek ROM version=%u, loading rtl8761bu firmware...", rom_ver);

        size_t fw_len = 0, cfg_len = 0;
        uint8_t* fw = read_file_all("/vendor/firmware/rtl_bt/rtl8761bu_fw.bin", &fw_len);
        if (!fw) fw = read_file_all("/data/adb/modules/btusb-ub500-hal/system/vendor/firmware/rtl_bt/rtl8761bu_fw.bin", &fw_len);
        uint8_t* cfg = read_file_all("/vendor/firmware/rtl_bt/rtl8761bu_config.bin", &cfg_len);
        if (!cfg) cfg = read_file_all("/data/adb/modules/btusb-ub500-hal/system/vendor/firmware/rtl_bt/rtl8761bu_config.bin", &cfg_len);

        if (!fw || fw_len < 16 || memcmp(fw, "Realtech", 8) != 0) {
            ALOGE("Failed to read valid rtl8761bu_fw.bin!");
            free(fw); free(cfg);
            return false;
        }

        uint32_t fw_ver = rd_le32(fw + 8);
        uint16_t num_patches = rd_le16(fw + 12);
        const uint8_t* chip_ids = fw + 14;
        const uint8_t* patch_lens = chip_ids + 2 * num_patches;
        const uint8_t* patch_offs = patch_lens + 2 * num_patches;

        uint16_t patch_len = 0;
        uint32_t patch_off = 0;
        for (int i = 0; i < num_patches; i++) {
            if (rd_le16(chip_ids + 2 * i) == (uint16_t)(rom_ver + 1)) {
                patch_len = rd_le16(patch_lens + 2 * i);
                patch_off = rd_le32(patch_offs + 4 * i);
            }
        }
        if (patch_len == 0 || patch_off + patch_len > fw_len) {
            ALOGE("No matching RTL8761BU patch for rom_ver=%u", rom_ver);
            free(fw); free(cfg);
            return false;
        }

        size_t total_len = patch_len + cfg_len;
        uint8_t* payload = (uint8_t*)malloc(total_len);
        memcpy(payload, fw + patch_off, patch_len);
        payload[patch_len - 4] = fw_ver & 0xFF;
        payload[patch_len - 3] = (fw_ver >> 8) & 0xFF;
        payload[patch_len - 2] = (fw_ver >> 16) & 0xFF;
        payload[patch_len - 1] = (fw_ver >> 24) & 0xFF;
        if (cfg && cfg_len > 0) memcpy(payload + patch_len, cfg, cfg_len);

        const size_t FRAG = 252;
        size_t num_frags = (total_len + FRAG - 1) / FRAG;
        for (size_t i = 0; i < num_frags; i++) {
            size_t off = i * FRAG;
            size_t chunk = total_len - off;
            if (chunk > FRAG) chunk = FRAG;
            uint8_t idx = (i < 0x80) ? (uint8_t)i : (uint8_t)(((i - 0x80) % 0x7F) + 1);
            if (i == num_frags - 1) idx |= 0x80;

            uint8_t cmd[255];
            cmd[0] = idx;
            memcpy(cmd + 1, payload + off, chunk);

            n = sync_cmd_wait(fd, 0xFC20, cmd, (uint8_t)(chunk + 1), evt, sizeof(evt));
            if (n < 6 || evt[5] != 0) {
                ALOGE("RTL8761BU firmware download failed at frag %zu (status=0x%02X)",
                      i, n >= 6 ? evt[5] : 0xFF);
                free(payload); free(fw); free(cfg);
                return false;
            }
        }
        free(payload); free(fw); free(cfg);
        ALOGI("RTL8761BU firmware download complete (%zu fragments)!", num_frags);
        usleep(150000);
    } else {
        ALOGI("RTL8761BU firmware already loaded (HCI_Rev=0x%04X LMP_Subver=0x%04X)", hci_rev, lmp_subver);
    }

    // Fresh HCI_Reset before handing off to Android Bluetooth stack
    n = sync_cmd_wait(fd, 0x0C03, nullptr, 0, evt, sizeof(evt));
    if (n < 6 || evt[5] != 0) {
        ALOGW("Pre-init HCI_Reset returned n=%d status=0x%02X", n, n >= 6 ? evt[5] : 0xFF);
    }
    return true;
}

struct UrbSlot {
    struct usbdevfs_urb urb;
    uint8_t* buf;
    bool active;
};

static void* usb_rx_thread_fn(void*) {
    ALOGI("USB-HCI RX thread started");
    UrbSlot evt_slots[NUM_EVT_URBS];
    UrbSlot acl_slots[NUM_ACL_URBS];

    memset(evt_slots, 0, sizeof(evt_slots));
    memset(acl_slots, 0, sizeof(acl_slots));

    for (int i = 0; i < NUM_EVT_URBS; i++) {
        evt_slots[i].buf = (uint8_t*)malloc(EVT_URB_BUF_SIZE);
        evt_slots[i].urb.type = USBDEVFS_URB_TYPE_INTERRUPT;
        evt_slots[i].urb.endpoint = 0x81;
        evt_slots[i].urb.buffer = evt_slots[i].buf;
        evt_slots[i].urb.buffer_length = EVT_URB_BUF_SIZE;
        evt_slots[i].urb.usercontext = &evt_slots[i];
        if (ioctl(g_usb_fd, USBDEVFS_SUBMITURB, &evt_slots[i].urb) == 0) {
            evt_slots[i].active = true;
        } else {
            ALOGE("Submit EVT URB %d failed: %s", i, strerror(errno));
        }
    }

    for (int i = 0; i < NUM_ACL_URBS; i++) {
        acl_slots[i].buf = (uint8_t*)malloc(ACL_URB_BUF_SIZE);
        acl_slots[i].urb.type = USBDEVFS_URB_TYPE_BULK;
        acl_slots[i].urb.endpoint = 0x82;
        acl_slots[i].urb.buffer = acl_slots[i].buf;
        acl_slots[i].urb.buffer_length = ACL_URB_BUF_SIZE;
        acl_slots[i].urb.usercontext = &acl_slots[i];
        if (ioctl(g_usb_fd, USBDEVFS_SUBMITURB, &acl_slots[i].urb) == 0) {
            acl_slots[i].active = true;
        } else {
            ALOGE("Submit ACL URB %d failed: %s", i, strerror(errno));
        }
    }

    uint8_t evt_acc[1024];
    size_t evt_acc_len = 0;
    uint8_t acl_acc[8192];
    size_t acl_acc_len = 0;

    while (g_running.load()) {
        struct pollfd pfds[2];
        pfds[0].fd = g_usb_fd;
        pfds[0].events = POLLOUT;
        pfds[1].fd = g_wake_pipe[0];
        pfds[1].events = POLLIN;

        int pr = poll(pfds, 2, 500);
        if (pr < 0) {
            if (errno == EINTR) continue;
            ALOGE("poll error: %s", strerror(errno));
            break;
        }
        if (pr == 0) continue;
        if (pfds[1].revents & POLLIN) {
            char tmp[16];
            read(g_wake_pipe[0], tmp, sizeof(tmp));
            if (!g_running.load()) break;
        }
        if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            ALOGE("USB device disconnected/error in poll (revents=0x%x)", pfds[0].revents);
            break;
        }

        // Reap all ready URBs
        while (g_running.load()) {
            struct usbdevfs_urb* reaped = nullptr;
            if (ioctl(g_usb_fd, USBDEVFS_REAPURBNDELAY, &reaped) < 0) {
                if (errno == EAGAIN) break;
                ALOGE("REAPURBNDELAY error: %s", strerror(errno));
                g_running.store(false);
                break;
            }
            if (!reaped) break;
            UrbSlot* slot = reinterpret_cast<UrbSlot*>(reaped->usercontext);
            slot->active = false;

            if (reaped->status == -ENODEV || reaped->status == -ESHUTDOWN) {
                ALOGE("USB URB fatal status %d (device removed)", reaped->status);
                g_running.store(false);
                break;
            }

            if (reaped->status == 0 && reaped->actual_length > 0) {
                if (reaped->endpoint == 0x81) {
                    size_t n = static_cast<size_t>(reaped->actual_length);
                    if (evt_acc_len + n > sizeof(evt_acc)) evt_acc_len = 0;
                    memcpy(evt_acc + evt_acc_len, slot->buf, n);
                    evt_acc_len += n;

                    while (evt_acc_len >= 2) {
                        size_t pkt_len = 2 + evt_acc[1];
                        if (evt_acc_len < pkt_len) break;
                        invoke_cb_hci_event(evt_acc, pkt_len);
                        evt_acc_len -= pkt_len;
                        if (evt_acc_len > 0) memmove(evt_acc, evt_acc + pkt_len, evt_acc_len);
                    }
                } else if (reaped->endpoint == 0x82) {
                    size_t n = static_cast<size_t>(reaped->actual_length);
                    if (acl_acc_len + n > sizeof(acl_acc)) acl_acc_len = 0;
                    memcpy(acl_acc + acl_acc_len, slot->buf, n);
                    acl_acc_len += n;

                    while (acl_acc_len >= 4) {
                        size_t dlen = rd_le16(acl_acc + 2);
                        size_t pkt_len = 4 + dlen;
                        if (pkt_len > sizeof(acl_acc)) {
                            acl_acc_len = 0;
                            break;
                        }
                        if (acl_acc_len < pkt_len) break;
                        invoke_cb_acl_data(acl_acc, pkt_len);
                        acl_acc_len -= pkt_len;
                        if (acl_acc_len > 0) memmove(acl_acc, acl_acc + pkt_len, acl_acc_len);
                    }
                }
            }

            // Resubmit URB immediately if still running
            if (g_running.load()) {
                if (ioctl(g_usb_fd, USBDEVFS_SUBMITURB, &slot->urb) == 0) {
                    slot->active = true;
                } else {
                    ALOGE("Resubmit URB ep=0x%02x failed: %s", slot->urb.endpoint, strerror(errno));
                }
            }
        }
    }

    // Cleanup all active URBs
    for (int i = 0; i < NUM_EVT_URBS; i++) {
        if (evt_slots[i].active) {
            ioctl(g_usb_fd, USBDEVFS_DISCARDURB, &evt_slots[i].urb);
        }
    }
    for (int i = 0; i < NUM_ACL_URBS; i++) {
        if (acl_slots[i].active) {
            ioctl(g_usb_fd, USBDEVFS_DISCARDURB, &acl_slots[i].urb);
        }
    }
    struct usbdevfs_urb* dummy = nullptr;
    for (int i = 0; i < NUM_EVT_URBS + NUM_ACL_URBS; i++) {
        if (ioctl(g_usb_fd, USBDEVFS_REAPURBNDELAY, &dummy) < 0) break;
    }
    for (int i = 0; i < NUM_EVT_URBS; i++) free(evt_slots[i].buf);
    for (int i = 0; i < NUM_ACL_URBS; i++) free(acl_slots[i].buf);

    ALOGI("USB-HCI RX thread exited");
    return nullptr;
}

static void stop_usb_hci_locked() {
    if (g_running.load()) {
        g_running.store(false);
        if (g_wake_pipe[1] >= 0) {
            char c = 1;
            write(g_wake_pipe[1], &c, 1);
        }
    }
    if (g_rx_thread_started) {
        pthread_join(g_rx_thread, nullptr);
        g_rx_thread_started = false;
    }
    if (g_wake_pipe[0] >= 0) { close(g_wake_pipe[0]); g_wake_pipe[0] = -1; }
    if (g_wake_pipe[1] >= 0) { close(g_wake_pipe[1]); g_wake_pipe[1] = -1; }
    if (g_usb_fd >= 0) {
        int iface = 0;
        ioctl(g_usb_fd, USBDEVFS_RELEASEINTERFACE, &iface);
        close(g_usb_fd);
        g_usb_fd = -1;
    }
    {
        std::lock_guard<std::mutex> clk(g_cb_mutex);
        if (g_cb_ptr) {
            cb_dec_strong(g_cb_ptr);
            g_cb_ptr = nullptr;
        }
    }
    g_usb_active.store(false);
}

// === Overridden IBluetoothHci vtable methods ===

static HidlReturnVoid usb_initialize(void* self, const SpRaw* cb_sp) {
    std::lock_guard<std::mutex> lk(g_state_mutex);
    stop_usb_hci_locked();

    char devpath[128] = {0};
    if (find_usb_device(TARGET_VID, TARGET_PID, devpath, sizeof(devpath)) == 0) {
        ALOGI("Detected TP-Link UB500 Plus at %s — initializing USB-HCI backend!", devpath);
        int fd = open(devpath, O_RDWR);
        if (fd >= 0) {
            int iface = 0;
            if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface) == 0) {
                if (rtl8761bu_load_firmware(fd)) {
                    g_usb_fd = fd;
                    pipe(g_wake_pipe);
                    {
                        std::lock_guard<std::mutex> clk(g_cb_mutex);
                        g_cb_ptr = cb_sp ? cb_sp->ptr : nullptr;
                        cb_inc_strong(g_cb_ptr);
                    }
                    g_usb_active.store(true);
                    g_running.store(true);
                    if (pthread_create(&g_rx_thread, nullptr, usb_rx_thread_fn, nullptr) == 0) {
                        g_rx_thread_started = true;
                        ALOGI("USB-HCI backend ACTIVE! Notifying Android BT stack...");
                        invoke_cb_init_complete(g_cb_ptr, 0 /* Status::SUCCESS */);
                        return make_ok_return();
                    } else {
                        ALOGE("pthread_create failed!");
                        stop_usb_hci_locked();
                    }
                } else {
                    ALOGE("RTL8761BU firmware init failed, releasing USB device");
                    ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
                    close(fd);
                }
            } else {
                ALOGE("USBDEVFS_CLAIMINTERFACE failed on %s: %s", devpath, strerror(errno));
                close(fd);
            }
        } else {
            ALOGE("open(%s) failed: %s (check chmod/SELinux!)", devpath, strerror(errno));
        }
    } else {
        ALOGI("TP-Link UB500 Plus (2357:0604) not plugged in — falling back to internal QTI Bluetooth");
    }

    g_usb_active.store(false);
    return g_orig_initialize(self, cb_sp);
}

static HidlReturnVoid usb_sendHciCommand(void* self, const HidlVecU8* cmd) {
    if (!g_usb_active.load()) {
        return g_orig_sendHciCommand(self, cmd);
    }
    if (!cmd || !cmd->mBuffer || cmd->mSize == 0) return make_ok_return();
    std::lock_guard<std::mutex> lk(g_cmd_mutex);
    if (g_usb_fd >= 0) {
        int r = usb_send_hci_cmd_raw(g_usb_fd, cmd->mBuffer, cmd->mSize);
        if (r < 0) {
            ALOGE("sendHciCommand (len=%u) failed: %s", cmd->mSize, strerror(errno));
        }
    }
    return make_ok_return();
}

static HidlReturnVoid usb_sendAclData(void* self, const HidlVecU8* data) {
    if (!g_usb_active.load()) {
        return g_orig_sendAclData(self, data);
    }
    if (!data || !data->mBuffer || data->mSize == 0) return make_ok_return();
    std::lock_guard<std::mutex> lk(g_acl_tx_mutex);
    if (g_usb_fd >= 0) {
        struct usbdevfs_bulktransfer bulk;
        memset(&bulk, 0, sizeof(bulk));
        bulk.ep = 0x02; // Bulk OUT
        bulk.len = data->mSize;
        bulk.timeout = 2000;
        bulk.data = data->mBuffer;
        int r = ioctl(g_usb_fd, USBDEVFS_BULK, &bulk);
        if (r < 0) {
            ALOGE("sendAclData (len=%u) failed: %s", data->mSize, strerror(errno));
        }
    }
    return make_ok_return();
}

static HidlReturnVoid usb_sendScoData(void* self, const HidlVecU8* data) {
    if (!g_usb_active.load()) {
        return g_orig_sendScoData(self, data);
    }
    return make_ok_return();
}

static HidlReturnVoid usb_close(void* self) {
    std::lock_guard<std::mutex> lk(g_state_mutex);
    if (!g_usb_active.load()) {
        return g_orig_close(self);
    }
    ALOGI("Closing USB-HCI backend");
    stop_usb_hci_locked();
    return make_ok_return();
}

extern "C" void* HIDL_FETCH_IBluetoothHci(const char* name) {
    ALOGI("HIDL_FETCH_IBluetoothHci(%s) — BtUsbHal wrapper loading", name ? name : "null");

    if (!g_incStrong) {
        g_incStrong = reinterpret_cast<FnRefStrong>(
            dlsym(RTLD_DEFAULT, "_ZNK7android7RefBase9incStrongEPKv"));
        g_decStrong = reinterpret_cast<FnRefStrong>(
            dlsym(RTLD_DEFAULT, "_ZNK7android7RefBase9decStrongEPKv"));
        g_returnStatusDtor = reinterpret_cast<FnReturnStatusDtor>(
            dlsym(RTLD_DEFAULT, "_ZN7android8hardware7details13return_statusD2Ev"));
        ALOGI("Resolved symbols: incStrong=%p decStrong=%p returnStatusDtor=%p",
              g_incStrong, g_decStrong, g_returnStatusDtor);
    }

    if (!g_orig_dl) {
        g_orig_dl = dlopen("/vendor/lib64/hw/android.hardware.bluetooth@1.0-impl-qti-orig.so", RTLD_NOW);
        if (!g_orig_dl) {
            ALOGE("dlopen(orig qti impl) failed: %s", dlerror());
            return nullptr;
        }
    }

    using FnFetch = void* (*)(const char*);
    auto orig_fetch = reinterpret_cast<FnFetch>(dlsym(g_orig_dl, "HIDL_FETCH_IBluetoothHci"));
    if (!orig_fetch) {
        ALOGE("dlsym(HIDL_FETCH_IBluetoothHci) failed: %s", dlerror());
        return nullptr;
    }

    void* real_hci = orig_fetch(name);
    if (!real_hci) {
        ALOGE("orig HIDL_FETCH_IBluetoothHci returned null");
        return nullptr;
    }

    void** orig_vptr = *(void***)real_hci;
    memcpy(g_custom_vtable, orig_vptr - 3, 34 * sizeof(void*));
    void** new_vptr = g_custom_vtable + 3;

    g_orig_initialize     = reinterpret_cast<FnInit>(new_vptr[13]);
    g_orig_sendHciCommand = reinterpret_cast<FnSendVec>(new_vptr[14]);
    g_orig_sendAclData    = reinterpret_cast<FnSendVec>(new_vptr[15]);
    g_orig_sendScoData    = reinterpret_cast<FnSendVec>(new_vptr[16]);
    g_orig_close          = reinterpret_cast<FnClose>(new_vptr[17]);

    void* sym_init = dlsym(g_orig_dl,
        "_ZN7android8hardware9bluetooth4V1_014implementation12BluetoothHci10initializeERKNS_2spINS2_22IBluetoothHciCallbacksEEE");
    ALOGI("vptr[13]=%p expected_init=%p match=%d", new_vptr[13], sym_init, (new_vptr[13] == sym_init));

    new_vptr[13] = reinterpret_cast<void*>(&usb_initialize);
    new_vptr[14] = reinterpret_cast<void*>(&usb_sendHciCommand);
    new_vptr[15] = reinterpret_cast<void*>(&usb_sendAclData);
    new_vptr[16] = reinterpret_cast<void*>(&usb_sendScoData);
    new_vptr[17] = reinterpret_cast<void*>(&usb_close);

    *(void***)real_hci = new_vptr;
    ALOGI("Patched IBluetoothHci vtable successfully (USB-HCI + QTI fallback ready)!");
    return real_hci;
}
