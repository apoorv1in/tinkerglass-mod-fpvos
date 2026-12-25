/*
 * fpvos_hud.c — see fpvos_hud.h. Call it only when a value changes: a frame
 * touches the whole picture.
 *
 * The layout, the colours and the projection of the two side panels are taken
 * from kestrel-gnd (github.com/gehee/kestrel-gnd: ui/canopy.hpp,
 * ui/projective.hpp, ui/hud_theme.cpp), which is GPL-3.0.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "fpvos_hud.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { F_SMALL, F_MID, F_BIG, F_N };

typedef struct { uint8_t *blob; size_t size; int ascent, count; } font_t;
/* one side panel is drawn flat in kestrel-gnd's 1200x620 design units, then projected */
#define WING_X0 (-60.0f)  /* design x, inward from the panel's own screen edge */
#define WING_X1 320.0f
#define WING_Y0 430.0f    /* design y, down from the top */
#define WING_Y1 610.0f
#define KX 1.6f           /* pixels of the flat panel per design unit */
#define KY 1.742f
#define WING_W 608
#define WING_H 314

typedef struct { uint32_t *px; int w, h; } surf_t;

struct fpvos_hud { font_t font[F_N]; uint32_t wing[WING_W * WING_H]; };

typedef struct { const char *name; uint32_t text, data, accent, ground, quiet, warn, crit; } theme_t;

static const theme_t THEMES[FPVOS_HUD_THEMES] = {
    { "KESTREL", 0xffffff, 0x00e6ff, 0xb3ff00, 0x062033, 0x8c9eb3, 0xffb826, 0xff4d40 },
    { "EMBER",   0xfff5e6, 0xffb021, 0xff6b1a, 0x1a0e06, 0xb3a18f, 0xffe838, 0xff2424 },
    { "ICE",     0xffffff, 0x8fd4ff, 0x00e6ff, 0x06182b, 0x94a8bd, 0xffb826, 0xff4d40 },
    { "MONO",    0xffffff, 0xcfd9de, 0xffffff, 0x101314, 0x808a8f, 0xffb826, 0xff3b30 },
    { "VIOLET",  0xffffff, 0x7dc4ff, 0xd46bff, 0x17082b, 0x9e94b8, 0xffc42e, 0xff3838 },
};

const char *fpvos_hud_theme_name(int theme) {
    return theme >= 0 && theme < FPVOS_HUD_THEMES ? THEMES[theme].name : THEMES[0].name;
}

static unsigned le16(const uint8_t *p) { return p[0] | (unsigned)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | (uint32_t)le16(p + 2) << 16; }

static int load_font(font_t *f, const char *dir, const char *name) {
    char path[512];
    snprintf(path, sizeof path, "%s/hud_%s.tgf", dir, name);
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    long n = fseek(fp, 0, SEEK_END) ? -1 : ftell(fp);
    if (n >= 16 && n <= (4 << 20) && !fseek(fp, 0, SEEK_SET) && (f->blob = malloc((size_t)n)) != NULL &&
        fread(f->blob, 1, (size_t)n, fp) == (size_t)n && !memcmp(f->blob, "TGF1", 4) &&
        le16(f->blob + 10) <= (size_t)(n - 16) / 20) {
        f->size = (size_t)n;
        f->ascent = (int)le16(f->blob + 8);
        f->count = (int)le16(f->blob + 10);
        fclose(fp);
        return 0;
    }
    fclose(fp);
    return -1;
}

fpvos_hud *fpvos_hud_open(const char *font_dir) {
    static const char *const names[F_N] = { "small", "mid", "big" };
    fpvos_hud *h = calloc(1, sizeof *h);
    for (int i = 0; h && i < F_N; i++)
        if (load_font(&h->font[i], font_dir, names[i])) { fpvos_hud_close(h); return NULL; }
    return h;
}

