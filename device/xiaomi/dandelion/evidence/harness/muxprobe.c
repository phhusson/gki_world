/* muxprobe: replace gsm0710muxd on stock for one EFUN test.
 * Opens /dev/ttyC0 raw, AT prelude, SABM establishment (stock
 * order), DLCI1 init, DLCI59 head (gated), DLCI61 SIM cycle,
 * DLCI59 EFUN tail. Logs all DLCI59/61/2 payloads.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int fd = -1;
static unsigned char rxbuf[65536];
static int rxlen = 0;

static unsigned char fcs(const unsigned char *d, int n)
{
    unsigned char crc = 0xFF;
    int i, k;
    for (i = 0; i < n; i++) {
        crc ^= d[i];
        for (k = 0; k < 8; k++)
            crc = (crc & 1) ? (crc >> 1) ^ 0xE0 : crc >> 1;
    }
    return crc ^ 0xFF;
}

static long now_ms(void);

static void wr(const void *buf, int n)
{
    const unsigned char *p = buf;
    long end = now_ms() + 180000;
    while (n > 0) {
        int w = write(fd, p, n);
        if (w > 0) { p += w; n -= w; continue; }
        if (w < 0 && now_ms() < end) {
            usleep(100000);
            continue;
        }
        perror("write");
        exit(1);
    }
}

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

/* read more data; return bytes read or 0 on timeout */
static int fill(int timeout_ms)
{
    long end = now_ms() + timeout_ms;
    while (now_ms() < end) {
        int n = read(fd, rxbuf + rxlen, sizeof(rxbuf) - rxlen);
        if (n > 0) { rxlen += n; return n; }
        if (n < 0 && errno != EAGAIN && errno != EINTR) return -1;
        usleep(20000);
    }
    return 0;
}

static void dump_escaped(const unsigned char *p, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        unsigned char c = p[i];
        if (c >= 32 && c < 127 && c != '\\') putchar(c);
        else if (c == '\r') printf("\\r");
        else if (c == '\n') printf("\\n");
        else printf("\\x%02x", c);
    }
}

/* Parse one GSM0710 basic frame from rxbuf; on success consume it,
 * fill addr/ctrl/payload(alloc'd copy via static buf), return 1.
 * Return 0 if incomplete, -1 on garbage (resync by 1 byte). */
static unsigned char plbuf[8192];
static int parse_frame(int *addr, int *ctrl, int *plen)
{
    int i = 0, j, len, hdrlen;
    while (i < rxlen && rxbuf[i] != 0xF9) i++;
    if (i > 0) { memmove(rxbuf, rxbuf + i, rxlen - i); rxlen -= i; }
    if (rxlen < 6) return 0;
    *addr = (rxbuf[1] >> 2) & 0x3f;
    *ctrl = rxbuf[2];
    if (rxbuf[3] & 1) { len = rxbuf[3] >> 1; hdrlen = 4; }
    else {
        if (rxlen < 7) return 0;
        len = (rxbuf[3] >> 1) | ((rxbuf[4] & 0x7f) << 7);
        hdrlen = 5;
    }
    if (rxlen < hdrlen + len + 2) return 0;
    if (rxbuf[hdrlen + len + 1] != 0xF9) return -1;
    memcpy(plbuf, rxbuf + hdrlen, len);
    *plen = len;
    memmove(rxbuf, rxbuf + hdrlen + len + 2, rxlen - hdrlen - len - 2);
    rxlen -= hdrlen + len + 2;
    (void)j;
    return 1;
}

/* collect payloads for dlci until a final result (OK or ERROR)
 * appears in concatenated payload text, or timeout. Log lines. */
