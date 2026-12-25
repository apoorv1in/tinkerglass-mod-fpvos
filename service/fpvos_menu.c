/*
 * fpvos_menu.c — see fpvos_menu.h.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fpvos_menu.h"

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* The air commands that carry a setting */
#define CMD_MODE        0x08u
#define CMD_POWER       0x22u
#define CMD_STANDBY     0x23u

typedef struct {
    int         id;
    const char *name, *key;
    uint8_t     cmd, len;  /* len: bytes of the value; 0: not sent this way */
    uint16_t    cam;       /* the camera setting an air unit must list */
} setting_t;

static const setting_t SETTINGS[] = {
    { FPVOS_SET_HUD, "HUD", "hud", 0, 0, 0 },
    { FPVOS_SET_OSD, "Flight controller OSD", "osd", 0, 0, 0 },
    { FPVOS_SET_THEME, "Theme", "theme", 0, 0, 0 },
    { FPVOS_SET_WIDTH, "Max Bandwidth", "width", 0, 0, 0 },
    { FPVOS_SET_MAX_KBPS, "Max Bitrate", "max_kbps", 0x40u, 4, 0 },
    { FPVOS_SET_STRIPS, "Strips", "strips", 0x44u, 1, 0 },
    { FPVOS_SET_MAX_EXP, "Max Exposure", "max_exp", 0x43u, 4, 0 },
    { FPVOS_SET_ANTIFLICKER, "Anti-Flicker", "antiflicker", 0x45u, 1, 0 },
    { FPVOS_SET_ROTATE, "Rotate", "rotate", 0x06u, 4, AR8030_CAM_ROTATE },
    { FPVOS_SET_SCENE, "Scene", "scene", 0x01u, 4, AR8030_CAM_SCENE },
    { FPVOS_SET_EV, "EV", "ev", 0x02u, 4, AR8030_CAM_EV },
    { FPVOS_SET_WB, "White Balance", "wb", 0x05u, 4, AR8030_CAM_WB },
    { FPVOS_SET_SAT, "Saturation", "saturation", 0x03u, 4, AR8030_CAM_SAT },
    { FPVOS_SET_CONTRAST, "Contrast", "contrast", 0x27u, 4, AR8030_CAM_CONTRAST },
    { FPVOS_SET_SHARP, "Sharpness", "sharpness", 0x04u, 4, AR8030_CAM_SHARPNESS },
    { FPVOS_SET_DNR, "3D DNR", "dnr", 0x1bu, 4, AR8030_CAM_3DNR },
    { FPVOS_SET_FOCUS, "Focus Mode", "focus", 0x0eu, 2, AR8030_CAM_FOCUS },
    { FPVOS_SET_MODE, "Video Mode", "mode", CMD_MODE, 6, 0 },
    { FPVOS_SET_ASPECT, "Aspect Ratio", "", CMD_MODE, 6, 0 },
    { FPVOS_SET_PWR_MODE, "TX Power Mode", "", CMD_POWER, 2, 0 },
    { FPVOS_SET_PWR, "TX Power", "pwr", CMD_POWER, 2, 0 },
    { FPVOS_SET_STANDBY, "Auto Standby", "standby", CMD_STANDBY, 1, 0 },
    { FPVOS_SET_CHANNEL, "Channel", "", 0, 0, 0 },
    { FPVOS_SET_BIND, "Bind", "", 0, 0, 0 },
};

static const char *const R_NO_LINK = "Connect an air unit.";
static const char *const R_NO_REPORT = "Waiting for the air unit's settings.";
static const char *const R_NOT_HERE = "Not on this air unit.";
static const char *const R_NO_TX = "Transmit is off in this build.";
static const char *const R_ONE_MODE = "This air unit has this mode only.";

static const setting_t *setting_of(int id) {
    for (int i = 0; i < COUNT(SETTINGS); i++)
        if (SETTINGS[i].id == id) return &SETTINGS[i];
    return NULL;
}

/* ---- video modes ---- */

typedef struct {
    int w, h, fps;
} mode_t_;

/* 120 pictures a second at 720 and 1080 lines is what stock calls 100 */
static int shown_fps(const mode_t_ *m) { return m->fps == 120 && (m->h == 720 || m->h == 1080) ? 100 : m->fps; }
static int shown_lines(const mode_t_ *m) { return m->h == 1044 ? 1080 : m->h; }
static int listed_fps(const mode_t_ *m) { return m->h == 1044 ? 120 : shown_fps(m); }
static int is_4x3(const mode_t_ *m) { return m->w * 3 == m->h * 4; }
static int32_t mode_value(const mode_t_ *m) { return (int32_t)((uint32_t)m->w << 19 | (uint32_t)m->h << 8 | (uint32_t)m->fps); }
static mode_t_ mode_of(int32_t v) {
    mode_t_ m = { (int)((uint32_t)v >> 19), (int)((uint32_t)v >> 8 & 0x7ffu), (int)(v & 0xff) };
    return m;
}