void fpvos_hud_close(fpvos_hud *h) {
    if (!h) return;
    for (int i = 0; i < F_N; i++) free(h->font[i].blob);
    free(h);
}

/* source over destination, straight alpha */
static void blend(uint32_t *d, uint32_t rgb, unsigned a) {
    if (!a) return;
    const uint32_t s = *d;
    const unsigned dw = (s >> 24) * (255 - a) / 255, oa = a + dw;
    uint32_t out = (uint32_t)oa << 24;
    for (int sh = 0; sh < 24; sh += 8)
        out |= ((((rgb >> sh) & 255) * a + ((s >> sh) & 255) * dw + oa / 2) / oa) << sh;
    *d = out;
}

static void pixel(surf_t s, int x, int y, uint32_t rgb, unsigned a) {
    if (x >= 0 && x < s.w && y >= 0 && y < s.h) blend(&s.px[y * s.w + x], rgb, a);
}

/* a bar whose ends lean by `lean` pixels over its height */
static void slant(surf_t s, int x, int y, int w, int h, int lean, uint32_t rgb, unsigned a) {
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) pixel(s, x + i + lean * (h - 1 - j) / h, y + j, rgb, a);
}

static const uint8_t *glyph(const font_t *f, uint32_t cp) {
    for (int i = 0; i < f->count; i++)
        if (le32(f->blob + 16 + i * 20) == cp) return f->blob + 16 + i * 20;
    return NULL;
}

static int text_width(const font_t *f, const char *s) {
    int w = 0;
    for (; *s; s++) {
        const uint8_t *g = glyph(f, (uint8_t)*s);
        if (g) w += (int)le16(g + 12);
    }
    return w;
}

/* bytes are Latin-1; `base` is the baseline; the dark copy under it keeps it readable on a bright sky */
static int text(surf_t s_, const font_t *f, int x, int base, const char *s, uint32_t rgb) {
    const uint8_t *data = f->blob + 16 + f->count * 20;
    const int top = base - f->ascent;
    int pen = x;
    for (; *s; s++) {
        const uint8_t *g = glyph(f, (uint8_t)*s);
        if (!g) continue;
        const int w = (int)le16(g + 4), h = (int)le16(g + 6);
        const int xo = (int16_t)le16(g + 8), yo = (int16_t)le16(g + 10);
        const uint32_t off = le32(g + 16);
        if ((size_t)(data - f->blob) + off + (size_t)w * h > f->size) continue;
        for (int pass = 0; pass < 2; pass++)
            for (int j = 0; j < h; j++)
                for (int i = 0; i < w; i++) {
                    const unsigned cov = data[off + j * w + i];
                    pixel(s_, pen + xo + i + (pass ? 0 : 2), top + yo + j + (pass ? 0 : 2),
                          pass ? rgb : 0x000000, pass ? cov : cov / 2);
                }
        pen += (int)le16(g + 12);
    }
    return pen - x;
}

static void number(char *out, size_t n, int v, int bad, const char *unit) {
    if (v <= bad) snprintf(out, n, "--%s", unit);
    else snprintf(out, n, "%d%s", v, unit);
}

/* position in the flat panel of a design point; the right panel is mirrored, its text is not */
static int wx(int right, float x) { return (int)lroundf((right ? WING_X1 - x : x - WING_X0) * KX); }
static int wy(float y) { return (int)lroundf((y - WING_Y0) * KY); }

/* text `x` design units in from the panel's edge, baseline at design `y` */
static void wtext(surf_t s, const font_t *f, int right, float x, float y, const char *str, uint32_t rgb) {
    text(s, f, wx(right, x) - (right ? text_width(f, str) : 0), wy(y), str, rgb);
}