static int wait_final(int dlci, int timeout_ms, const char *tag)
{
    long end = now_ms() + timeout_ms;
    static char acc[16384];
    int acclen = 0;
    acc[0] = 0;
    while (now_ms() < end) {
        int addr, ctrl, plen, r;
        if (fill(200) <= 0 && rxlen == 0) continue;
        while ((r = parse_frame(&addr, &ctrl, &plen)) != 0) {
            if (r < 0) { memmove(rxbuf, rxbuf + 1, --rxlen); continue; }
            if ((ctrl & 0xef) == 0xef || ctrl == 0xef) { /* UIH */
                if (plen > 0 && acclen + plen < (int)sizeof(acc) - 1) {
                    memcpy(acc + acclen, plbuf, plen);
                    acclen += plen; acc[acclen] = 0;
                }
                if (plen > 0) {
                    printf("[d%d] ", addr);
                    dump_escaped(plbuf, plen);
                    printf("\n");
                    fflush(stdout);
                }
            }
        }
        if (strstr(acc, "OK") || strstr(acc, "ERROR")) {
            /* require line-ish final: check suffix-ish presence */
            if (strstr(acc, "\r\nOK\r\n") || strstr(acc, "ERROR") ||
                strstr(acc, "OK\r\n"))
                return 1;
        }
    }
    printf("[%s] TIMEOUT waiting final on dlci%d acc=", tag, dlci);
    dump_escaped((unsigned char *)acc, acclen);
    printf(" rxlen=%d raw=", rxlen);
    {
        int i;
        for (i = 0; i < rxlen && i < 120; i++) printf("%02x", rxbuf[i]);
    }
    printf("\n");
    fflush(stdout);
    return 0;
}

static void send_sabm(int dlci)
{
    unsigned char hdr[4] = { 0xF9, (unsigned char)((dlci << 2) | 3), 0x3F, 0x01 };
    unsigned char tail[2] = { fcs(hdr + 1, 3), 0xF9 };
    wr(hdr, 4);
    usleep(1000);
    wr(tail, 2);
}

static void send_uih(int dlci, const char *cmd)
{
    unsigned char hdr[8];
    int len = strlen(cmd), hl;
    unsigned char fcsbuf[8192];
    hdr[0] = 0xF9;
    hdr[1] = (unsigned char)((dlci << 2) | 3);
    hdr[2] = 0xEF;
    if (len < 128) { hdr[3] = (unsigned char)((len << 1) | 1); hl = 4; }
    else {
        hdr[3] = (unsigned char)(((len & 127) << 1) | 0);
        hdr[4] = (unsigned char)((len >> 7) | 1);
        hl = 5;
    }
    memcpy(fcsbuf, hdr + 1, hl - 1);
    memcpy(fcsbuf + hl - 1, cmd, len);
    /* GSM07.10 FCS covers header only (addr+ctrl+len). */
    unsigned char tail[2] = { fcs(fcsbuf, hl - 1), 0xF9 };
    wr(hdr, hl);
    usleep(500);
    wr(cmd, len);
    usleep(500);
    wr(tail, 2);
}

static void drain_ms(int ms)
{
    long end = now_ms() + ms;
    while (now_ms() < end) {
        int addr, ctrl, plen, r;
        if (fill(100) <= 0 && rxlen == 0) continue;
        while ((r = parse_frame(&addr, &ctrl, &plen)) != 0) {
            if (r < 0) { memmove(rxbuf, rxbuf + 1, --rxlen); continue; }
            if (ctrl == 0x73)
                printf("[UA dlci%d]\n", addr);
            else if (ctrl == 0xEF && plen > 0) {
                printf("[d%d] ", addr);
                dump_escaped(plbuf, plen);
                printf("\n");
            }
            fflush(stdout);
        }
    }
}

static const char *const cmd1[] = {
    "AT+CGDCONT=?\r", "AT+EIAREG=1\r", "AT+ECCAUSE=1\r", "AT+EEPDG=1\r",
    "AT+EIWLPLEN =1\r", "AT+EFD=?\r", "AT+EFD=2,0,50\r", "AT+EFD=2,2,50\r",
    "AT+EFD=2,1,150\r", "AT+EFD=2,3,150\r", "AT+EEPDG=1\r", "AT+EIWLPLEN =1\r",
    "AT+EDALLOW=1\r", "AT+EFD=0\r",
    "AT+EXLCE=2,3000,50,50,14,100,500,1000,5000,100000,1500000,2000000,11,100,500,1000,5000,10000,20000,50000,75000,100000,200000,500000,1\r",
};
static const char *const cmd59head[] = {
    "AT+ES3G?\r", "AT+ESBP=7,\"SBP_T_PLUS_W\"\r",
    "AT+ESBP=7,\"SBP_GEMINI_LG_WG_MODE\"\r", "AT+EPSB?\r", "AT+EGRAT=6\r",
    "AT+ES3G?\r", "ATE0Q0V1\r", "AT+CMEE=1\r", "AT+CMER=1,0,0,2,0\r",
    "AT+EAPVSIM?\r", "AT+EAPVSIM=0\r", "AT+ICCID=1\r", "AT+ESIMS=1\r",
    "AT+ECFGSET=\"disable_sms\", \"0\"\r", "AT+ESIMS\r", "AT+CSCS=\"UCS2\"\r",
    "AT+EGTP=1\r", "AT+EMPPCH=1\r", "AT+ESADM=3\r", "AT+EBOOT=1\r",
    "AT+EDSBP=2\r", "AT+EPOC\r",
};
static const char *const sim61[] = {
    "AT+CPIN?\r", "AT+ETESTSIM?\r", "AT+ESLOTSINFO?\r",
    "AT+ESIMINFO=0\r", "AT+ESIMAPP=1,0\r",
};
static const char *const sabm_order[] = {
    "0", "1", "2", "3", "4", "5", "26", "61", "60", "59", "58", "43",
    "6", "7", "8", "9", "10", "27", "57", "56", "55", "54", "42", "45", "44",
};

