#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <linux/usbdevice_fs.h>

static uint16_t rd_le16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int find_usb_device(uint16_t vid, uint16_t pid, char *devpath, size_t len) {
    DIR *d = opendir("/sys/bus/usb/devices");
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char path[512], vbuf[16] = {0}, pbuf[16] = {0};
        FILE *f;
        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idVendor", de->d_name);
        f = fopen(path, "r"); if (!f) continue; fgets(vbuf, sizeof(vbuf), f); fclose(f);
        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idProduct", de->d_name);
        f = fopen(path, "r"); if (!f) continue; fgets(pbuf, sizeof(pbuf), f); fclose(f);
        if ((uint16_t)strtoul(vbuf, NULL, 16) == vid && (uint16_t)strtoul(pbuf, NULL, 16) == pid) {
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

static int send_hci_cmd(int fd, uint16_t opcode, const uint8_t *params, uint8_t plen) {
    uint8_t buf[260];
    buf[0] = opcode & 0xFF;
    buf[1] = (opcode >> 8) & 0xFF;
    buf[2] = plen;
    if (plen && params) memcpy(buf + 3, params, plen);

    struct usbdevfs_ctrltransfer ctrl = {0};
    ctrl.bRequestType = 0x20;
    ctrl.bRequest = 0x00;
    ctrl.wValue = 0x0000;
    ctrl.wIndex = 0x0000;
    ctrl.wLength = 3 + plen;
    ctrl.timeout = 2000;
    ctrl.data = buf;
    return ioctl(fd, USBDEVFS_CONTROL, &ctrl);
}

static int read_hci_evt(int fd, uint8_t *buf, size_t maxlen, int timeout_ms) {
    struct usbdevfs_urb urb;
    memset(&urb, 0, sizeof(urb));
    urb.type = USBDEVFS_URB_TYPE_INTERRUPT;
    urb.endpoint = 0x81;
    urb.buffer = buf;
    urb.buffer_length = maxlen;
    urb.usercontext = (void*)0x1234;
    if (ioctl(fd, USBDEVFS_SUBMITURB, &urb) < 0) return -1;

    int elapsed = 0;
    struct usbdevfs_urb *reaped = NULL;
    while (elapsed < timeout_ms) {
        if (ioctl(fd, USBDEVFS_REAPURBNDELAY, &reaped) == 0) {
            return reaped->actual_length;
        }
        if (errno != EAGAIN) {
            ioctl(fd, USBDEVFS_DISCARDURB, &urb);
            return -1;
        }
        usleep(2000);
        elapsed += 2;
    }
    ioctl(fd, USBDEVFS_DISCARDURB, &urb);
    ioctl(fd, USBDEVFS_REAPURB, &reaped);
    return 0;
}

static int cmd_and_wait(int fd, uint16_t opcode, const uint8_t *params, uint8_t plen, uint8_t *out, int outlen) {
    if (send_hci_cmd(fd, opcode, params, plen) < 0) return -1;
    for (int tries = 0; tries < 20; tries++) {
        int n = read_hci_evt(fd, out, outlen, 1000);
        if (n <= 0) continue;
        if (out[0] == 0x0E && n >= 6) {
            uint16_t resp_op = out[3] | (out[4] << 8);
            if (resp_op == opcode) return n;
        }
    }
    return -1;
}

static uint8_t* read_file_all(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    uint8_t *buf = malloc(sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

int main(void) {
    char devpath[128];
    if (find_usb_device(0x2357, 0x0604, devpath, sizeof(devpath)) < 0) {
        printf("UB500 Plus not found!\n");
        return 1;
    }
    int fd = open(devpath, O_RDWR);
    if (fd < 0) { perror("open"); return 1; }
    int iface = 0;
    if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0) { perror("claim"); close(fd); return 1; }

    uint8_t evt[260];
    int n = cmd_and_wait(fd, 0x1001, NULL, 0, evt, sizeof(evt));
    if (n < 14 || evt[5] != 0) { printf("Read local version failed\n"); return 1; }
    uint16_t hci_rev = rd_le16(evt + 7);
    uint16_t lmp_subver = rd_le16(evt + 12);
    printf("Before FW: HCI_Ver=0x%02X HCI_Rev=0x%04X LMP_Ver=0x%02X LMP_Subver=0x%04X\n",
           evt[6], hci_rev, evt[9], lmp_subver);

    if (lmp_subver == 0x8761 && hci_rev == 0x000B) {
        n = cmd_and_wait(fd, 0xFC6D, NULL, 0, evt, sizeof(evt));
        if (n < 7 || evt[5] != 0) { printf("Read ROM version failed\n"); return 1; }
        uint8_t rom_ver = evt[6];
        printf("ROM version: %u (looking for chip_id=%u)\n", rom_ver, rom_ver + 1);

        size_t fw_len = 0, cfg_len = 0;
        uint8_t *fw = read_file_all("/data/local/tmp/rtl8761bu_fw.bin", &fw_len);
        uint8_t *cfg = read_file_all("/data/local/tmp/rtl8761bu_config.bin", &cfg_len);
        if (!fw || fw_len < 16 || memcmp(fw, "Realtech", 8) != 0) {
            printf("Invalid firmware file!\n");
            return 1;
        }
        uint32_t fw_ver = rd_le32(fw + 8);
        uint16_t num_patches = rd_le16(fw + 12);
        printf("FW version=0x%08X num_patches=%u\n", fw_ver, num_patches);

        const uint8_t *chip_ids = fw + 14;
        const uint8_t *patch_lens = chip_ids + 2 * num_patches;
        const uint8_t *patch_offs = patch_lens + 2 * num_patches;

        uint16_t patch_len = 0;
        uint32_t patch_off = 0;
        for (int i = 0; i < num_patches; i++) {
            uint16_t cid = rd_le16(chip_ids + 2 * i);
            uint16_t plen = rd_le16(patch_lens + 2 * i);
            uint32_t poff = rd_le32(patch_offs + 4 * i);
            printf("  patch[%d]: chip_id=%u len=%u off=%u\n", i, cid, plen, poff);
            if (cid == rom_ver + 1) {
                patch_len = plen;
                patch_off = poff;
            }
        }
        if (patch_len == 0 || patch_off + patch_len > fw_len) {
            printf("Matching patch not found!\n");
            return 1;
        }

        size_t total_len = patch_len + cfg_len;
        uint8_t *payload = malloc(total_len);
        memcpy(payload, fw + patch_off, patch_len);
        // Append fw_ver at last 4 bytes of patch (per Linux btrtl.c)
        payload[patch_len - 4] = fw_ver & 0xFF;
        payload[patch_len - 3] = (fw_ver >> 8) & 0xFF;
        payload[patch_len - 2] = (fw_ver >> 16) & 0xFF;
        payload[patch_len - 1] = (fw_ver >> 24) & 0xFF;
        if (cfg && cfg_len > 0) memcpy(payload + patch_len, cfg, cfg_len);

        const size_t FRAG = 252;
        size_t num_frags = (total_len + FRAG - 1) / FRAG;
        printf("Downloading %zu bytes in %zu fragments...\n", total_len, num_frags);

        for (size_t i = 0; i < num_frags; i++) {
            size_t off = i * FRAG;
            size_t chunk = total_len - off;
            if (chunk > FRAG) chunk = FRAG;

            uint8_t idx = (uint8_t)(i & 0x7F);
            if (i > 0 && idx == 0) idx = 1; // Realtek skips 0 after wrap? Actually btrtl uses (i & 0x7F) except last |= 0x80
            // Wait: Linux btrtl.c uses: if (i == num_frags - 1) idx |= 0x80; and index = i % 0x80 (or wraps 0x7f->1? Let's check: in btrtl.c: j = i & 0x7f; if (i == frag_num - 1) j |= 0x80; -- wait if i >= 0x80, Realtek uses 1..0x7f! Let's check num_frags first)
            if (i >= 0x80) idx = (uint8_t)(((i - 0x80) % 0x7F) + 1);
            if (i == num_frags - 1) idx |= 0x80;

            uint8_t cmd[255];
            cmd[0] = idx;
            memcpy(cmd + 1, payload + off, chunk);

            n = cmd_and_wait(fd, 0xFC20, cmd, (uint8_t)(chunk + 1), evt, sizeof(evt));
            if (n < 6 || evt[5] != 0) {
                printf("Download failed at frag %zu (idx=0x%02X) n=%d status=0x%02X\n",
                       i, idx, n, n >= 6 ? evt[5] : 0xFF);
                return 1;
            }
        }
        printf("Firmware download SUCCESS!\n");
        free(payload); free(fw); free(cfg);
        usleep(200000);
    } else {
        printf("Firmware already loaded!\n");
    }

    // Reset & check new version
    n = cmd_and_wait(fd, 0x0C03, NULL, 0, evt, sizeof(evt));
    printf("HCI_Reset status: %d (0x%02X)\n", n, n >= 6 ? evt[5] : 0xFF);

    n = cmd_and_wait(fd, 0x1001, NULL, 0, evt, sizeof(evt));
    if (n >= 14 && evt[5] == 0) {
        printf("After FW:  HCI_Ver=0x%02X HCI_Rev=0x%04X LMP_Ver=0x%02X LMP_Subver=0x%04X\n",
               evt[6], rd_le16(evt + 7), evt[9], rd_le16(evt + 12));
    }

    ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
    close(fd);
    return 0;
}
