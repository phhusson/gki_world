#include <libusb-1.0/libusb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>

static uint32_t crc32_adb(const unsigned char *buf, size_t len)
{
    uint32_t crc = 0xffffffffu;
    for (size_t n = 0; n < len; n++) {
        crc ^= buf[n];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)-(int)(crc & 1u));
    }
    return crc ^ 0xffffffffu;
}

static libusb_device_handle *h;
static unsigned char txbuf[8192];

static int send_pkt(uint32_t cmd, uint32_t a0, uint32_t a1, const void *payload, size_t plen)
{
    uint32_t *hdr = (uint32_t*)txbuf;
    hdr[0] = cmd; hdr[1] = a0; hdr[2] = a1; hdr[3] = plen;
    hdr[4] = crc32_adb(payload, plen); hdr[5] = cmd ^ 0xffffffffu;
    if (plen) memcpy(txbuf + 24, payload, plen);
    int tr = 0;
    int rc = libusb_bulk_transfer(h, 0x01, txbuf, 24 + plen, &tr, 5000);
    fprintf(stderr, "send cmd=%08x len=%zu rc=%d tr=%d\n", cmd, plen, rc, tr);
    return rc;
}

/* read one adb packet; returns 0 ok, prints payload as text */
static int recv_pkt(void)
{
    unsigned char buf[8192];
    int tr = 0;
    int rc = libusb_bulk_transfer(h, 0x81, buf, sizeof(buf), &tr, 5000);
    fprintf(stderr, "recv rc=%d tr=%d\n", rc, tr);
    if (rc < 0 || tr < 24) return -1;
    uint32_t *hdr = (uint32_t*)buf;
    fprintf(stderr, " pkt cmd=%08x a0=%u a1=%u len=%u crc=%08x magic=%08x\n",
            hdr[0], hdr[1], hdr[2], hdr[3], hdr[4], hdr[5]);
    if (hdr[3] && tr >= 24) {
        size_t got = tr - 24;
        while (got < hdr[3]) {
            int tr2 = 0;
            rc = libusb_bulk_transfer(h, 0x81, buf + tr, sizeof(buf) - tr, &tr2, 5000);
            if (rc < 0) break;
            tr += tr2; got = tr - 24;
        }
        fprintf(stderr, " payload: %.*s\n", (int)hdr[3], buf + 24);
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *img = argc > 1 ? argv[1] : ".bootloader/build-ktouch-i9/boot-linux.img";
    char cmdline[512];
    snprintf(cmdline, sizeof(cmdline),
             "global/harness/2ndstage/host/gkiw-fastboot --serial b265a557786d42b82b5ff631e8a84c88 boot %s >/dev/null 2>&1", img);
    int rc = system(cmdline);
    fprintf(stderr, "boot rc=%d\n", rc);

    libusb_init(NULL);
    libusb_device **list = NULL;
    libusb_device *dev = NULL;
    for (int tries = 0; tries < 200 && !dev; tries++) {
        ssize_t n = libusb_get_device_list(NULL, &list);
        for (ssize_t i = 0; i < n; i++) {
            struct libusb_device_descriptor d;
            libusb_get_device_descriptor(list[i], &d);
            if (d.idVendor == 0x18d1 && d.idProduct == 0x4ee7) { dev = list[i]; break; }
        }
        if (!dev) { if (list) libusb_free_device_list(list, 0); list = NULL; usleep(100000); }
    }
    if (!dev) { fprintf(stderr, "device not found\n"); return 2; }
    rc = libusb_open(dev, &h);
    if (rc < 0) { fprintf(stderr, "open %d\n", rc); return 3; }
    libusb_set_configuration(h, 1);
    rc = libusb_claim_interface(h, 0);
    fprintf(stderr, "claim rc=%d\n", rc);
    if (rc < 0) return 4;

    const char *payload = "host::features=probe\n";
    /* CNXN: may need two sends (musb restart race on first) */
    for (int k = 0; k < 2; k++) {
        if (send_pkt(0x4e584e43u, 0x01000000u, 262144u, payload, strlen(payload)) < 0) break;
        usleep(300000);
    }
    if (recv_pkt() < 0) { fprintf(stderr, "no CNXN resp\n"); return 5; }

    /* OPEN shell */
    const char *svc = "shell:";
    if (send_pkt(0x4e45504fu /* OPEN */, 1, 0, svc, strlen(svc) + 1) < 0) return 6;
    if (recv_pkt() < 0) { fprintf(stderr, "no OPEN resp\n"); return 7; }

    /* WRTE echo command */
    const char *w = "echo GOTSHELL; uptime\n";
    if (send_pkt(0x45545257u /* WRTE */, 1, 1, w, strlen(w)) < 0) return 8;
    for (int k = 0; k < 4; k++) {
        if (recv_pkt() < 0) break;
    }
    /* Keep-alive loop: exec-pet + shell echo, until killed by timeout */
    for (int iter = 0; iter < 12; iter++) {
        const char *svc2 = "exec:/bin/pet-wdt";
        if (send_pkt(0x4e45504fu, 2, 0, svc2, strlen(svc2) + 1) < 0) break;
        if (recv_pkt() < 0) break;
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "echo ALIVE%d; uptime\n", iter);
        if (send_pkt(0x45545257u, 1, 1, cmd, strlen(cmd)) < 0) break;
        for (int k = 0; k < 3; k++) {
            if (recv_pkt() < 0) break;
        }
        usleep(1000000);
    }
    libusb_release_interface(h, 0);
    libusb_close(h);
    return 0;
}