int main(void)
{
    struct termios tio;
    int i;

    fd = open("/dev/ttyC0", O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) { perror("open ttyC0"); return 1; }
    tcgetattr(fd, &tio);
    cfmakeraw(&tio);
    tio.c_cflag |= CREAD | CLOCAL;
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 1;
    tcsetattr(fd, TCSANOW, &tio);

    /* Wait for MD AT port readiness (ENODEV until HS2).
     * Keep one fd: reopening resets the vendor AT port. */
    for (i = 0; i < 240; i++) {
        errno = 0;
        if (write(fd, "A", 1) == 1) {
            printf("ttyC0 ready after %d tries\n", i);
            fflush(stdout);
            break;
        }
        if (i % 20 == 0) {
            printf("wait ready try %d errno=%d fd=%d\n", i, errno, fd);
            fflush(stdout);
        }
        usleep(500000);
    }
    drain_ms(300);

    /* AT prelude (muxd writes cmd and CR separately) */
    const char *pre[] = { "AT", "ATZ", "ATE0", "AT+CMUX=0,0,5,512" };
    for (i = 0; i < 4; i++) {
        printf(">> %s\\r\n", pre[i]); fflush(stdout);
        wr(pre[i], strlen(pre[i]));
        usleep(50000);
        wr("\r", 1);
        drain_ms(1200);
    }
    printf("== SABMs\n"); fflush(stdout);
    for (i = 0; sabm_order[i]; i++) {
        send_sabm(atoi(sabm_order[i]));
        usleep(5000);
    }
    drain_ms(2000);

    printf("== DLCI1 init\n"); fflush(stdout);
    for (i = 0; i < (int)(sizeof(cmd1) / sizeof(cmd1[0])); i++) {
        send_uih(1, cmd1[i]);
        usleep(30000);
    }
    drain_ms(800);

    printf("== DLCI59 head\n"); fflush(stdout);
    for (i = 0; i < (int)(sizeof(cmd59head) / sizeof(cmd59head[0])); i++) {
        printf(">>59 %s", cmd59head[i]); fflush(stdout);
        send_uih(59, cmd59head[i]);
        wait_final(59, 4000, cmd59head[i]);
    }

    printf("== DLCI61 SIM cycle\n"); fflush(stdout);
    for (i = 0; i < 25; i++) {
        printf(">>61 %s", sim61[i % 5]); fflush(stdout);
        send_uih(61, sim61[i % 5]);
        wait_final(61, 3000, sim61[i % 5]);
    }

    const char *tail[] = {
        "AT+EFUN=0\r", "AT+ESLOTSINFO=1\r", "AT+EFUN=0,2\r",
        "AT+ERAT=6,4\r", "AT+EFUN=1\r", "AT+EFUN?\r", "AT+EFUN=3\r",
        "AT+EFUN?\r", "AT+CEREG?\r", "AT+CGATT?\r",
    };
    printf("== DLCI59 tail\n"); fflush(stdout);
    for (i = 0; i < (int)(sizeof(tail) / sizeof(tail[0])); i++) {
        printf(">>59 %s", tail[i]); fflush(stdout);
        send_uih(59, tail[i]);
        wait_final(59, 6000, tail[i]);
    }
    drain_ms(3000);
    printf("DONE\n");
    return 0;
}
