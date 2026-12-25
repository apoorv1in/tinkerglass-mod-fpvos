/*
 * The in-flight menu: what is listed for an air unit, and what the buttons send.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "fpvos_menu.h"

static ar8030_osd_parser p;
static fpvos_menu m;
static fpvos_menu_world w;
static const uint8_t channels[] = { 1, 2, 11 };
static const uint16_t mhz[] = { 5180, 5200, 5745 };

/* a message as the air unit frames it; the CRC is not read */
static void message(uint8_t type, const uint8_t *payload, size_t n) {
    static uint8_t b[600];
    memset(b, 0, sizeof b);
    b[0] = 0xfe, b[1] = 0xa5;
    b[4] = (uint8_t)((n + 1u) << 4), b[5] = (uint8_t)((n + 1u) >> 4);
    b[6] = type;
    memcpy(b + 7, payload, n);
    (void)ar8030_osd_push(&p, b, 7u + n + 5u);
}

static void p1(void) {
    static const char info[] = "model=BETAFPV P1 Air\nver=1.2\nmodes=1920x1080@60,1920x1080@120,1856x1044@120,1280x720@60\n"
                               "4x3=960x720@60\ncam_ctrl=rotate,ev,wb,wb_lock,sat,contrast,sharpness,3dnr\nmaxexp=1\nstrips=1/4\n"
                               "fov=1920x1080@60:100,1920x1080@120:73\n";
    static const uint8_t version[20] = { 'K', 'A', 2, AR8030_FEAT_PWR_LEVELS };
    uint8_t set[60] = { 0 };
    uint8_t *body = set; /* after the command byte */
    body[13] = 0, body[14] = 0;
    body[17] = 1920 & 0xff, body[18] = 1920 >> 8, body[19] = 1080 & 0xff, body[20] = 1080 >> 8, body[21] = 60;
    body[35] = 4;
    message(0x50u, (const uint8_t *)info, sizeof info - 1u);
    message(4u, version, sizeof version);
    message(3u, set, sizeof set);
    p.air.power = 25;
    p.air.low_setting = 0;
}

static void start(void) {
    ar8030_osd_init(&p);
    fpvos_menu_init(&m);
    memset(&w, 0, sizeof w);
    w.air = &p.air;
    w.channels = channels, w.mhz = mhz, w.channel_count = 3;
    w.channel = 1;
}

static const fpvos_menu_row *find(int tab, const char *name) {
    static fpvos_menu_row rows[FPVOS_MENU_ROWS];
    const int n = fpvos_menu_rows(&m, &w, tab, rows);
    for (int i = 0; i < n; i++)
        if (!strcmp(rows[i].name, name)) return &rows[i];
    return NULL;
}

static void key(fpvos_btn k, int times) {
    while (times--) fpvos_menu_key(&m, &w, k);
}

/* from closed to the named row of the air unit's side, in a tab so many to the right */
static void go(int right, const char *name) {
    m.stage = FPVOS_MENU_CLOSED;
    m.side = 1;
    m.tab[1] = w.linked ? FPVOS_TAB_VIDEO : FPVOS_TAB_RADIO;
    key(FPVOS_KEY_OK, 2);
    key(FPVOS_KEY_RIGHT, right);
    fpvos_menu_row rows[FPVOS_MENU_ROWS];
    const int n = fpvos_menu_rows(&m, &w, m.tab[1], rows);
    for (int i = 0; i < n; i++) {
        if (!strcmp(rows[m.row].name, name)) return;
        key(FPVOS_KEY_DOWN, 1);
    }
    assert(!"no such row");
}

static fpvos_menu_act take_send(void) {
    fpvos_menu_act a;
    while (fpvos_menu_take(&m, &a))
        if (a.type != FPVOS_ACT_SAVE) return a;
    assert(!"nothing to send");
    return a;
}

static void test_unlinked(void) {
    start();
    w.can_send = 1;
    int tabs[4];
    assert(fpvos_menu_tabs(&m, &w, 1, tabs) == 2 && tabs[0] == FPVOS_TAB_RADIO);
    assert(find(FPVOS_TAB_RADIO, "Bind")->action);
    assert(!find(FPVOS_TAB_RADIO, "TX Power"));
    go(0, "Bind");
    key(FPVOS_KEY_OK, 1);
    assert(take_send().type == FPVOS_ACT_BIND);
    w.can_send = 0;
    assert(find(FPVOS_TAB_RADIO, "Bind")->disabled);
}