/* 1920x1044@120 is listed as 1080p120, apart from 1080p100 */
static void mode_label(const mode_t_ *m, char *out, size_t cap) {
    snprintf(out, cap, "%dp%d", shown_lines(m), listed_fps(m));
}

/* Every mode the air unit has: what it lists, else the ones all have plus what its flags add */
static int air_modes(const ar8030_air_report *a, mode_t_ *out, int cap) {
    int n = 0, wide = 0;
    for (const char *s = a->modes; *s && n < cap; ) {
        mode_t_ m;
        if (sscanf(s, "%dx%d@%d", &m.w, &m.h, &m.fps) == 3 && m.w > 0 && m.w < 4096 && m.h > 0 && m.h < 2048 && m.fps > 0 && m.fps < 256) {
            wide |= !is_4x3(&m);
            out[n++] = m;
        }
        const char *comma = strchr(s, ',');
        if (!comma) break;
        s = comma + 1;
    }
    if (wide) return n; /* a list of 4:3 ones only (4x3= alone) adds to the ones all have */
    static const mode_t_ all[] = { { 1280, 720, 60 }, { 1280, 720, 120 }, { 1920, 1080, 60 }, { 1920, 1080, 120 } };
    for (int i = 0; i < COUNT(all) && n < cap; i++) out[n++] = all[i];
    const struct { int has; mode_t_ m; } more[] = {
        { a->features & AR8030_FEAT_864P120, { 1536, 864, 120 } }, { a->flags & AR8030_AIR_864P144, { 1536, 864, 144 } },
        { a->flags & AR8030_AIR_1080P120, { 1856, 1044, 120 } }, { a->flags & AR8030_AIR_720P90, { 1280, 720, 90 } },
        { a->flags & AR8030_AIR_50FPS, { 1280, 720, 50 } }, { a->flags & AR8030_AIR_50FPS, { 1920, 1080, 50 } },
    };
    for (int i = 0; i < COUNT(more) && n < cap; i++)
        if (more[i].has) out[n++] = more[i].m;
    return n;
}

/* 1080 lines first, then fastest first within a size */
static int mode_order(const void *a, const void *b) {
    const mode_t_ *x = a, *y = b;
    if (shown_lines(x) != shown_lines(y)) return shown_lines(y) - shown_lines(x);
    return listed_fps(y) != listed_fps(x) ? listed_fps(y) - listed_fps(x) : y->w - x->w;
}

/* ---- transmit power ---- */

/* AUTO at a level is sent as the level plus one; 25 mW AUTO goes as 25 */
static int pwr_top(int mw) { return mw > 0 && mw % 5 == 1 ? mw - 1 : mw; }
static int pwr_auto(int mw) { return mw > 0 && mw % 5 == 1; }

static int power_offer(const ar8030_air_report *a, const int **out) {
    static const int lite[] = { 25, 100, 101 }, plus[] = { 25, 100, 200, 500, 501 };
    static const int lite_fine[] = { 25, 100, 26, 101 };
    static const int plus_fine[] = { 25, 100, 150, 200, 316, 500, 26, 101, 151, 201, 317, 501 };
    static const int plus_400[] = { 25, 100, 150, 200, 316, 400, 500, 26, 101, 151, 201, 317, 401, 501 };
    static const int p1_fine[] = { 25, 100, 150, 200, 26, 101, 151, 201 };
    const int fine = a->features & AR8030_FEAT_PWR_LEVELS ? (a->flags & AR8030_AIR_PWR400 ? 2 : 1) : 0;
#define OFFER(x) (*out = (x), COUNT(x))
    if (!strcmp(a->model, "BETAFPV P1 Air") && fine) return OFFER(p1_fine);
    if (a->board == 472) return fine >= 2 ? OFFER(plus_400) : fine ? OFFER(plus_fine) : OFFER(plus);
    return fine ? OFFER(lite_fine) : OFFER(lite);
#undef OFFER
}

/* The levels of one mode, lowest first */
static int power_levels(const ar8030_air_report *a, int automatic, int *out) {
    const int *offer;
    const int n = power_offer(a, &offer);
    int k = 0;
    for (int i = 0; i < n; i++)
        if (pwr_auto(offer[i]) == automatic) out[k++] = pwr_top(offer[i]);
    return k;
}

/* The value for a mode at a level; where the mode has not that level, the next one up, else its highest. 0: no such mode. */
static int power_pick(const ar8030_air_report *a, int automatic, int top) {
    int t[16];
    const int n = power_levels(a, automatic, t);
    if (!n) return 0;
    int pick = t[n - 1];
    for (int i = n - 1; i >= 0; i--)
        if (t[i] >= top) pick = t[i];
    return automatic ? pick + 1 : pick;
}

