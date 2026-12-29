/*
 * fpvos_osd_test.c — an OSD screen on its way into DJI's overlay: the socket between fpvos_view and the preload, and
 * the events for DisplayPortProcess, taken by a stand-in with the rules of the stock one (fw 01.00.1600).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "displayport_feed.h"
#include "fpvos_osd_link.h"

/* ---- DisplayPortProcess: what the disassembly shows ---- */
static struct {
    uint8_t cell[20][53], page[20][53], shown[20][53], shown_page[20][53];
    uint32_t last_seq;
    int open, cleared, draws, errors;
} D;

static int process(void *client, void *event) {
    (void)client;
    const uint8_t *e = event;
    uint16_t seq;
    uint32_t len;
    memcpy(&seq, e + 12, 2);
    memcpy(&len, e + 16, 4);
    const uint8_t *m = e + 20;
    if (!len) { D.errors++; return -1003; }
    if ((uint32_t)seq - D.last_seq >= 2u) D.cleared = 0; /* a gap: nothing until the next clear */
    D.last_seq = seq;
    switch (m[0]) {
    case 0: D.open = 1; break;
    case 1: D.open = 0; break;
    case 2:
        memset(D.cell, 0, sizeof D.cell);
        memset(D.page, 0, sizeof D.page);
        D.cleared = 1;
        break;
    case 3: {
        if (!D.cleared) break;
        if (len < 4) { D.errors++; break; }
        uint32_t n = len - 4 < 32 ? len - 4 : 32;
        if (len - 4 > 32) D.errors++;
        for (uint32_t i = 0; i < n; i++) {
            if (m[1] >= 20 || m[2] + i >= 53) { D.errors++; break; } /* (the stock one goes on in the next row) */
            D.cell[m[1]][m[2] + i] = m[4 + i];
            D.page[m[1]][m[2] + i] = m[3] & 3;
        }
        break;
    }
    case 4:
        if (!D.cleared) break;
        memcpy(D.shown, D.cell, sizeof D.cell);
        memcpy(D.shown_page, D.page, sizeof D.page);
        D.draws++;
        break;
    default: D.errors++;
    }
    return 0;
}

static void check(const uint8_t cell[20][53], const uint8_t page[20][53]) {
    for (int r = 0; r < 20; r++)
        for (int c = 0; c < 53; c++) {
            const int blank = cell[r][c] == 0 || cell[r][c] == ' ';
            assert(D.shown[r][c] == (blank ? 0 : cell[r][c]));
            if (!blank) assert(D.shown_page[r][c] == page[r][c]);
        }
}

static void test_feed(void) {
    static uint8_t cell[20][53], page[20][53];
    D.last_seq = 40000; /* an O4 air unit was there before */
    memset(cell, 'X', sizeof cell); /* full rows: longer than one write, and the last cell of all */
    dp_screen(process, cell, page);
    assert(D.open && D.draws == 1);
    check(cell, page);

    srand(1);
    for (int k = 0; k < 200; k++) {
        for (int i = 0; i < 20 * 53; i++) {
            (&cell[0][0])[i] = rand() % 3 ? (uint8_t)rand() : 0;
            (&page[0][0])[i] = rand() % 8 ? 0 : (uint8_t)(rand() & 3);
        }
        dp_screen(process, cell, page);
        assert(D.draws == k + 2);
        check(cell, page);
    }
    dp_command(process, DP_RELEASE);
    assert(!D.open && D.errors == 0);
}

static int bound(const char *path) {
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    int s = socket(AF_UNIX, SOCK_DGRAM, 0);
    assert(s >= 0 && bind(s, (struct sockaddr *)&a, sizeof a) == 0);
    return s;
}

static ssize_t take(int s, fpvos_osd_msg *m) { return recv(s, m, sizeof *m, MSG_DONTWAIT); }

