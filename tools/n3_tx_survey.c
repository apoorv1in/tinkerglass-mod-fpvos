/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Goggles N3: watch DJI's own transmitter while the stock radio firmware is linked to an O4 air unit (docs/n3-tx.md).
 *
 * UNUSABLE FOR THAT AS IT STANDS, never run: loading the hook it needs stops DJI's radio service and resets the radio,
 * so there is no link to watch. Do not restart the service beside the hook: it would blank the pairing.
 *
 * Reads only. The one transport here sends CMD_PING and CMD_READ to the radio hook already running (OpenOFDM's
 * radio_hook.bin: USB 2ca3:1020, interface 10); it has no write request at all, so no register, and nothing on an RF
 * serial bus, is ever written. It does not load the hook. The RF chips' own registers are therefore not read (a read
 * needs a bank select on a bus DJI is using): chip, gain and pins are taken from the programs DJI leaves in the
 * sequencer's RAM.
 *
 * Not part of any build (mod.json names its sources). By hand, from the repository:
 *   $NDK/toolchains/llvm/prebuilt/windows-x86_64/bin/aarch64-linux-android30-clang -O2 -std=gnu11 -Wall -Wextra \
 *       -static -o n3_tx_survey tools/n3_tx_survey.c
 *   adb push n3_tx_survey /data/local/tmp/ && adb shell /data/local/tmp/n3_tx_survey [seconds] > n3_tx_survey.txt
 * The output is a register dump of this unit's radio: keep it out of git.
 */
#include <dirent.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define USB_SYSFS "/sys/bus/usb/devices"
#define USB_NODES "/dev/bus/usb"
#define MAGIC     0x494a444fu
enum { CMD_PING = 1, CMD_READ = 4 };          /* deliberately nothing else */

#define SEQ_RAM    0x5200d000u                /* programs; the SPI words they send are at +0x800 */
#define SEQ_WORDS  1024u
#define SEQ_SPI_AT 512u
#define AFE_GATE   0x480580a0u                /* one TX DAC clock gate per lane */
#define AFE_TXL(n) (0x48059400u + (n) * 0x100u)
#define TXDFE(n)   (0x52081000u + (n) * 0x3000u)   /* lane 2 = 0x52087000 */

static int g_fd = -1, g_in, g_out;

static int bulk(int ep, void *data, unsigned len)
{
    struct usbdevfs_bulktransfer b = { .ep = (unsigned)ep, .len = len, .timeout = 2000, .data = data };
    return ioctl(g_fd, USBDEVFS_BULK, &b);
}

static int request(uint32_t cmd, uint32_t addr, uint32_t len)
{
    uint32_t q[6] = { MAGIC, cmd, addr, len, 0, 0 };
    return bulk(g_out, q, sizeof q) == (int)sizeof q ? 0 : -1;
}

/* len bytes of the radio's memory; never a multiple of 512, after which the N3 adds an empty packet */
static int read_mem(uint32_t addr, void *buf, uint32_t len)
{
    uint8_t *dst = buf;
    for (uint32_t off = 0; off < len;) {
        uint32_t chunk = len - off > 4000u ? 4000u : len - off;
        if (chunk % 512u == 0u) chunk -= 4u;
        uint32_t r[16];                       /* magic, cmd, status, len */
        if (request(CMD_READ, addr + off, chunk) || bulk(g_in, r, sizeof r) != 16 ||
            r[0] != MAGIC || r[1] != CMD_READ || r[3] != chunk) return -1;
        for (uint32_t got = 0; got < chunk;) {
            int n = bulk(g_in, dst + off + got, chunk - got);
            if (n <= 0) return -1;
            got += (uint32_t)n;
        }
        off += chunk;
    }
    return 0;
}

static long sysfs_num(const char *dev, const char *file, int base)
{
    char p[300], b[32];
    snprintf(p, sizeof p, USB_SYSFS "/%s/%s", dev, file);
    int fd = open(p, O_RDONLY);
    ssize_t n = fd >= 0 ? read(fd, b, sizeof b - 1) : -1;
    if (fd >= 0) close(fd);
    if (n <= 0) return -1;
    b[n] = 0;
    return strtol(b, NULL, base);
}