/* The power as set: what was asked, where the report agrees (25 mW AUTO is reported as 25), else what is reported */
static int power_now(const fpvos_menu *m, const ar8030_air_report *a) {
    if (m->want[FPVOS_SET_PWR] == 26 && a->power == 25) return 26;
    return a->power;
}

/* ---- choices ---- */

static void add(fpvos_menu_choices *c, int32_t value, const char *label) {
    if (c->n >= FPVOS_MENU_CHOICES) return;
    c->value[c->n] = value;
    snprintf(c->label[c->n], sizeof c->label[0], "%s", label);
    c->n++;
}

static void add_table(fpvos_menu_choices *c, const int32_t *v, const char *const *l, int n) {
    for (int i = 0; i < n; i++) add(c, v ? v[i] : i, l[i]);
}

static void add_levels(fpvos_menu_choices *c) {
    char t[8];
    add(c, 0, "Auto");
    for (int i = 1; i <= 10; i++) {
        snprintf(t, sizeof t, "%d", i);
        add(c, i, t);
    }
}

/* The value in force, as far as known: the air unit's report, else what was last asked. FPVOS_MENU_UNSET: not known. */
static int32_t value_now(const fpvos_menu *m, const fpvos_menu_world *w, int id) {
    const ar8030_air_report *a = w->air;
    const int rep = a->have_settings;
    switch (id) {
    case FPVOS_SET_HUD: case FPVOS_SET_OSD: case FPVOS_SET_THEME: return m->want[id];
    case FPVOS_SET_WIDTH: return m->want[id] != FPVOS_MENU_UNSET ? m->want[id] : m->width_default;
    case FPVOS_SET_ROTATE: return rep ? a->angle != 0 : m->want[id];
    case FPVOS_SET_SCENE: return rep ? a->scene : m->want[id];
    case FPVOS_SET_EV: return rep ? a->ev_x10 : m->want[id];
    case FPVOS_SET_WB: return rep ? a->awb : m->want[id];
    case FPVOS_SET_SAT: return rep ? a->saturation : m->want[id];
    case FPVOS_SET_CONTRAST: return rep ? a->contrast : m->want[id];
    case FPVOS_SET_SHARP: return rep ? a->sharpness : m->want[id];
    case FPVOS_SET_FOCUS: return rep ? a->focus : m->want[id];
    case FPVOS_SET_DNR: return !rep ? m->want[id] : a->dnr == 0 || (a->dnr >= 2 && a->dnr <= 4) ? a->dnr : 5;
    case FPVOS_SET_MODE: {
        const mode_t_ now = { a->width, a->height, a->fps };
        return rep && a->width ? mode_value(&now) : FPVOS_MENU_UNSET;
    }
    case FPVOS_SET_ASPECT: return rep && a->width ? a->width * 3 == a->height * 4 : FPVOS_MENU_UNSET;
    case FPVOS_SET_PWR_MODE: return a->power ? pwr_auto(power_now(m, a)) : FPVOS_MENU_UNSET;
    case FPVOS_SET_PWR: return a->power ? pwr_top(power_now(m, a)) : FPVOS_MENU_UNSET;
    case FPVOS_SET_STANDBY: return a->low_setting >= 0 ? a->low_setting : FPVOS_MENU_UNSET;
    case FPVOS_SET_CHANNEL: return w->channel;
    default: /* the encoder's settings are not reported */
        return m->want[id];
    }
}