static void test_link(void) {
    char root[] = "/tmp/fpvos_osd_XXXXXX", dir[64], path[80];
    assert(mkdtemp(root));
    snprintf(dir, sizeof dir, "%s/fpvos", root);
    snprintf(path, sizeof path, "%s/" TG_OSD_UI_SOCKET_FILE, dir);
    assert(mkdir(dir, 0700) == 0);

    static fpvos_osd_link l;
    static fpvos_osd_msg m;
    static ar8030_osd_screen s;
    s.cell[2][5] = 'F';
    s.attr[2][5] = 0x42; /* blinking, page 2 */
    assert(fpvos_osd_link_open(&l, root) == 0);
    fpvos_osd_link_screen(&l, &s);           /* nobody there */
    assert(fpvos_osd_link_say(&l, 3, 200) == 0);
    assert(fpvos_osd_link_tick(&l, 3192, 80) == 0);

    int in = bound(path);
    assert(fpvos_osd_link_tick(&l, 3192, 80) == 0);    /* there, but had no screen */
    assert(take(in, &m) < 0);
    assert(fpvos_osd_link_say(&l, 3, 200) == 1);       /* a message goes without */
    assert(take(in, &m) == (ssize_t)FPVOS_OSD_HEADER && m.type == FPVOS_OSD_SAY && m.kbps == 3 && m.quality == 200);
    fpvos_osd_link_screen(&l, &s);
    assert(take(in, &m) == (ssize_t)sizeof m && m.magic == FPVOS_OSD_MAGIC && m.type == FPVOS_OSD_SCREEN);
    assert(m.cell[2][5] == 'F' && m.page[2][5] == 2);
    fpvos_osd_link_screen(&l, &s);           /* the same again */
    assert(take(in, &m) < 0);
    s.cell[2][6] = 'P';
    fpvos_osd_link_screen(&l, &s);
    assert(take(in, &m) == (ssize_t)sizeof m && m.cell[2][6] == 'P');
    assert(fpvos_osd_link_tick(&l, 3192, 80) == 1);
    assert(take(in, &m) == (ssize_t)FPVOS_OSD_HEADER && m.type == FPVOS_OSD_ALIVE);
    assert(m.kbps == 3192 && m.quality == 80);

    close(in);                               /* the UI restarts */
    unlink(path);
    assert(fpvos_osd_link_tick(&l, 3192, 80) == 0);
    in = bound(path);
    fpvos_osd_link_screen(&l, &s);           /* the same screen, but new to this one */
    assert(take(in, &m) == (ssize_t)sizeof m && fpvos_osd_link_tick(&l, 3192, 80) == 1);
    assert(take(in, &m) == (ssize_t)FPVOS_OSD_HEADER);
    fpvos_osd_link_close(&l);
    assert(take(in, &m) == (ssize_t)FPVOS_OSD_HEADER && m.type == FPVOS_OSD_BYE);
    close(in);
    unlink(path);
    rmdir(dir);
    rmdir(root);
}

/* the air unit's info message, whole and cut over two packets */
static void test_info(void) {
    static ar8030_osd_parser p;
    static const char text[] = "model=BETAFPV P1 Air\nmodes=1920x1080@60,1280x720@90\n";
    uint8_t m[7 + sizeof text - 1] = { 0xfe, 0xa5, 0, 0, (uint8_t)((sizeof text - 1) << 4), (uint8_t)((sizeof text - 1) >> 4), 0x50 };
    memcpy(m + 7, text, sizeof text - 1);
    ar8030_osd_init(&p);
    (void)ar8030_osd_push(&p, m, sizeof m);
    assert(p.air.models == 1 && !strcmp(p.air.model, "BETAFPV P1 Air"));
    assert(!strcmp(p.air.modes, "1920x1080@60,1280x720@90"));
    ar8030_osd_init(&p);
    (void)ar8030_osd_push(&p, m, 20u);
    assert(!p.air.modes[0]);
    (void)ar8030_osd_push(&p, m + 20, sizeof m - 20);
    assert(!strcmp(p.air.modes, "1920x1080@60,1280x720@90"));
    ar8030_osd_init(&p); /* the rest never came: the next message is read as usual */
    (void)ar8030_osd_push(&p, m, 20u);
    (void)ar8030_osd_push(&p, m, sizeof m);
    assert(!strcmp(p.air.modes, "1920x1080@60,1280x720@90"));
}

/* the flight controller's answers, MSP v1 in one packet of the air unit's MSP stream */
static void fc_say(ar8030_osd_parser *p, uint8_t func, const uint8_t *d, uint8_t n) {
    uint8_t m[7 + 6 + 64 + 5] = { 0xfe, 0xa5, 0, 0, 0, 0, 2, '$', 'M', '>' };
    const size_t len = 7u + n; /* the type byte counts */
    assert(n <= 64);
    m[4] = (uint8_t)(len << 4), m[5] = (uint8_t)(len >> 4);
    m[10] = n, m[11] = func;
    memcpy(m + 12, d, n);
    uint8_t sum = n ^ func;
    for (int i = 0; i < n; i++) sum ^= d[i];
    m[12 + n] = sum;
    (void)ar8030_osd_push(p, m, 18u + n);
}