static int open_radio(void)
{
    DIR *dir = opendir(USB_SYSFS);
    struct dirent *e;
    char path[300] = "";
    while (dir && (e = readdir(dir)))
        if (sysfs_num(e->d_name, "idVendor", 16) == 0x2ca3 && sysfs_num(e->d_name, "idProduct", 16) == 0x1020)
            snprintf(path, sizeof path, USB_NODES "/%03ld/%03ld", sysfs_num(e->d_name, "busnum", 10),
                     sysfs_num(e->d_name, "devnum", 10));
    if (dir) closedir(dir);
    if (!path[0] || (g_fd = open(path, O_RDWR)) < 0) return -1;
    uint8_t d[4096];
    ssize_t n = read(g_fd, d, sizeof d);
    int cur = -1;
    for (ssize_t i = 0; i + 2 <= n && d[i] >= 2; i += d[i]) {
        if (d[i + 1] == 4) cur = d[i + 2];
        else if (d[i + 1] == 5 && cur == 10 && (d[i + 3] & 3) == 2) {
            if (d[i + 2] & 0x80) g_in = d[i + 2]; else g_out = d[i + 2];
        }
    }
    unsigned iface = 10;
    if (!g_in || !g_out || ioctl(g_fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0) return -1;
    uint32_t r[16];
    return request(CMD_PING, 0, 0) || bulk(g_in, r, sizeof r) != 16 || r[0] != MAGIC ? -1 : 0;
}

/* The address is in the output before it is read, so a radio that stops answering shows where */
static int dump(const char *what, uint32_t addr, uint32_t words)
{
    static uint32_t w[SEQ_WORDS];
    printf("%s %08x +%u\n", what, addr, words);
    fflush(stdout);
    if (read_mem(addr, w, words * 4u)) { printf("  unread\n"); return -1; }
    for (uint32_t i = 0; i < words; i++)
        printf("%s%08x%s", i % 8u ? " " : "  ", w[i], i % 8u == 7u || i + 1u == words ? "\n" : "");
    return 0;
}

/* The sequencer words the G3 builder (service/ar8030_tx.c) writes, named; the SPI words they point at beside them */
static void explain(const uint32_t *ram)
{
    for (uint32_t i = 0; i < SEQ_SPI_AT; i++) {
        const uint32_t w = ram[i], top = w >> 24;
        if ((top & 0xf0u) == 0x90u) {
            const uint32_t port = (w >> 25) & 3u, cnt = ((w >> 19) & 0x3fu) + 2u, off = w & 0xffffu;
            printf("  [%3u] %08x SPI port %u, %u words at %u:", i, w, port, cnt, off);
            for (uint32_t k = 0; k < cnt && SEQ_SPI_AT + off + k < SEQ_WORDS; k++) printf(" %04x", ram[SEQ_SPI_AT + off + k]);
            printf("\n");
        } else if ((top & 0xf0u) == 0x20u) {
            /* G3 code: 29 = FEM bank 1, 2a (service) and 21 (rxdfe.c) = bank 2, others = one pin */
            printf("  [%3u] %08x GPIO selector %02x, byte %02x\n", i, w, top, (w >> 16) & 0xffu);
        } else if (top == 0x38u || top == 0x30u) {
            printf("  [%3u] %08x %s, lane bits %02x\n", i, w,
                   top == 0x30u ? "TXDFE strobe" : (w & 0x800000u) ? "TX gate" : "RX gate", (w >> 18) & 0x1fu);
        } else if ((top & 0xf0u) == 0xe0u) {
            printf("  [%3u] %08x MIPI RFFE port %u at %u\n", i, w, (w >> 24) & 3u, w & 0xffffu);
        }
    }
}

static int snapshot(void)
{
    static const struct { const char *what; uint32_t at, words; } k[] = {
        { "pad routing", 0x400050d0u, 68 },
        { "gpio",        0x5200c810u, 25 },
        { "seq0 ctrl",   0x52000810u, 4 },
        { "txdfe top",   0x52080010u, 12 },
        { "afe tx gate", AFE_GATE, 4 },
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++)
        if (dump(k[i].what, k[i].at, k[i].words)) return -1;
    uint32_t gate[4];
    if (read_mem(AFE_GATE, gate, sizeof gate)) return -1;
    for (uint32_t lane = 0; lane < 4u; lane++) {
        if (dump("txdfe lane", TXDFE(lane), 32)) return -1;
        /* a lane whose clock is off may not answer at all: read only the ones that are clocked */
        if (!gate[lane]) { printf("afe tx %u: gate off, not read\n", lane); continue; }
        if (dump("afe tx", AFE_TXL(lane), 40)) return -1;
    }
    return 0;
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

int main(int argc, char **argv)
{
    const double secs = argc > 1 ? atof(argv[1]) : 20.0;
    if (open_radio()) {
        fprintf(stderr, "n3_tx_survey: no radio hook answering on 2ca3:1020 interface 10\n");
        return 1;
    }
    if (snapshot()) return 1;
    static uint32_t ram[SEQ_WORDS], seen[64];
    uint32_t nseen = 0, last[8] = { 0 };
    for (const double t0 = now_s(); now_s() - t0 < secs;) {
        uint32_t pins[8];                      /* 0x5200c810.. : the banks the front end hangs on */
        if (read_mem(0x5200c810u, pins, sizeof pins)) return 1;
        if (memcmp(pins, last, sizeof pins)) {
            printf("t=%.4f pins", now_s() - t0);
            for (int i = 0; i < 8; i++) printf(" %08x", pins[i]);
            printf("\n");
            memcpy(last, pins, sizeof pins);
        }
        if (read_mem(SEQ_RAM, ram, sizeof ram)) return 1;
        uint32_t h = 2166136261u, tx = 0;
        for (uint32_t i = 0; i < SEQ_SPI_AT; i++) {
            h = (h ^ ram[i]) * 16777619u;
            tx |= (ram[i] >> 24) == 0x30u || ((ram[i] >> 24) == 0x38u && (ram[i] & 0x800000u));
        }
        uint32_t s = 0;
        while (s < nseen && seen[s] != h) s++;
        if (s < nseen || nseen == 64u) continue;
        seen[nseen++] = h;
        printf("t=%.4f sequencer program %u%s\n", now_s() - t0, nseen, tx ? " (transmits)" : "");
        for (uint32_t i = 0; i < SEQ_WORDS; i++) printf("%08x%s", ram[i], i % 8u == 7u ? "\n" : " ");
        explain(ram);
        if (tx && snapshot()) return 1;        /* lanes and gates as near to the burst as USB allows */
        fflush(stdout);
    }
    printf("end, %u programs\n", nseen);
    return 0;
}