void fpvos_menu_list(const fpvos_menu *m, const fpvos_menu_world *w, int id, fpvos_menu_choices *c) {
    static const char *const off_on[] = { "OFF", "ON" };
    static const char *const themes[] = { "Default", "Green", "Amber", "Cyan", "Magenta" };
    const ar8030_air_report *a = w->air;
    char t[24];
    c->n = 0;
    c->current = -1;
    switch (id) {
    case FPVOS_SET_HUD: case FPVOS_SET_OSD: case FPVOS_SET_STANDBY: add_table(c, NULL, off_on, 2); break;
    case FPVOS_SET_THEME: add_table(c, NULL, themes, COUNT(themes)); break;
    case FPVOS_SET_WIDTH: {
        static const int32_t v[] = { 5, 10, 20, 40 };
        static const char *const l[] = { "5 MHz", "10 MHz", "20 MHz", "40 MHz" };
        add_table(c, v, l, 4);
        break;
    }
    case FPVOS_SET_MAX_KBPS: {
        static const int v[] = { 0, 6, 8, 10, 12, 15, 18, 20, 22, 25, 30, 35, 40 };
        for (int i = 0; i < COUNT(v); i++) {
            snprintf(t, sizeof t, "%d Mbps", v[i]);
            add(c, v[i] * 1000, v[i] ? t : "AUTO");
        }
        break;
    }
    case FPVOS_SET_STRIPS: {
        static const char *const l[] = { "OFF", "2", "3", "4" };
        const int most = a->strips < 4 ? a->strips : 4;
        for (int i = 0; i < most; i++) add(c, i + 1, l[i]);
        break;
    }
    case FPVOS_SET_MAX_EXP: {
        static const int32_t v[] = { 1000, 2000, 3000, 4000, 5000, 6000, 8000, 10000, 0 };
        static const char *const l[] = { "1 ms", "2 ms", "3 ms", "4 ms", "5 ms", "6 ms", "8 ms", "10 ms", "OFF" };
        add_table(c, v, l, COUNT(v));
        break;
    }
    case FPVOS_SET_ANTIFLICKER: add(c, 0, "OFF"); add(c, 50, "50 Hz"); add(c, 60, "60 Hz"); break;
    case FPVOS_SET_ROTATE: add(c, 0, "0"); add(c, 1, "180"); break;
    case FPVOS_SET_SCENE: add(c, 0, "Race"); add(c, 2, "Standard"); break;
    case FPVOS_SET_EV: {
        static const int32_t v[] = { -10, -7, -3, 0, 3, 7, 10 };
        static const char *const l[] = { "-1.0 EV", "-0.7 EV", "-0.3 EV", "0 EV", "+0.3 EV", "+0.7 EV", "+1.0 EV" };
        add_table(c, v, l, COUNT(v));
        break;
    }
    case FPVOS_SET_WB:
        add(c, 0, "Auto");
        if (a->camera & AR8030_CAM_WB_KELVIN)
            for (int k = 4000; k <= 7000; k += 100) {
                snprintf(t, sizeof t, "%dK", k);
                add(c, k, t);
            }
        if (a->camera & AR8030_CAM_WB_LOCK) add(c, -1, "Lock");
        break;
    case FPVOS_SET_SAT: case FPVOS_SET_CONTRAST: case FPVOS_SET_SHARP: add_levels(c); break;
    case FPVOS_SET_DNR: {
        static const int32_t v[] = { 0, 2, 3, 4, 5 };
        static const char *const l[] = { "Off", "Low", "Mid", "High", "Auto" };
        add_table(c, v, l, COUNT(v));
        break;
    }
    case FPVOS_SET_FOCUS: add(c, 2, "OFF"); add(c, 0, "AUTO"); add(c, 1, "ON"); break;
    case FPVOS_SET_MODE: {
        mode_t_ all[FPVOS_MENU_CHOICES];
        const int n = air_modes(a, all, FPVOS_MENU_CHOICES);
        const int four_three = a->have_settings && a->width * 3 == a->height * 4 && a->width;
        const int32_t now = value_now(m, w, id);
        int listed = 0;
        qsort(all, (size_t)n, sizeof all[0], mode_order);
        for (int i = 0; i < n; i++) {
            if (is_4x3(&all[i]) != four_three) continue;
            mode_label(&all[i], t, sizeof t);
            add(c, mode_value(&all[i]), t);
            listed |= mode_value(&all[i]) == now;
        }
        if (!listed && now != FPVOS_MENU_UNSET) { /* the one it runs is always listed */
            const mode_t_ is = mode_of(now);
            mode_label(&is, t, sizeof t);
            add(c, now, t);
        }
        break;
    }
    case FPVOS_SET_ASPECT: add(c, 0, "16:9"); add(c, 1, "4:3"); break;
    case FPVOS_SET_PWR_MODE: {
        int lv[16];
        if (power_levels(a, 0, lv)) add(c, 0, "FIXED");
        if (power_levels(a, 1, lv)) add(c, 1, "AUTO");
        break;
    }
    case FPVOS_SET_PWR: {
        int lv[16];
        const int automatic = a->power && pwr_auto(power_now(m, a));
        const int n = power_levels(a, automatic, lv);
        for (int i = 0; i < n; i++) {
            snprintf(t, sizeof t, automatic ? "%dmW max" : "%dmW", lv[i]);
            add(c, lv[i], t);
        }
        break;
    }
    case FPVOS_SET_CHANNEL:
        for (int i = 0; i < w->channel_count; i++) {
            snprintf(t, sizeof t, "CH %u %u", w->channels[i], w->mhz[i]);
            add(c, w->channels[i], t);
        }
        break;
    default: break;
    }
    const int32_t now = value_now(m, w, id);
    for (int i = 0; i < c->n; i++)
        if (c->value[i] == now) c->current = i;
}

/* ---- rows ---- */

static fpvos_menu_row *row_new(fpvos_menu_row *out, int *n, const char *name) {
    static fpvos_menu_row spare;
    fpvos_menu_row *r = *n < FPVOS_MENU_ROWS ? &out[(*n)++] : &spare;
    memset(r, 0, sizeof *r);
    r->id = FPVOS_SET_NONE;
    snprintf(r->name, sizeof r->name, "%s", name);
    return r;
}