/* kestrel-gnd's blade: full height for most of its length, then a short point */
static void wedge(surf_t s, int right, uint32_t rgb) {
    static const float X[] = { WING_X0, 156, 252, 300 }, TOP[] = { 462, 462, 462, 526 };
    static const float BOT[] = { 590, 590, 590, 526 }, A[] = { 0.66f, 0.34f, 0.11f, 0.0f };
    for (int i = 0; i < s.w; i++) {
        const float x = right ? WING_X1 - (float)i / KX : WING_X0 + (float)i / KX;
        int k = 0;
        while (k < 3 && x > X[k + 1]) k++;
        if (k == 3) continue;
        const float t = (x - X[k]) / (X[k + 1] - X[k]);
        const int top = wy(TOP[k] + t * (TOP[k + 1] - TOP[k])), bot = wy(BOT[k] + t * (BOT[k + 1] - BOT[k]));
        const unsigned a = (unsigned)(255.0f * (A[k] + t * (A[k + 1] - A[k])));
        for (int j = top; j < bot; j++) pixel(s, i, j, rgb, a);
    }
}

/* a thin rail from design x0 to x1 */
static void rail(surf_t s, int right, float x0, float x1, float y, uint32_t rgb) {
    const int a = wx(right, x0), b = wx(right, x1);
    for (int i = a < b ? a : b; i < (a < b ? b : a); i++)
        for (int j = 0; j < 3; j++) pixel(s, i, wy(y) + j, rgb, 215);
}

/* 20 segments between design x 14 and 271, filled from the screen edge */
static void track(surf_t s, int right, float y, int pct, uint32_t lit, uint32_t unlit) {
    const float pitch = (271.0f - 14.0f) / 20.0f;
    for (int i = 0; i < 20; i++) {
        const int on = pct >= 0 && i * 5 < pct;
        const float x = 14.0f + (float)i * pitch;
        slant(s, wx(right, right ? x + pitch - 3 : x), wy(y), (int)((pitch - 3) * KX), wy(y + 9) - wy(y), 3,
              on ? lit : unlit, on ? 255 : 100);
    }
}

/*
 * kestrel-gnd's canopy projection (ui/projective.hpp): each panel is slanted
 * 3.4 degrees, yawed 0.26 rad about a vertical axis so its outer end comes
 * towards the eye, and seen in perspective. Inverse mapping, so that every
 * screen pixel is covered. ARGB of the flat panel is sampled premultiplied.
 */
static void project_wing(uint32_t *screen, const uint32_t *wing, int right) {
    const float D = 3.2f, fh = tanf(0.785f / 2) * D, fw = fh * FPVOS_HUD_W / FPVOS_HUD_H;
    const float ct = cosf(0.26f), st = sinf(0.26f), tx = fw - 0.02f;
    const float ex = tx * D / (ct * D + tx * st), mag = D / (D - st * ex);
    const float UX = fw * 2 / 1200 / mag, U = fh * 2 / 620 / mag, BY = (-fh + 0.02f) / mag;
    const float yaw_sin = right ? -st : st, angle = right ? -0.05934f : 0.05934f;
    const float px = right ? ex - 56 * UX : -ex + 56 * UX, py = BY + (620 - 12 - 502) * U;
    const float ca = cosf(angle), sa = sinf(angle);
    const int x_from = right ? FPVOS_HUD_W / 2 : 0;
    for (int Y = FPVOS_HUD_H / 2; Y < FPVOS_HUD_H; Y++)
        for (int X = x_from; X < x_from + FPVOS_HUD_W / 2; X++) {
            const float u = ((X + 0.5f) / FPVOS_HUD_W - 0.5f) * 2 * fw;
            const float v = (0.5f - (Y + 0.5f) / FPVOS_HUD_H) * 2 * fh;
            const float sx = u * D / (ct * D - u * yaw_sin), sy = v * (D + sx * yaw_sin) / D;
            const float mx = px + (sx - px) * ca + (sy - py) * sa;
            const float my = py - (sx - px) * sa + (sy - py) * ca;
            const float x = right ? (ex - mx) / UX : (mx + ex) / UX, y = 620 - 12 - (my - BY) / U;
            const float fx = (right ? WING_X1 - x : x - WING_X0) * KX - 0.5f, fy = (y - WING_Y0) * KY - 0.5f;
            if (!(fx >= 0 && fy >= 0 && fx < WING_W - 1 && fy < WING_H - 1)) continue;
            const int ix = (int)fx, iy = (int)fy;
            const float dx = fx - ix, dy = fy - iy;
            const float w[4] = { (1 - dx) * (1 - dy), dx * (1 - dy), (1 - dx) * dy, dx * dy };
            const uint32_t c[4] = { wing[iy * WING_W + ix], wing[iy * WING_W + ix + 1],
                                    wing[(iy + 1) * WING_W + ix], wing[(iy + 1) * WING_W + ix + 1] };
            float a = 0, rgb[3] = { 0 };
            for (int k = 0; k < 4; k++) {
                const float wa = w[k] * (float)(c[k] >> 24);
                a += wa;
                for (int n = 0; n < 3; n++) rgb[n] += wa * (float)((c[k] >> (8 * n)) & 255);
            }
            if (a < 1) continue;
            uint32_t out = 0;
            for (int n = 0; n < 3; n++) out |= (uint32_t)(rgb[n] / a + 0.5f) << (8 * n);
            blend(&screen[Y * FPVOS_HUD_W + X], out, (unsigned)(a + 0.5f));
        }
}

