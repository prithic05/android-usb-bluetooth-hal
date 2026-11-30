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

static int find_usb_device(uint16_t vid, uint16_t pid, char *devpath, size_t len) {
    DIR *d = opendir("/sys/bus/usb/devices");
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char path[512];
        char vbuf[16] = {0}, pbuf[16] = {0};
        FILE *f;

        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idVendor", de->d_name);
        f = fopen(path, "r");
        if (!f) continue;
        fgets(vbuf, sizeof(vbuf), f);
        fclose(f);

        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idProduct", de->d_name);
        f = fopen(path, "r");
        if (!f) continue;
        fgets(pbuf, sizeof(pbuf), f);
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

static int send_hci_cmd(int fd, uint16_t opcode, const uint8_t *params, uint8_t plen) {
    uint8_t buf[260];
    buf[0] = opcode & 0xFF;
    buf[1] = (opcode >> 8) & 0xFF;
    buf[2] = plen;
    if (plen && params) memcpy(buf + 3, params, plen);

    struct usbdevfs_ctrltransfer ctrl = {0};
    ctrl.bRequestType = 0x20; // Class | Interface | Host-to-Device
    ctrl.bRequest = 0x00;
    ctrl.wValue = 0x0000;
    ctrl.wIndex = 0x0000;
    ctrl.wLength = 3 + plen;
    ctrl.timeout = 2000;
    ctrl.data = buf;

    int ret = ioctl(fd, USBDEVFS_CONTROL, &ctrl);
    if (ret < 0) {
        perror("USBDEVFS_CONTROL");
        return -1;
    }
    return ret;
}

static int read_hci_evt(int fd, uint8_t *buf, size_t maxlen, int timeout_ms) {
    // Use URB submit/reap for Interrupt IN endpoint 0x81
    struct usbdevfs_urb urb;
    memset(&urb, 0, sizeof(urb));
    urb.type = USBDEVFS_URB_TYPE_INTERRUPT;
    urb.endpoint = 0x81;
    urb.buffer = buf;
    urb.buffer_length = maxlen;
    urb.usercontext = (void*)0x1234;

    if (ioctl(fd, USBDEVFS_SUBMITURB, &urb) < 0) {
        perror("USBDEVFS_SUBMITURB");
        return -1;
    }

    int elapsed = 0;
    struct usbdevfs_urb *reaped = NULL;
    while (elapsed < timeout_ms) {
        if (ioctl(fd, USBDEVFS_REAPURBNDELAY, &reaped) == 0) {
            return reaped->actual_length;
        }
        if (errno != EAGAIN) {
            perror("USBDEVFS_REAPURBNDELAY");
            ioctl(fd, USBDEVFS_DISCARDURB, &urb);
            return -1;
        }
        usleep(10000);
        elapsed += 10;
    }
    ioctl(fd, USBDEVFS_DISCARDURB, &urb);
    ioctl(fd, USBDEVFS_REAPURB, &reaped);
    return 0;
}

static void dump_hex(const char *tag, const uint8_t *buf, int len) {
    printf("%s (%d bytes):", tag, len);
    for (int i = 0; i < len; i++) printf(" %02X", buf[i]);
    printf("\n");
}

static int cmd_and_wait(int fd, uint16_t opcode, const uint8_t *params, uint8_t plen, uint8_t *out, int outlen) {
    if (send_hci_cmd(fd, opcode, params, plen) < 0) return -1;
    for (int tries = 0; tries < 10; tries++) {
        int n = read_hci_evt(fd, out, outlen, 1000);
        if (n <= 0) continue;
        dump_hex("EVT", out, n);
        if (out[0] == 0x0E && n >= 6) {
            uint16_t resp_op = out[3] | (out[4] << 8);
            if (resp_op == opcode) return n;
        }
    }
    return -1;
}

int main(void) {
    char devpath[128];
    if (find_usb_device(0x2357, 0x0604, devpath, sizeof(devpath)) < 0) {
        printf("Device 2357:0604 not found!\n");
        return 1;
    }
    printf("Found UB500 Plus at %s\n", devpath);

    int fd = open(devpath, O_RDWR);
    if (fd < 0) {
        perror("open");
        return 1;
    }

    int iface = 0;
    if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0) {
        perror("USBDEVFS_CLAIMINTERFACE");
        close(fd);
        return 1;
    }
    printf("Claimed interface 0!\n");

    uint8_t evt[260];

    printf("\n--- 1. HCI_Read_Local_Version_Information (0x1001) ---\n");
    int n = cmd_and_wait(fd, 0x1001, NULL, 0, evt, sizeof(evt));
    if (n >= 14 && evt[5] == 0x00) {
        uint8_t hci_ver = evt[6];
        uint16_t hci_rev = evt[7] | (evt[8] << 8);
        uint8_t lmp_ver = evt[9];
        uint16_t mfg = evt[10] | (evt[11] << 8);
        uint16_t lmp_subver = evt[12] | (evt[13] << 8);
        printf("HCI Ver: 0x%02X, HCI Rev: 0x%04X, LMP Ver: 0x%02X, Manufacturer: 0x%04X, LMP Subver: 0x%04X\n",
               hci_ver, hci_rev, lmp_ver, mfg, lmp_subver);
    }

    printf("\n--- 2. Realtek HCI_Read_ROM_Version (0xFC6D) ---\n");
    n = cmd_and_wait(fd, 0xFC6D, NULL, 0, evt, sizeof(evt));
    if (n >= 7 && evt[5] == 0x00) {
        printf("Realtek ROM Version: %u (0x%02X)\n", evt[6], evt[6]);
    }

    printf("\n--- 3. Realtek HCI_Read_Chip_Type / 0xFC61 (RTL8761B/C check) ---\n");
    uint8_t p_chip[5] = { 0x10, 0x38, 0x04, 0x28, 0x80 };
    cmd_and_wait(fd, 0xFC61, p_chip, 5, evt, sizeof(evt));

    printf("\n--- 4. HCI_Read_BD_ADDR (0x1009) ---\n");
    n = cmd_and_wait(fd, 0x1009, NULL, 0, evt, sizeof(evt));
    if (n >= 12 && evt[5] == 0x00) {
        printf("BD_ADDR: %02X:%02X:%02X:%02X:%02X:%02X\n",
               evt[11], evt[10], evt[9], evt[8], evt[7], evt[6]);
    }

    printf("\n--- 5. HCI_Read_Buffer_Size (0x1005) ---\n");
    n = cmd_and_wait(fd, 0x1005, NULL, 0, evt, sizeof(evt));
    if (n >= 13 && evt[5] == 0x00) {
        uint16_t acl_len = evt[6] | (evt[7] << 8);
        uint8_t sco_len = evt[8];
        uint16_t acl_num = evt[9] | (evt[10] << 8);
        uint16_t sco_num = evt[11] | (evt[12] << 8);
        printf("ACL MTU: %u, ACL Pkts: %u, SCO MTU: %u, SCO Pkts: %u\n",
               acl_len, acl_num, sco_len, sco_num);
    }

    ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
    close(fd);
    return 0;
}