static void reading(fpvos_menu_row *out, int *n, const char *name, const char *value) {
    fpvos_menu_row *r = row_new(out, n, name);
    snprintf(r->value, sizeof r->value, "%s", value && *value ? value : "--");
}

/* A row with choices. why: it cannot be changed, and this is the reason. */
static fpvos_menu_row *control(const fpvos_menu *m, const fpvos_menu_world *w, fpvos_menu_row *out, int *n, int id, const char *why) {
    const setting_t *s = setting_of(id);
    fpvos_menu_row *r = row_new(out, n, s->name);
    fpvos_menu_choices c;
    r->id = id;
    fpvos_menu_list(m, w, id, &c);
    const int32_t now = value_now(m, w, id);
    if (c.current >= 0) snprintf(r->value, sizeof r->value, "%s", c.label[c.current]);
    else if (now != FPVOS_MENU_UNSET && id == FPVOS_SET_PWR) snprintf(r->value, sizeof r->value, "%dmW", (int)now);
    else snprintf(r->value, sizeof r->value, "--");
    if (!why && s->len) why = !w->linked ? R_NO_LINK : !w->can_send ? R_NO_TX : NULL;
    r->reason = why;
    r->disabled = why != NULL;
    r->editable = !why && c.n > 1;
    return r;
}

static const char *cam_reason(const fpvos_menu_world *w, uint16_t bit) {
    const ar8030_air_report *a = w->air;
    if (!w->linked) return R_NO_LINK;
    if (!a->have_info || !a->have_settings) return R_NO_REPORT;
    return (a->camera & bit) == bit ? NULL : R_NOT_HERE;
}

static void video_rows(const fpvos_menu *m, const fpvos_menu_world *w, fpvos_menu_row *out, int *n) {
    const ar8030_air_report *a = w->air;
    fpvos_menu_choices c;
    fpvos_menu_list(m, w, FPVOS_SET_MODE, &c);
    control(m, w, out, n, FPVOS_SET_MODE, !w->linked ? R_NO_LINK : !a->have_settings ? R_NO_REPORT : c.n <= 1 ? R_ONE_MODE : NULL);
    mode_t_ all[FPVOS_MENU_CHOICES];
    const int count = air_modes(a, all, FPVOS_MENU_CHOICES);
    int four_three = 0;
    for (int i = 0; i < count; i++) four_three |= is_4x3(&all[i]);
    if (w->linked && four_three) control(m, w, out, n, FPVOS_SET_ASPECT, a->have_settings ? NULL : R_NO_REPORT);
    if (w->linked && a->fov[0] && a->width) { /* "WxH@fps:percent" of the sensor's width each mode takes */
        char key[32];
        snprintf(key, sizeof key, "%ux%u@%u:", a->width, a->height, a->fps);
        const char *p = strstr(a->fov, key);
        int share = p ? atoi(p + strlen(key)) : 0;
        if (a->width * 3 == a->height * 4) share = (share * 4 + 2) / 3;
        char t[8] = "";
        if (share > 0) snprintf(t, sizeof t, "%d%%", share > 100 ? 100 : share);
        reading(out, n, "Field of View", t);
    }
    control(m, w, out, n, FPVOS_SET_MAX_KBPS, !w->linked ? R_NO_LINK : !a->have_info ? R_NO_REPORT : NULL);
    if (w->linked && a->strips > 1) control(m, w, out, n, FPVOS_SET_STRIPS, NULL);
    if (w->linked && a->flags & AR8030_AIR_MAXEXP) control(m, w, out, n, FPVOS_SET_MAX_EXP, NULL);
    if (w->linked && a->flags & AR8030_AIR_ANTIFLICKER) control(m, w, out, n, FPVOS_SET_ANTIFLICKER, NULL);
    for (int id = FPVOS_SET_ROTATE; id <= FPVOS_SET_FOCUS; id++) {
        const uint16_t bit = setting_of(id)->cam;
        /* no Scene row where the air unit says it has none */
        if (id == FPVOS_SET_SCENE && a->camera && !(a->camera & AR8030_CAM_SCENE)) continue;
        control(m, w, out, n, id, cam_reason(w, bit));
    }
}

static void radio_rows(const fpvos_menu *m, const fpvos_menu_world *w, fpvos_menu_row *out, int *n) {
    if (!w->linked) {
        fpvos_menu_row *r = row_new(out, n, "Bind");
        r->id = FPVOS_SET_BIND;
        r->action = 1;
        snprintf(r->value, sizeof r->value, "%s", w->binding ? "PAIRING" : "OK: BIND");
        if (!w->can_send) { r->disabled = 1; r->action = 0; r->reason = R_NO_TX; }
        control(m, w, out, n, FPVOS_SET_WIDTH, NULL);
        return;
    }
    const ar8030_air_report *a = w->air;
    control(m, w, out, n, FPVOS_SET_CHANNEL, w->can_send ? NULL : R_NO_TX);
    control(m, w, out, n, FPVOS_SET_PWR_MODE, a->power && a->have_info ? NULL : R_NO_REPORT);
    control(m, w, out, n, FPVOS_SET_PWR, a->power && a->have_info ? NULL : R_NO_REPORT);
    control(m, w, out, n, FPVOS_SET_WIDTH, NULL);
    control(m, w, out, n, FPVOS_SET_STANDBY, a->low_setting >= 0 ? NULL : R_NO_REPORT);
}