static void osd_grid(surf_t s, const font_t *f, const ar8030_osd_screen *o, uint32_t rgb) {
    const int cw = 30, ch = 44, x0 = (FPVOS_HUD_W - AR8030_OSD_COLS * cw) / 2;
    const int y0 = (FPVOS_HUD_H - AR8030_OSD_ROWS * ch) / 2;
    for (int r = 0; r < AR8030_OSD_ROWS; r++)
        for (int c = 0; c < AR8030_OSD_COLS; c++) {
            const char one[2] = { (char)o->cell[r][c], 0 };
            /* Betaflight's symbol glyphs need its own font; only plain text is drawn */
            if (o->cell[r][c] > 32 && o->cell[r][c] < 127)
                text(s, f, x0 + c * cw, y0 + r * ch + ch - 10, one, rgb);
        }
}

void fpvos_hud_draw(fpvos_hud *h, uint32_t *px, const fpvos_hud_data *d, int theme) {
    const theme_t *t = &THEMES[theme >= 0 && theme < FPVOS_HUD_THEMES ? theme : 0];
    const font_t *fs = &h->font[F_SMALL], *fb = &h->font[F_BIG];
    const surf_t screen = { px, FPVOS_HUD_W, FPVOS_HUD_H }, wing = { h->wing, WING_W, WING_H };
    char a[48], b[48], line[128];
    memset(px, 0, sizeof *px * FPVOS_HUD_W * FPVOS_HUD_H);
    if (d->osd) osd_grid(screen, fs, d->osd, t->text);
    const uint32_t state = d->link_pct < 30 ? t->crit : d->link_pct < 60 ? t->warn : t->data;

    for (int right = 0; right < 2; right++) {
        memset(h->wing, 0, sizeof h->wing);
        wedge(wing, right, t->ground);
        /* the top rail stops for the state word */
        rail(wing, right, WING_X0, 110, 456, t->quiet);
        rail(wing, right, WING_X0, 252, 596, t->quiet);
        if (!right) {
            wtext(wing, fs, 0, 122, 464, d->link_pct < 0 ? "NO LINK" : "LINKED", t->accent);
            number(a, sizeof a, d->link_pct, -1, "");
            wtext(wing, fb, 0, 14, 512, a, d->link_pct < 60 ? state : t->text);
            wtext(wing, fs, 0, 20 + (float)text_width(fb, a) / KX, 512, "% LINK", t->quiet);
            track(wing, 0, 524, d->link_pct, state, t->quiet);
            number(a, sizeof a, d->channel, 0, "");
            number(b, sizeof b, d->mhz, 0, " MHz");
            snprintf(line, sizeof line, "CH %s   %s", a, b);
            wtext(wing, fs, 0, 14, 558, line, t->text);
            number(a, sizeof a, d->width_mhz, 0, " MHz wide");
            wtext(wing, fs, 0, 14, 580, a, t->quiet);
        } else {
            wtext(wing, fs, 1, 122, 464, "VIDEO", t->accent);
            if (d->kbps < 0) snprintf(a, sizeof a, "--");
            else snprintf(a, sizeof a, "%d.%d", d->kbps / 1000, d->kbps % 1000 / 100);
            wtext(wing, fs, 1, 14, 512, "Mbps", t->quiet);
            wtext(wing, fb, 1, 20 + (float)text_width(fs, "Mbps") / KX, 512, a, t->text);
            track(wing, 1, 524, d->kbps < 0 ? -1 : d->kbps / 120, t->data, t->quiet);
            number(a, sizeof a, d->latency_ms, -1, " ms");
            number(b, sizeof b, d->fps, -1, " fps");
            snprintf(line, sizeof line, "%s   %s", a, b);
            wtext(wing, fs, 1, 14, 558, line, t->text);
            number(a, sizeof a, d->air_temp_c, AR8030_NO_TEMP, "\xb0" "C");
            number(b, sizeof b, d->air_mw, 0, " mW");
            snprintf(line, sizeof line, "AIR %s   %s", a, b);
            wtext(wing, fs, 1, 14, 580, line, d->air_temp_c >= 85 ? t->crit : d->air_temp_c >= 70 ? t->warn : t->quiet);
        }
        project_wing(px, h->wing, right);
    }

    if (d->link_pct >= 0 && d->link_pct < 30) {
        for (int i = 0; i < FPVOS_HUD_W; i++)
            for (int j = 0; j < 8; j++) pixel(screen, i, j, t->crit, 220), pixel(screen, i, FPVOS_HUD_H - 1 - j, t->crit, 220);
        for (int j = 8; j < FPVOS_HUD_H - 8; j++)
            for (int i = 0; i < 8; i++) pixel(screen, i, j, t->crit, 220), pixel(screen, FPVOS_HUD_W - 1 - i, j, t->crit, 220);
        text(screen, &h->font[F_MID], (FPVOS_HUD_W - text_width(&h->font[F_MID], "LINK WEAK")) / 2, 140, "LINK WEAK", t->crit);
    }
}