static void test_rows(void) {
    start();
    w.linked = w.can_send = 1;
    assert(find(FPVOS_TAB_VIDEO, "Video Mode")->disabled);
    assert(!find(FPVOS_TAB_VIDEO, "Strips"));
    p1();
    assert(p.air.have_info && p.air.have_settings && p.air.strips == 4);
    assert(!strcmp(find(FPVOS_TAB_VIDEO, "Video Mode")->value, "1080p60"));
    assert(!strcmp(find(FPVOS_TAB_VIDEO, "Field of View")->value, "100%"));
    assert(!find(FPVOS_TAB_VIDEO, "Scene"));              /* the P1 has none */
    assert(find(FPVOS_TAB_VIDEO, "Focus Mode")->disabled); /* not listed */
    assert(find(FPVOS_TAB_VIDEO, "EV")->editable);
    assert(find(FPVOS_TAB_VIDEO, "Aspect Ratio") && find(FPVOS_TAB_VIDEO, "Strips") && find(FPVOS_TAB_VIDEO, "Max Exposure"));
    assert(!find(FPVOS_TAB_VIDEO, "Anti-Flicker"));
    assert(!strcmp(find(FPVOS_TAB_VIDEO, "3D DNR")->value, "High"));

    fpvos_menu_choices c;
    fpvos_menu_list(&m, &w, FPVOS_SET_MODE, &c);
    assert(c.n == 4 && !strcmp(c.label[0], "1080p120") && !strcmp(c.label[1], "1080p100") && !strcmp(c.label[2], "1080p60") &&
           !strcmp(c.label[3], "720p60") && c.current == 2);
    fpvos_menu_list(&m, &w, FPVOS_SET_PWR, &c);
    assert(c.n == 4 && !strcmp(c.label[0], "25mW") && !strcmp(c.label[3], "200mW") && c.current == 0);
    fpvos_menu_list(&m, &w, FPVOS_SET_WB, &c);
    assert(c.n == 33 && c.value[32] == -1);
}

static void test_send(void) {
    start();
    w.linked = w.can_send = 1;
    p1();
    go(0, "Video Mode");
    key(FPVOS_KEY_OK, 1);
    key(FPVOS_KEY_UP, 1);
    key(FPVOS_KEY_OK, 1);
    fpvos_menu_act a = take_send();
    static const uint8_t mode100[6] = { 0, 0x80, 0x07, 0x38, 0x04, 120 };
    assert(a.cmd == 0x08u && a.len == 6u && !memcmp(a.data, mode100, 6));

    go(0, "EV");
    key(FPVOS_KEY_OK, 1);
    key(FPVOS_KEY_UP, 1);
    key(FPVOS_KEY_OK, 1);
    a = take_send();
    assert(a.cmd == 0x02u && a.len == 4u && a.data[0] == 0xfd && a.data[3] == 0xff); /* -3 */

    go(1, "TX Power Mode");
    key(FPVOS_KEY_OK, 1);
    key(FPVOS_KEY_DOWN, 1);
    key(FPVOS_KEY_OK, 1);
    a = take_send(); /* 25 mW AUTO goes as 25 */
    assert(a.cmd == 0x22u && a.len == 2u && a.data[0] == 25 && !a.data[1]);
    assert(!strcmp(find(FPVOS_TAB_RADIO, "TX Power Mode")->value, "AUTO"));
    go(1, "TX Power");
    key(FPVOS_KEY_OK, 1);
    key(FPVOS_KEY_DOWN, 1);
    key(FPVOS_KEY_OK, 1);
    a = take_send();
    assert(a.cmd == 0x22u && a.data[0] == 101);

    go(1, "Channel");
    key(FPVOS_KEY_OK, 1);
    key(FPVOS_KEY_UP, 1); /* wraps to the last */
    key(FPVOS_KEY_OK, 1);
    a = take_send();
    assert(a.type == FPVOS_ACT_MOVE && a.channel == 11);

    go(0, "EV"); /* Back while editing sends nothing */
    key(FPVOS_KEY_OK, 1);
    key(FPVOS_KEY_UP, 1);
    key(FPVOS_KEY_BACK, 1);
    assert(!fpvos_menu_take(&m, &a) && m.stage == FPVOS_MENU_BROWSE);
    key(FPVOS_KEY_BACK, 2);
    assert(m.stage == FPVOS_MENU_CLOSED);
    key(FPVOS_KEY_OK, 1);
    w.armed = 1;
    fpvos_menu_tick(&m, &w);
    assert(m.stage == FPVOS_MENU_CLOSED);
}

static void test_kept(void) {
    char text[256];
    start();
    fpvos_menu_load(&m, "theme=2\nev=3\nsaturation=4\nfocus=1\njunk=9\nwidth=x\n");
    assert(m.want[FPVOS_SET_THEME] == 2 && m.want[FPVOS_SET_EV] == 3 && m.want[FPVOS_SET_WIDTH] == FPVOS_MENU_UNSET);
    assert(fpvos_menu_save(&m, text, sizeof text) > 0 && strstr(text, "ev=3\n"));
    assert(fpvos_menu_save(&m, text, 8u) < 0);
    w.linked = w.can_send = 1;
    p1();
    fpvos_menu_tick(&m, &w); /* to the newly linked air unit, what it can do and reports otherwise: not its focus */
    fpvos_menu_act a = take_send();
    assert(a.cmd == 0x02u && a.data[0] == 3);
    assert(take_send().cmd == 0x03u);
    assert(!fpvos_menu_take(&m, &a));
    fpvos_menu_tick(&m, &w);
    assert(!fpvos_menu_take(&m, &a));
}

int main(void) {
    test_unlinked();
    test_rows();
    test_send();
    test_kept();
    printf("fpvos_menu_test: ok\n");
    return 0;
}