static void info_rows(const fpvos_menu_world *w, fpvos_menu_row *out, int *n) {
    const ar8030_air_report *a = w->air;
    char t[48] = "";
    row_new(out, n, "AIR UNIT")->heading = 1;
    reading(out, n, "Model", w->linked ? a->model : "");
    if (w->linked && a->temp_c != AR8030_NO_TEMP) snprintf(t, sizeof t, "%d C", a->temp_c);
    reading(out, n, "Temperature", t);
    if (!w->linked || !a->have_info) return;
    row_new(out, n, "FPVOS")->heading = 1;
    reading(out, n, "fpvOS", a->os);
    reading(out, n, "kestrel-air", a->version);
    reading(out, n, "Radio Firmware", a->radio_fw);
    reading(out, n, "Camera", a->sensor);
}

int fpvos_menu_rows(const fpvos_menu *m, const fpvos_menu_world *w, int tab, fpvos_menu_row out[FPVOS_MENU_ROWS]) {
    int n = 0;
    switch (tab) {
    case FPVOS_TAB_HUD:
        control(m, w, out, &n, FPVOS_SET_HUD, NULL);
        control(m, w, out, &n, FPVOS_SET_OSD, NULL);
        break;
    case FPVOS_TAB_DISPLAY: control(m, w, out, &n, FPVOS_SET_THEME, NULL); break;
    case FPVOS_TAB_VIDEO: video_rows(m, w, out, &n); break;
    case FPVOS_TAB_RADIO: radio_rows(m, w, out, &n); break;
    case FPVOS_TAB_INFO: info_rows(w, out, &n); break;
    default: break;
    }
    return n;
}

int fpvos_menu_tabs(const fpvos_menu *m, const fpvos_menu_world *w, int side, int out[4]) {
    (void)m;
    int n = 0;
    if (!side) {
        out[n++] = FPVOS_TAB_HUD;
        out[n++] = FPVOS_TAB_DISPLAY;
        return n;
    }
    if (w->linked) out[n++] = FPVOS_TAB_VIDEO;
    out[n++] = FPVOS_TAB_RADIO;
    out[n++] = FPVOS_TAB_INFO;
    return n;
}

const char *fpvos_menu_tab_name(int tab) {
    static const char *const names[] = { "HUD", "DISPLAY", "VIDEO", "RADIO", "INFO" };
    return tab >= 0 && tab < COUNT(names) ? names[tab] : "";
}

/* ---- what to do ---- */

static void act(fpvos_menu *m, const fpvos_menu_act *a) {
    if (m->act_tail - m->act_head >= FPVOS_MENU_ACTS) return;
    m->act[m->act_tail++ % FPVOS_MENU_ACTS] = *a;
}

int fpvos_menu_take(fpvos_menu *m, fpvos_menu_act *out) {
    if (m->act_head == m->act_tail) return 0;
    *out = m->act[m->act_head++ % FPVOS_MENU_ACTS];
    return 1;
}

static void send_value(fpvos_menu *m, int id, int32_t value) {
    const setting_t *s = setting_of(id);
    fpvos_menu_act a;
    memset(&a, 0, sizeof a);
    a.type = FPVOS_ACT_SEND;
    a.cmd = s->cmd;
    a.len = s->len;
    if (id == FPVOS_SET_FOCUS) a.data[1] = (uint8_t)value; /* channel 0, then the value */
    else
        for (int i = 0; i < s->len && i < 4; i++) a.data[i] = (uint8_t)((uint32_t)value >> (8 * i));
    act(m, &a);
}

static void send_mode(fpvos_menu *m, int32_t value) {
    const mode_t_ v = mode_of(value);
    const fpvos_menu_act a = { FPVOS_ACT_SEND, CMD_MODE, 6, { 0, (uint8_t)v.w, (uint8_t)(v.w >> 8), (uint8_t)v.h, (uint8_t)(v.h >> 8), (uint8_t)v.fps }, 0 };
    m->want[FPVOS_SET_MODE] = value;
    act(m, &a);
    const fpvos_menu_act save = { .type = FPVOS_ACT_SAVE };
    act(m, &save);
}