static void test_fc(void) {
    static ar8030_osd_parser p;
    ar8030_osd_init(&p);
    const uint8_t batt[11] = { 4, 0, 0, 154, 0, 0, 0xfe, 0x01, 0, 0x04, 0x06 }; /* 5.10 A, 15.40 V */
    fc_say(&p, 130, batt, sizeof batt);
    assert(p.fc.heard == AR8030_FC_BATT && p.fc.cells == 4 && p.fc.pack_mv == 15400 && p.fc.amps_ca == 510);

    const uint8_t boxes[3] = { 0, 1, 2 }; /* ARM, ANGLE, HORIZON */
    uint8_t status[11] = { 0 };
    fc_say(&p, 119, boxes, sizeof boxes);
    status[6] = 1;
    fc_say(&p, 101, status, sizeof status);
    assert(p.fc.armed == 1 && strcmp(p.fc.mode, "ACRO") == 0);
    status[6] = 2;
    fc_say(&p, 101, status, sizeof status);
    assert(p.fc.armed == 0 && strcmp(p.fc.mode, "ANGL") == 0);

    const uint8_t home[5] = { 171, 0, 0, 0, 1 }, alt[6] = { 0xb0, 0x04, 0, 0, 0, 0 };
    fc_say(&p, 107, home, sizeof home);
    fc_say(&p, 109, alt, sizeof alt);
    assert(p.fc.dist_m == 171 && p.fc.alt_dm == 120);
    assert(p.fc.heard == (AR8030_FC_BATT | AR8030_FC_MODE | AR8030_FC_HOME | AR8030_FC_ALT));
}

/* As the air unit sends the flight controller's bytes: at most 172 a message, after the type byte, which the length
 * counts; then a 0 and the checksum. A message of the flight controller's runs on into the next one. */
static void air_say(ar8030_osd_parser *p, const uint8_t *d, size_t n) {
    for (size_t at = 0; at < n;) {
        uint8_t m[7 + 172 + 5] = { 0xfe, 0xa5, 0, 0, 0, 0, 2 };
        const size_t k = n - at < 172u ? n - at : 172u, len = k + 1u;
        m[4] = (uint8_t)(len << 4), m[5] = (uint8_t)(len >> 4);
        memcpy(m + 7, d + at, k);
        memset(m + 8 + k, 0x5a, 4);
        (void)ar8030_osd_push(p, m, 11u + len);
        at += k;
    }
}

static uint8_t dvb_s2(const uint8_t *d, size_t n) {
    uint8_t c = 0;
    while (n--) {
        c ^= *d++;
        for (int b = 0; b < 8; b++) c = (uint8_t)(c & 0x80u ? (c << 1) ^ 0xd5 : c << 1);
    }
    return c;
}

/* a screen longer than one message: eighteen full rows */
static void test_long_screen(void) {
    static ar8030_osd_parser p;
    static uint8_t m[8 + 3 + 18 * 24 + 1];
    ar8030_osd_init(&p);
    size_t n = 8u;
    m[0] = '$', m[1] = 'X', m[2] = '>', m[3] = 0, m[4] = 182, m[5] = 0;
    m[n++] = 0x35, m[n++] = 1, m[n++] = 0;
    for (int r = 0; r < 18; r++) {
        m[n++] = 24, m[n++] = (uint8_t)r, m[n++] = 3, m[n++] = 0;
        memset(m + n, 'A' + r, 20);
        n += 20;
    }
    m[6] = (uint8_t)(n - 8u), m[7] = (uint8_t)((n - 8u) >> 8);
    m[n] = dvb_s2(m + 3, n - 3u);
    n++;
    for (int i = 0; i < 2; i++) air_say(&p, m, n);
    assert(p.screen.count == 2 && p.bad_screens == 0 && p.bad_other == 0);
    assert(p.screen.cell[0][3] == 'A' && p.screen.cell[17][22] == 'R' && !p.screen.cell[17][23]);
    assert(p.air.serial_bytes == 2u * n);
}

static void say(ar8030_osd_screen *s, int r, int c, const char *text) {
    for (; *text; text++) s->cell[r][c++] = (uint8_t)*text;
}

static void test_figures(void) {
    static ar8030_osd_screen s;
    ar8030_osd_figures f = ar8030_osd_read(&s);
    assert(f.volt_mv == -1 && f.amps_ca == -1 && f.rc_lq == -1);
    say(&s, 1, 2, "3.80\x06");
    say(&s, 2, 2, "7.61\x06");
    say(&s, 3, 3, "1.29\x9a");
    say(&s, 4, 40, "\x7b" "2:100");
    f = ar8030_osd_read(&s);
    assert(f.volt_mv == 7610 && f.amps_ca == 129 && f.rc_lq == 100);
    say(&s, 4, 40, "\x7b" "87   ");
    assert(ar8030_osd_read(&s).rc_lq == 87);
}

int main(void) {
    test_figures();
    test_info();
    test_fc();
    test_long_screen();
    test_feed();
    test_link();
    printf("fpvos_osd_test: ok\n");
    return 0;
}
