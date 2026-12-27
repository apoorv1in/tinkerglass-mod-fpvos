/* The screen's pixel clock, read and logged, never written: media0_pll / 10, found through the device tree. A first look at
 * whether it can be reached on the N3, for locking the screen to the camera. The register layout and the checks are those of
 * view/trim.c of earlynerd/tinkerglass-mod-open-ofdm, from the Analog mod (AGPL-3.0-or-later); nothing here opens for writing.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef FPVOS_PANEL_CLOCK_H
#define FPVOS_PANEL_CLOCK_H

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

#include "tg_fpvos_contract.h"

#define FPVOS_CLOCK_FRACTION_ON (1u << 27)
#define FPVOS_CLOCK_FRACTION    0xffffffu

/* Big-endian words of a device tree property */
static inline int fpvos_clock_words(const char *path, uint32_t *w, int n) {
    uint8_t b[32];
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    const ssize_t got = read(fd, b, sizeof b);
    close(fd);
    if (got != n * 4) return -1;
    for (int i = 0; i < n; i++) w[i] = (uint32_t)b[4 * i] << 24 | (uint32_t)b[4 * i + 1] << 16 | (uint32_t)b[4 * i + 2] << 8 | b[4 * i + 3];
    return 0;
}

/* The PLL's rate from its two words, Hz; 0: they are not a running PLL's */
static inline double fpvos_clock_hz(uint32_t a, uint32_t b, uint32_t tcxo) {
    const uint32_t M = a & 0xfffu, N = a >> 12 & 0x3fu, P1 = a >> 18 & 7u, P2 = a >> 21 & 7u;
    if (!(a & FPVOS_CLOCK_FRACTION_ON) || !N || !P1 || !P2) return 0.0;
    return (double)tcxo * (M + (b & FPVOS_CLOCK_FRACTION) / 16777216.0) / N / P1 / P2;
}

static inline void fpvos_panel_clock_log(void) {
    uint32_t reg[2], shift[4], version, rate, tcxo;
    if (fpvos_clock_words(TG_CLOCK_NODE "/reg", reg, 2) || fpvos_clock_words(TG_CLOCK_NODE "/dji,reg-shift", shift, 4) ||
        fpvos_clock_words(TG_CLOCK_NODE "/dji,clk-version", &version, 1) || fpvos_clock_words(TG_CLOCK_NODE "/dji,def-rate", &rate, 1) ||
        fpvos_clock_words(TG_CLOCK_REFERENCE, &tcxo, 1) || version != TG_CLOCK_VERSION || !tcxo || !rate || (reg[0] & 0xfffu) ||
        reg[1] < 16u || reg[1] > 0x10000u || (shift[0] & 3u) || shift[0] > reg[1] - 16u || shift[2] != shift[0] + 8u) {
        printf("join: panel clock: no PLL as expected in the device tree\n");
        return;
    }
    const int fixed = access(TG_CLOCK_NODE "/" TG_CLOCK_FIXED, F_OK) == 0;
    const int fd = open(TG_CLOCK_MEM, O_RDONLY | O_SYNC | O_CLOEXEC);
    void *m = fd < 0 ? MAP_FAILED : mmap(NULL, reg[1], PROT_READ, MAP_SHARED, fd, (off_t)reg[0]);
    if (fd >= 0) close(fd);
    if (m == MAP_FAILED) {
        perror("join: panel clock: " TG_CLOCK_MEM);
        return;
    }
    const volatile uint32_t *r = (const volatile uint32_t *)(const void *)((const uint8_t *)m + shift[0]);
    const uint32_t a = r[0], b = r[2];
    munmap(m, reg[1]);
    printf("join: panel clock: PLL words %08x %08x = %.0f Hz, device tree %u Hz (%+.1f ppm), rate %s\n", a, b, fpvos_clock_hz(a, b, tcxo), rate,
           (fpvos_clock_hz(a, b, tcxo) / rate - 1.0) * 1e6, fixed ? "left alone by the kernel" : "not marked as fixed");
}

#endif