/* The mode of the other shape: the same number of lines and rate, else the same lines, else that shape's largest */
static int32_t shape_mode(const fpvos_menu_world *w, int four_three) {
    mode_t_ all[FPVOS_MENU_CHOICES];
    const int n = air_modes(w->air, all, FPVOS_MENU_CHOICES);
    qsort(all, (size_t)n, sizeof all[0], mode_order);
    int32_t lines = 0, first = 0;
    for (int i = 0; i < n; i++) {
        if (is_4x3(&all[i]) != four_three) continue;
        if (!first) first = mode_value(&all[i]);
        if (all[i].h != w->air->height) continue;
        if (all[i].fps == w->air->fps) return mode_value(&all[i]);
        if (!lines) lines = mode_value(&all[i]);
    }
    return lines ? lines : first;
}

static void choose(fpvos_menu *m, const fpvos_menu_world *w, int id, int32_t value) {
    const fpvos_menu_act save = { .type = FPVOS_ACT_SAVE };
    if (id < FPVOS_SET_KEPT) {
        m->want[id] = value;
        act(m, &save);
        if (setting_of(id)->len) send_value(m, id, value);
        return;
    }
    switch (id) {
    case FPVOS_SET_MODE: send_mode(m, value); break;
    case FPVOS_SET_ASPECT: {
        const int32_t v = shape_mode(w, value != 0);
        if (v) send_mode(m, v);
        break;
    }
    case FPVOS_SET_PWR_MODE:
    case FPVOS_SET_PWR: {
        const int now = power_now(m, w->air);
        const int mw = id == FPVOS_SET_PWR ? power_pick(w->air, pwr_auto(now), value) : power_pick(w->air, value != 0, pwr_top(now));
        if (!mw) break;
        m->want[FPVOS_SET_PWR] = mw;
        send_value(m, FPVOS_SET_PWR, mw == 26 ? 25 : mw);
        act(m, &save);
        break;
    }
    case FPVOS_SET_STANDBY:
        m->want[id] = value;
        send_value(m, id, value);
        act(m, &save);
        break;
    case FPVOS_SET_CHANNEL: {
        const fpvos_menu_act a = { .type = FPVOS_ACT_MOVE, .channel = value };
        if (value != w->channel) act(m, &a);
        break;
    }
    default: break;
    }
}

/* ---- buttons ---- */

/* The nearest row from `from` in the direction `step` that is not a heading, with wrap; `from` itself first if step is 0 */
static int row_step(const fpvos_menu_row *rows, int n, int from, int step) {
    if (n <= 0) return 0;
    int at = from < 0 ? 0 : from >= n ? n - 1 : from;
    if (step) at = (at + step + n) % n;
    for (int i = 0; i < n && rows[at].heading; i++) at = (at + (step ? step : 1) + n) % n;
    return at;
}

/* The tab shown on this side: the one kept, or the side's first if it is gone */
static int shown_tab(fpvos_menu *m, const fpvos_menu_world *w, int *index, int tabs[4], int *count) {
    *count = fpvos_menu_tabs(m, w, m->side, tabs);
    for (*index = 0; *index < *count; (*index)++)
        if (tabs[*index] == m->tab[m->side]) return tabs[*index];
    *index = 0;
    m->tab[m->side] = tabs[0];
    return tabs[0];
}

void fpvos_menu_key(fpvos_menu *m, const fpvos_menu_world *w, fpvos_btn key) {
    if (m->stage == FPVOS_MENU_CLOSED) {
        if (key == FPVOS_KEY_OK && !w->armed) m->stage = FPVOS_MENU_PICK;
        return;
    }
    if (m->stage == FPVOS_MENU_PICK) {
        if (key == FPVOS_KEY_LEFT) m->side = 0;
        else if (key == FPVOS_KEY_RIGHT) m->side = 1;
        else if (key == FPVOS_KEY_BACK) m->stage = FPVOS_MENU_CLOSED;
        else if (key == FPVOS_KEY_OK) {
            int index, tabs[4], count;
            fpvos_menu_row rows[FPVOS_MENU_ROWS];
            const int tab = shown_tab(m, w, &index, tabs, &count);
            const int n = fpvos_menu_rows(m, w, tab, rows);
            m->row = row_step(rows, n, 0, 0);
            m->stage = FPVOS_MENU_BROWSE;
        }
        return;
    }
    int index, tabs[4], count;
    fpvos_menu_row rows[FPVOS_MENU_ROWS];
    int tab = shown_tab(m, w, &index, tabs, &count);
    int n = fpvos_menu_rows(m, w, tab, rows);
    m->row = row_step(rows, n, m->row, 0);
    const fpvos_menu_row *r = n ? &rows[m->row] : NULL;
    if (m->stage == FPVOS_MENU_EDIT) {
        fpvos_menu_choices c;
        if (!r || !r->editable) { /* what was edited is gone */
            m->stage = FPVOS_MENU_BROWSE;
            return;
        }
        fpvos_menu_list(m, w, r->id, &c);
        if (m->choice >= c.n) m->choice = 0;
        if (key == FPVOS_KEY_UP) m->choice = (m->choice + c.n - 1) % c.n;
        else if (key == FPVOS_KEY_DOWN) m->choice = (m->choice + 1) % c.n;
        else if (key == FPVOS_KEY_BACK || key == FPVOS_KEY_LEFT) m->stage = FPVOS_MENU_BROWSE;
        else if (key == FPVOS_KEY_OK) {
            choose(m, w, r->id, c.value[m->choice]);
            m->stage = FPVOS_MENU_BROWSE;
        }
        return;
    }
    switch (key) {
    case FPVOS_KEY_UP: m->row = row_step(rows, n, m->row, -1); break;
    case FPVOS_KEY_DOWN: m->row = row_step(rows, n, m->row, 1); break;
    case FPVOS_KEY_LEFT:
    case FPVOS_KEY_RIGHT:
        index = (index + (key == FPVOS_KEY_LEFT ? count - 1 : 1)) % count;
        m->tab[m->side] = tabs[index];
        n = fpvos_menu_rows(m, w, tabs[index], rows);
        m->row = row_step(rows, n, 0, 0);
        break;
    case FPVOS_KEY_BACK: m->stage = FPVOS_MENU_PICK; break;
    case FPVOS_KEY_OK:
        if (r && r->action && r->id == FPVOS_SET_BIND) {
            const fpvos_menu_act a = { .type = FPVOS_ACT_BIND };
            act(m, &a);
        } else if (r && r->editable) {
            fpvos_menu_choices c;
            fpvos_menu_list(m, w, r->id, &c);
            m->choice = c.current >= 0 ? c.current : 0;
            m->stage = FPVOS_MENU_EDIT;
        }
        break;
    default: break;
    }
}