/* ---- the menu ---- */

#define PANEL_W  660
#define PANEL_Y  65
#define ROW_H    38
#define ROWS_MAX 22 /* more scroll */

static void rect(surf_t s, int x, int y, int w, int h, uint32_t rgb, unsigned a) { slant(s, x, y, w, h, 0, rgb, a); }

static void text_right(surf_t s, const font_t *f, int right, int base, const char *str, uint32_t rgb) {
    text(s, f, right - text_width(f, str), base, str, rgb);
}

/* the two panels named: LEFT and RIGHT choose, OK unfolds */
static void menu_pick(surf_t s, const font_t *f, const theme_t *t, int side) {
    static const char *const names[2] = { "GOGGLES", "AIR UNIT" };
    for (int i = 0; i < 2; i++) {
        const int x = i ? FPVOS_HUD_W - 80 - 440 : 80, on = i == side;
        rect(s, x, 610, 440, 96, t->ground, on ? 235 : 170);
        if (on) rect(s, x, 706, 440, 6, t->accent, 255);
        text(s, f, x + (440 - text_width(f, names[i])) / 2, 674, names[i], on ? t->text : t->quiet);
    }
}

void fpvos_hud_menu(fpvos_hud *h, uint32_t *px, const fpvos_menu *m, const fpvos_menu_world *w, int theme) {
    if (m->stage == FPVOS_MENU_CLOSED) return;
    const theme_t *t = &THEMES[theme >= 0 && theme < FPVOS_HUD_THEMES ? theme : 0];
    const font_t *fs = &h->font[F_SMALL], *fm = &h->font[F_MID];
    const surf_t s = { px, FPVOS_HUD_W, FPVOS_HUD_H };
    if (m->stage == FPVOS_MENU_PICK) {
        menu_pick(s, fm, t, m->side);
        return;
    }
    int tabs[4];
    const int n_tabs = fpvos_menu_tabs(m, w, m->side, tabs);
    int tab = tabs[0];
    for (int i = 0; i < n_tabs; i++)
        if (tabs[i] == m->tab[m->side]) tab = tabs[i];
    fpvos_menu_row rows[FPVOS_MENU_ROWS];
    const int n = fpvos_menu_rows(m, w, tab, rows);
    const int sel = m->row < 0 ? 0 : m->row >= n ? n - 1 : m->row;
    const int shown = n < ROWS_MAX ? n : ROWS_MAX;
    const int first = n <= ROWS_MAX || sel < ROWS_MAX / 2 ? 0 : sel - ROWS_MAX / 2 > n - ROWS_MAX ? n - ROWS_MAX : sel - ROWS_MAX / 2;
    const char *reason = n && rows[sel].disabled ? rows[sel].reason : NULL;
    const int x = m->side ? FPVOS_HUD_W - PANEL_W : 0, list = PANEL_Y + 108;

    rect(s, x, PANEL_Y, PANEL_W, 108 + shown * ROW_H + (reason ? 52 : 14), t->ground, 225);
    text(s, fs, x + 24, PANEL_Y + 38, m->side ? "AIR UNIT" : "GOGGLES", t->accent);
    for (int i = 0, at = x + 24; i < n_tabs; i++) {
        const char *name = fpvos_menu_tab_name(tabs[i]);
        const int wide = text(s, fs, at, PANEL_Y + 82, name, tabs[i] == tab ? t->text : t->quiet);
        if (tabs[i] == tab) rect(s, at, PANEL_Y + 92, wide, 4, t->data, 255);
        at += wide + 40;
    }
    for (int i = 0; i < shown; i++) {
        const fpvos_menu_row *r = &rows[first + i];
        const int y = list + i * ROW_H, base = y + 29, on = first + i == sel;
        if (r->heading) {
            text(s, fs, x + 24, base, r->name, t->accent);
            rect(s, x + 24, y + ROW_H - 3, PANEL_W - 48, 2, t->quiet, 110);
            continue;
        }
        if (on) rect(s, x, y, PANEL_W, ROW_H, t->data, 55), rect(s, x, y, 6, ROW_H, t->accent, 255);
        text(s, fs, x + 24, base, r->name, r->disabled ? t->quiet : t->text);
        if (on && m->stage == FPVOS_MENU_EDIT) {
            /* the choice that OK would set; starred while it is not the one in force */
            fpvos_menu_choices c;
            fpvos_menu_list(m, w, r->id, &c);
            if (m->choice >= 0 && m->choice < c.n) {
                char value[32];
                snprintf(value, sizeof value, "< %s%s >", c.label[m->choice], m->choice != c.current ? " *" : "");
                text_right(s, fs, x + PANEL_W - 24, base, value, t->accent);
                continue;
            }
        }
        text_right(s, fs, x + PANEL_W - 24, base, r->value, r->disabled ? t->quiet : t->data);
    }
    if (first > 0) text_right(s, fs, x + PANEL_W - 24, PANEL_Y + 38, "more above", t->quiet);
    else if (first + shown < n) text_right(s, fs, x + PANEL_W - 24, PANEL_Y + 38, "more below", t->quiet);
    if (reason) text(s, fs, x + 24, list + shown * ROW_H + 34, reason, t->warn);
}