void fpvos_menu_tick(fpvos_menu *m, const fpvos_menu_world *w) {
    const ar8030_air_report *a = w->air;
    if (w->armed) m->stage = FPVOS_MENU_CLOSED;
    if (!w->linked) {
        m->resent = 0;
        return;
    }
    if (m->resent || !w->can_send || !a->have_info || !a->have_settings) return;
    m->resent = 1;
    for (int id = FPVOS_SET_MAX_KBPS; id < FPVOS_SET_KEPT; id++) {
        const int32_t want = m->want[id];
        if (want == FPVOS_MENU_UNSET) continue;
        fpvos_menu_row rows[1];
        int n = 0;
        const uint16_t bit = setting_of(id)->cam;
        if (bit && (a->camera & bit) != bit) continue;
        if (id == FPVOS_SET_STRIPS && a->strips < 2) continue;
        if (id == FPVOS_SET_MAX_EXP && !(a->flags & AR8030_AIR_MAXEXP)) continue;
        if (id == FPVOS_SET_ANTIFLICKER && !(a->flags & AR8030_AIR_ANTIFLICKER)) continue;
        control(m, w, rows, &n, id, NULL);
        /* the camera's settings are reported: send only what differs. The encoder's are not. */
        if (bit && value_now(m, w, id) == want) continue;
        send_value(m, id, want);
    }
}

/* ---- what is kept ---- */

void fpvos_menu_init(fpvos_menu *m) {
    memset(m, 0, sizeof *m);
    for (int i = 0; i < FPVOS_SET_COUNT; i++) m->want[i] = FPVOS_MENU_UNSET;
    m->want[FPVOS_SET_HUD] = 1;
    m->want[FPVOS_SET_OSD] = 1;
    m->want[FPVOS_SET_THEME] = 0;
    m->side = 1;
    m->tab[1] = FPVOS_TAB_VIDEO;
    m->tab[0] = FPVOS_TAB_HUD;
}

int fpvos_menu_save(const fpvos_menu *m, char *out, size_t cap) {
    size_t used = 0;
    if (!cap) return -1;
    out[0] = 0;
    for (int id = 0; id < FPVOS_SET_COUNT; id++) {
        if (m->want[id] == FPVOS_MENU_UNSET || !*setting_of(id)->key) continue;
        const int n = snprintf(out + used, cap - used, "%s=%d\n", setting_of(id)->key, (int)m->want[id]);
        if (n < 0 || (size_t)n >= cap - used) return -1;
        used += (size_t)n;
    }
    return (int)used;
}

void fpvos_menu_load(fpvos_menu *m, const char *text) {
    while (text && *text) {
        for (int id = 0; id < FPVOS_SET_COUNT; id++) {
            const char *key = setting_of(id)->key;
            const size_t n = strlen(key);
            if (!n || strncmp(text, key, n) || text[n] != '=') continue;
            char *end;
            const long v = strtol(text + n + 1, &end, 10);
            if (end != text + n + 1 && v > -100000 && v < INT32_MAX) m->want[id] = (int32_t)v;
        }
        text = strchr(text, '\n');
        if (text) text++;
    }
}
