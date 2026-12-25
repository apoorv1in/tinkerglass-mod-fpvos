/*
 * fpvos_hud.c — see fpvos_hud.h. Call it only when a value changes: a frame
 * touches the whole picture.
 *
 * The two side panels are fpvOS's "canopy" HUD, ported from kestrel-gnd
 * (github.com/gehee/kestrel-gnd, GPL-3.0): geometry, colours, transparency,
 * readings, icons and animations from hud/hud_canopy.cpp, hud/vec_icons.cpp,
 * ui/canopy.hpp, ui/canopy_slots.cpp, ui/hud_battery.cpp, ui/hud_theme.cpp
 * and render/canvas_gles.cpp, drawn here by the CPU instead of by OpenGL.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "fpvos_hud.h"
#include "fpvos_channels.h"
#include "osd_font_bf.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* small and mid: the menu's. The others are fpvOS's HUD sizes (Chakra Petch 40/64 of its text cell). */
enum { F_SMALL, F_MID, F_LABEL, F_NOTE, F_ROW, F_UNIT, F_STATE, F_BIG, F_N };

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

/* what moves on its own: times in microseconds of the caller's clock */
typedef struct {
    int ever, present, linked_prev;
    uint64_t down_us, link_up, link_down;          /* presence and the link sweep */
    int arm_prev;                                  /* -2: none read yet */
    uint64_t arm_change, warn_since, heat_since, rec_since, standby_change;
    int standby_prev;
    char tag_shown[16], tag_old[16];
    float edge_a;
    int edge_level;
    uint64_t edge_since, last_us;
    fpvos_hud_data held;                           /* the last readings while linked */
} anim_t;

#define MAP_Y0  (FPVOS_HUD_H / 2)
#define MAP_N   (FPVOS_HUD_W * (FPVOS_HUD_H - MAP_Y0))
#define MAP_OUT 0xffffffffu

struct fpvos_hud {
    font_t font[F_N];
    uint8_t *osd;    /* osd_fpvos.bin (tools/hud/osd_fpvos), or NULL */
    size_t osd_size;
    anim_t anim;
    uint32_t *map; /* per screen pixel of the lower half: where in the flat panel, 1/16 pixel, x low and y high */
    uint32_t wing[WING_W * WING_H];
    /* each panel as last projected, kept while its flat picture stays the same: the projection is the costly part */
    uint32_t drawn[2][WING_W * WING_H], shown[MAP_N];
    uint8_t have[2];
    struct { int16_t from, to; } span[2][FPVOS_HUD_H - MAP_Y0]; /* the columns of a row the panel reaches */
};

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

/* 8 bytes of head, 256 x {width, advance x 64, first pixel}, then ARGB4444 pixels */
#define OSD_HEAD (8 + 256 * 8)

static void load_osd(fpvos_hud *h, const char *dir) {
    char path[512];
    snprintf(path, sizeof path, "%s/osd_fpvos.bin", dir);
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    const long n = fseek(fp, 0, SEEK_END) ? -1 : ftell(fp);
    if (n >= OSD_HEAD && n <= (4 << 20) && !fseek(fp, 0, SEEK_SET) && (h->osd = malloc((size_t)n)) != NULL) {
        if (fread(h->osd, 1, (size_t)n, fp) == (size_t)n && !memcmp(h->osd, "FOSD", 4) && le32(h->osd + 4) == 54u)
            h->osd_size = (size_t)n;
        else
            free(h->osd), h->osd = NULL;
    }
    fclose(fp);
}

static void make_map(fpvos_hud *h);

fpvos_hud *fpvos_hud_open(const char *font_dir) {
    static const char *const names[F_N] = { "small", "mid", "label", "note", "row", "unit", "state", "big" };
    fpvos_hud *h = calloc(1, sizeof *h);
    for (int i = 0; h && i < F_N; i++)
        if (load_font(&h->font[i], font_dir, names[i])) { fpvos_hud_close(h); return NULL; }
    if (h) {
        load_osd(h, font_dir);
        h->anim.arm_prev = -2;
        h->map = malloc(sizeof *h->map * MAP_N);
        if (!h->map) { fpvos_hud_close(h); return NULL; }
        make_map(h);
    }
    return h;
}

void fpvos_hud_close(fpvos_hud *h) {
    if (!h) return;
    for (int i = 0; i < F_N; i++) free(h->font[i].blob);
    free(h->osd);
    free(h->map);
    free(h);
}

/* source over destination, straight alpha */
static void blend(uint32_t *d, uint32_t rgb, unsigned a) {
    if (!a) return;
    const uint32_t s = *d;
    /* onto nothing, or solid: no mixing (the panel ground is most of what is drawn) */
    if (!(s >> 24) || a >= 255) { *d = (rgb & 0xffffffu) | (uint32_t)a << 24; return; }
    const unsigned dw = (s >> 24) * (255 - a) / 255, oa = a + dw;
    uint32_t out = (uint32_t)oa << 24;
    for (int sh = 0; sh < 24; sh += 8)
        out |= ((((rgb >> sh) & 255) * a + ((s >> sh) & 255) * dw + oa / 2) / oa) << sh;
    *d = out;
}

static void pixel(surf_t s, int x, int y, uint32_t rgb, unsigned a) {
    if (x >= 0 && x < s.w && y >= 0 && y < s.h) blend(&s.px[y * s.w + x], rgb, a);
}

/* how much of the pixel [p, p + 1] lies in [from, to], 0 to 1 */
static float cover(int p, float from, float to) {
    const float c = fminf((float)p + 1, to) - fmaxf((float)p, from);
    return c > 0 ? c : 0;
}

/* a bar whose ends lean by `lean` pixels over its height, its ends smoothed */
static void slant(surf_t s, int x, int y, int w, int h, int lean, uint32_t rgb, unsigned a) {
    for (int j = 0; j < h; j++) {
        const float left = (float)x + (lean ? (float)lean * ((float)(h - j) - 0.5f) / (float)h : 0), right = left + (float)w;
        for (int i = (int)left; (float)i < right; i++) pixel(s, i, y + j, rgb, (unsigned)((float)a * cover(i, left, right) + 0.5f));
    }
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

/* ---- fpvOS's canopy: two panels drawn flat, then turned in perspective ----
 *
 * Positions are kestrel-gnd's: x in design units inward from the panel's own
 * screen edge, y down its 1200x620 frame. One pixel of the flat panel is one
 * screen pixel at the panel's outer edge.
 */

#define FRAME_END 252.0f
#define BLEED     60.0f
#define EDGE      14.0f
#define RAIL_A    0.8f
#define UNIT_X    (10.0f * 1.0891f) /* fpvOS's gap of 10 rows, in columns */
#define BULLET    "\x95"

#define REST  0xa9b4bdu
#define AMBER 0xffb826u
#define RED   0xff4d40u

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

static uint32_t scale_rgb(uint32_t c, float k) {
    k = clamp01(k);
    return (uint32_t)((float)(c >> 16 & 255) * k + 0.5f) << 16 | (uint32_t)((float)(c >> 8 & 255) * k + 0.5f) << 8 |
           (uint32_t)((float)(c & 255) * k + 0.5f);
}

/* flat panel x of a design column; the right panel is mirrored, its glyphs are not */
static float fx_of(int right, float x) { return (right ? WING_X1 - x : x - WING_X0) * KX; }
static float fy_of(float y) { return (y - WING_Y0) * KY; }

/* how much of the pixel at `p` lies in [from, to], with fpvOS's 1.2 pixel feather outside */
static float feather(float p, float from, float to) {
    return clamp01((fminf(p - from, to - p) + 0.6f) / 1.2f);
}

static void fill(surf_t s, float x0, float y0, float x1, float y1, uint32_t rgb, float a) {
    for (int j = (int)floorf(y0 - 1); j <= (int)y1 + 1; j++) {
        const float cy = feather((float)j + 0.5f, y0, y1);
        if (cy <= 0) continue;
        for (int i = (int)floorf(x0 - 1); i <= (int)x1 + 1; i++) {
            const float cx = feather((float)i + 0.5f, x0, x1);
            if (cx > 0) pixel(s, i, j, rgb, (unsigned)(255.0f * a * cx * cy + 0.5f));
        }
    }
}

static int advance(const font_t *f, const char *s) { return text_width(f, s); }

/* fpvOS steps past a number as if every digit were a 0, so what follows holds still */
static int number_advance(const font_t *f, const char *s) {
    char ref[32];
    size_t i = 0;
    for (; s[i] && i < sizeof ref - 1; i++) ref[i] = s[i] >= '0' && s[i] <= '9' ? '0' : s[i];
    ref[i] = 0;
    return text_width(f, ref);
}

/* glyphs with no outline or shadow, as fpvOS draws them; `from`..`to` is the fraction of the word shown */
static void glyphs(surf_t s_, const font_t *f, float x, float base, const char *s, uint32_t rgb, float from, float to) {
    const uint8_t *data = f->blob + 16 + f->count * 20;
    const int top = (int)lroundf(base) - f->ascent, x0 = (int)lroundf(x);
    const int word = text_width(f, s);
    const int lo = from <= 0 ? -100000 : x0 + (int)lroundf((float)word * from);
    const int hi = to >= 1 ? 100000 : x0 + (int)lroundf((float)word * to);
    int pen = x0;
    for (; *s; s++) {
        const uint8_t *g = glyph(f, (uint8_t)*s);
        if (!g) continue;
        const int w = (int)le16(g + 4), h = (int)le16(g + 6);
        const int xo = (int16_t)le16(g + 8), yo = (int16_t)le16(g + 10);
        const uint32_t off = le32(g + 16);
        if ((size_t)(data - f->blob) + off + (size_t)w * h <= f->size)
            for (int j = 0; j < h; j++)
                for (int i = 0; i < w; i++) {
                    const int px = pen + xo + i;
                    if (px >= lo && px < hi) pixel(s_, px, top + yo + j, rgb, data[off + j * w + i]);
                }
        pen += (int)le16(g + 12);
    }
}

/* text `x` design columns in from the panel's edge (its own edge-side end there), baseline at design `y` */
static void wtext(surf_t s, const font_t *f, int right, float x, float y, const char *str, uint32_t rgb) {
    glyphs(s, f, fx_of(right, x) - (right ? (float)advance(f, str) : 0), fy_of(y), str, rgb, 0, 1);
}

/* the panel ground: a blade, full height for most of its length, then a short point */
static void wedge(surf_t s, int right, uint32_t rgb, float k) {
    static const float X[] = { -BLEED, 156, 252, 300 }, TOP[] = { 462, 462, 462, 526 };
    static const float BOT[] = { 590, 590, 590, 526 }, A[] = { 0.66f, 0.34f, 0.11f, 0.0f };
    if (k <= 0) return;
    for (int i = 0; i < s.w; i++) {
        const float x = right ? WING_X1 - ((float)i + 0.5f) / KX : WING_X0 + ((float)i + 0.5f) / KX;
        int n = 0;
        while (n < 3 && x > X[n + 1]) n++;
        if (n == 3) continue;
        const float t = (x - X[n]) / (X[n + 1] - X[n]);
        const float top = fy_of(TOP[n] + t * (TOP[n + 1] - TOP[n])), bot = fy_of(BOT[n] + t * (BOT[n + 1] - BOT[n]));
        const float a = 255.0f * k * (A[n] + t * (A[n + 1] - A[n]));
        for (int j = (int)top - 1; j <= (int)bot + 1; j++) {
            const float c = feather((float)j + 0.5f, top, bot);
            if (c > 0) pixel(s, i, j, rgb, (unsigned)(a * c + 0.5f));
        }
    }
}

/*
 * A rail from design x0 to x1: flat from the edge to half way, then easing out
 * into the point. `front` is where the arm wipe has got to: `head` nearer the
 * edge, `tail` beyond it. `reach` is how far the link sweep has run it in.
 */
typedef struct { float front, reach, dim; uint32_t head, tail; } rail_t;

static void rail(surf_t s, int right, float x0, float x1, float y, const rail_t *r) {
    if (x1 > r->reach) x1 = r->reach;
    if (x0 >= x1) return;
    const float thick = 2.2f * KY, mid = fy_of(y);
    for (int i = 0; i < s.w; i++) {
        const float x = right ? WING_X1 - ((float)i + 0.5f) / KX : WING_X0 + ((float)i + 0.5f) / KX;
        const float end = feather(x * KX, x0 * KX, x1 * KX);
        if (end <= 0) continue;
        const float t = x > FRAME_END / 2 ? clamp01((x - FRAME_END / 2) / (FRAME_END / 2)) : 0.0f;
        const float a = RAIL_A * (1.0f - t * t) * r->dim * end;
        const uint32_t rgb = x < r->front ? r->head : r->tail;
        for (int j = (int)(mid - thick); j <= (int)(mid + thick) + 1; j++) {
            const float c = feather((float)j + 0.5f, mid - thick / 2, mid + thick / 2);
            if (c > 0) pixel(s, i, j, rgb, (unsigned)(255.0f * a * c + 0.5f));
        }
    }
}

/*
 * fpvOS's segment track from design x0 to x1: blocks and gaps 10:3, shrinking
 * by a third from the screen edge inward; lit ones fade from `hi` to `lo`,
 * the rest stay faintly there.
 */
static void track(surf_t s, int right, float x0, float x1, float y, float h, int segs, float level, uint32_t rgb,
                  float lo, float hi, float reveal) {
    if (reveal <= 0 || x1 <= x0) return;
    int shown = (int)(reveal * (float)segs + 0.5f);
    shown = shown < 1 ? 1 : shown > segs ? segs : shown;
    const float pitch = (x1 - x0) / ((float)segs * (1.0f - 0.32f / 2)), w = pitch * 10.0f / 13.0f, gap = pitch * 3.0f / 13.0f;
    const int lit = (int)(clamp01(level) * (float)segs + 0.5f);
    float x = x0;
    for (int i = 0; i < shown; i++) {
        const float t = (float)i / (float)(segs - 1), sc = 1.0f - 0.32f * t;
        const float sw = w * sc, sh = h * sc, a = i < lit ? hi - (hi - lo) * t : 0.13f;
        const float ex = fx_of(right, x), fx = fx_of(right, x + sw), top = fy_of(y + (h - sh) * 0.5f);
        fill(s, fminf(ex, fx), top, fmaxf(ex, fx), top + sh * KY, rgb, a);
        x += sw + gap * sc;
    }
}

/* ---- fpvOS's row icons, stroked as hud/vec_icons.cpp draws them ---- */

enum { ICON_DRONE, ICON_GOGGLES, ICON_DISTANCE };

typedef struct { float x0, y0, x1, y1, w; } seg_t;
typedef struct { seg_t at[64]; int n; } strokes_t;

static void stroke(strokes_t *k, float x0, float y0, float x1, float y1, float w) {
    if (k->n < 64) k->at[k->n++] = (seg_t){ x0, y0, x1, y1, w };
}

static void arc(strokes_t *k, float cx, float cy, float r, float from, float to, int n, float w) {
    for (int i = 0; i < n; i++) {
        const float a = from + (to - from) * (float)i / (float)n, b = from + (to - from) * (float)(i + 1) / (float)n;
        stroke(k, cx + r * cosf(a), cy + r * sinf(a), cx + r * cosf(b), cy + r * sinf(b), w);
    }
}

/* the icon's ink box in its 32 x 32 design space */
static void icon_strokes(int which, strokes_t *k, float box[4]) {
    const float pi = 3.14159265f;
    k->n = 0;
    if (which == ICON_DRONE) {
        box[0] = box[1] = 2.1f, box[2] = box[3] = 27.8f;
        stroke(k, 10.5f, 10.5f, 21.5f, 21.5f, 2.6f);
        stroke(k, 21.5f, 10.5f, 10.5f, 21.5f, 2.6f);
        for (int i = 0; i < 4; i++) arc(k, i & 1 ? 24.5f : 7.5f, i & 2 ? 24.5f : 7.5f, 4.2f, 0, 2 * pi, 12, 2.4f);
    } else if (which == ICON_GOGGLES) {
        box[0] = 1.2f, box[1] = 9.2f, box[2] = 29.6f, box[3] = 13.6f;
        for (int i = 0; i < 2; i++) {
            const float x = i ? 17.4f : 2.4f, y = 10.4f, w = 12.2f, h = 11.2f, r = 4.0f;
            arc(k, x + w - r, y + r, r, -pi / 2, 0, 4, 2.4f);
            stroke(k, x + w, y + r, x + w, y + h - r, 2.4f);
            arc(k, x + w - r, y + h - r, r, 0, pi / 2, 4, 2.4f);
            stroke(k, x + w - r, y + h, x + r, y + h, 2.4f);
            arc(k, x + r, y + h - r, r, pi / 2, pi, 4, 2.4f);
            stroke(k, x, y + h - r, x, y + r, 2.4f);
            arc(k, x + r, y + r, r, pi, 3 * pi / 2, 4, 2.4f);
            stroke(k, x + r, y, x + w - r, y, 2.4f);
        }
        stroke(k, 14.6f, 16, 17.4f, 16, 2.4f);
    } else {
        box[0] = 2.4f, box[1] = 8.8f, box[2] = 27.2f, box[3] = 14.4f;
        stroke(k, 3.6f, 10, 3.6f, 22, 2.4f);
        stroke(k, 28.4f, 10, 28.4f, 22, 2.4f);
        stroke(k, 3.6f, 16, 28.4f, 16, 2.2f);
        stroke(k, 10.6f, 11.6f, 6.4f, 16, 2.2f);
        stroke(k, 6.4f, 16, 10.6f, 20.4f, 2.2f);
        stroke(k, 21.4f, 11.6f, 25.6f, 16, 2.2f);
        stroke(k, 25.6f, 16, 21.4f, 20.4f, 2.2f);
    }
}

#define ICON_H 14.0f           /* rows */
#define ICON_W (14.0f * 1.089f * 1.35f) /* the slot both rows share, in columns */

/* centred in the slot whose edge-side end is `x`, the slot's middle at design `y` */
static void icon(surf_t s, int right, float x, float y, int which, uint32_t rgb) {
    strokes_t k;
    float box[4];
    icon_strokes(which, &k, box);
    const float slot = ICON_W * KX;
    float h = ICON_H * KY, w = h * box[2] / box[3];
    if (w > slot) w = slot, h = w * box[3] / box[2];
    const float left = fx_of(right, x) - (right ? slot : 0) + (slot - w) / 2, top = fy_of(y) - h / 2, sc = h / box[3];
    for (int j = (int)top - 1; j <= (int)(top + h) + 1; j++)
        for (int i = (int)left - 1; i <= (int)(left + w) + 1; i++) {
            const float u = ((float)i + 0.5f - left) / sc + box[0], v = ((float)j + 0.5f - top) / sc + box[1];
            float cover_ = 0;
            for (int n = 0; n < k.n; n++) {
                const seg_t *g = &k.at[n];
                const float dx = g->x1 - g->x0, dy = g->y1 - g->y0, len = dx * dx + dy * dy;
                const float t = len > 0 ? clamp01(((u - g->x0) * dx + (v - g->y0) * dy) / len) : 0;
                const float d = hypotf(u - g->x0 - t * dx, v - g->y0 - t * dy);
                const float c = clamp01((g->w / 2 - d) * sc + 0.5f);
                if (c > cover_) cover_ = c;
            }
            if (cover_ > 0) pixel(s, i, j, rgb, (unsigned)(255.0f * cover_ + 0.5f));
        }
}

/*
 * kestrel-gnd's canopy projection (ui/projective.hpp): each panel is slanted
 * 3.4 degrees, yawed 0.26 rad about a vertical axis so its outer end comes
 * towards the eye, and seen in perspective. Inverse mapping, worked out once.
 */
static void make_map(fpvos_hud *h) {
    uint32_t *map = h->map;
    const float D = 3.2f, fh = tanf(0.785f / 2) * D, fw = fh * FPVOS_HUD_W / FPVOS_HUD_H;
    const float ct = cosf(0.26f), st = sinf(0.26f), tx = fw - 0.02f;
    const float ex = tx * D / (ct * D + tx * st), mag = D / (D - st * ex);
    const float UX = fw * 2 / 1200 / mag, U = fh * 2 / 620 / mag, BY = (-fh + 0.02f) / mag;
    const float py = BY + (620 - 12 - 502) * U;
    for (int Y = MAP_Y0; Y < FPVOS_HUD_H; Y++)
        for (int X = 0; X < FPVOS_HUD_W; X++) {
            const int right = X >= FPVOS_HUD_W / 2;
            const float yaw_sin = right ? -st : st, angle = right ? -0.05934f : 0.05934f;
            const float px = right ? ex - 56 * UX : -ex + 56 * UX, ca = cosf(angle), sa = sinf(angle);
            const float u = ((X + 0.5f) / FPVOS_HUD_W - 0.5f) * 2 * fw;
            const float v = (0.5f - (Y + 0.5f) / FPVOS_HUD_H) * 2 * fh;
            const float sx = u * D / (ct * D - u * yaw_sin), sy = v * (D + sx * yaw_sin) / D;
            const float mx = px + (sx - px) * ca + (sy - py) * sa;
            const float my = py - (sx - px) * sa + (sy - py) * ca;
            const float x = right ? (ex - mx) / UX : (mx + ex) / UX, y = 620 - 12 - (my - BY) / U;
            const float ox = fx_of(right, x) - 0.5f, oy = fy_of(y) - 0.5f;
            const int in = ox >= 0 && oy >= 0 && ox < WING_W - 1 && oy < WING_H - 1;
            map[(Y - MAP_Y0) * FPVOS_HUD_W + X] = in ? (uint32_t)(ox * 16) | (uint32_t)(oy * 16) << 16 : MAP_OUT;
        }
    for (int right = 0; right < 2; right++)
        for (int Y = 0; Y < FPVOS_HUD_H - MAP_Y0; Y++) {
            int from = right ? FPVOS_HUD_W / 2 : 0, to = from + FPVOS_HUD_W / 2;
            while (from < to && map[Y * FPVOS_HUD_W + from] == MAP_OUT) from++;
            while (to > from && map[Y * FPVOS_HUD_W + to - 1] == MAP_OUT) to--;
            h->span[right][Y].from = (int16_t)from, h->span[right][Y].to = (int16_t)to;
        }
}

/* the flat panel in h->wing, sampled premultiplied, onto its half of the lower screen */
static void project_wing(fpvos_hud *h, uint32_t *screen, int right) {
    const uint32_t *wing = h->wing;
    if (!h->have[right] || memcmp(h->drawn[right], wing, sizeof h->wing)) {
        memcpy(h->drawn[right], wing, sizeof h->wing);
        h->have[right] = 1;
        for (int Y = 0; Y < FPVOS_HUD_H - MAP_Y0; Y++)
            for (int X = h->span[right][Y].from; X < h->span[right][Y].to; X++) {
                uint32_t *d = &h->shown[Y * FPVOS_HUD_W + X];
                const uint32_t m = h->map[Y * FPVOS_HUD_W + X];
                *d = 0;
                if (m == MAP_OUT) continue;
                const unsigned ix = (m & 0xffff) >> 4, iy = m >> 20, dx = m & 15, dy = m >> 16 & 15;
                const uint32_t *p = &wing[iy * WING_W + ix];
                const uint32_t c0 = p[0], c1 = p[1], c2 = p[WING_W], c3 = p[WING_W + 1];
                if (!((c0 | c1 | c2 | c3) >> 24)) continue;
                const unsigned w0 = (16 - dx) * (16 - dy), w1 = dx * (16 - dy), w2 = (16 - dx) * dy, w3 = dx * dy;
                const unsigned a0 = w0 * (c0 >> 24), a1 = w1 * (c1 >> 24), a2 = w2 * (c2 >> 24), a3 = w3 * (c3 >> 24);
                const unsigned a = a0 + a1 + a2 + a3;
                if (a < 256) continue;
                /* one colour in all four, as over the ground and inside a shape: only the alpha is mixed */
                if (!(((c0 ^ c1) | (c0 ^ c2) | (c0 ^ c3)) & 0xffffff)) {
                    *d = (c0 & 0xffffff) | ((a + 128) >> 8) << 24;
                    continue;
                }
                const uint32_t half = a >> 9;
                const unsigned r = (a0 * (c0 >> 16 & 255) >> 8) + (a1 * (c1 >> 16 & 255) >> 8) +
                                   (a2 * (c2 >> 16 & 255) >> 8) + (a3 * (c3 >> 16 & 255) >> 8);
                const unsigned g = (a0 * (c0 >> 8 & 255) >> 8) + (a1 * (c1 >> 8 & 255) >> 8) +
                                   (a2 * (c2 >> 8 & 255) >> 8) + (a3 * (c3 >> 8 & 255) >> 8);
                const unsigned b = (a0 * (c0 & 255) >> 8) + (a1 * (c1 & 255) >> 8) + (a2 * (c2 & 255) >> 8) +
                                   (a3 * (c3 & 255) >> 8);
                *d = ((r * 256 + half) / a) << 16 | ((g * 256 + half) / a) << 8 | (b * 256 + half) / a |
                     ((a + 128) >> 8) << 24;
            }
    }
    /* the screen is clear here and the two panels do not overlap */
    for (int Y = 0; Y < FPVOS_HUD_H - MAP_Y0; Y++) {
        const int from = h->span[right][Y].from, to = h->span[right][Y].to;
        if (to > from)
            memcpy(screen + (Y + MAP_Y0) * FPVOS_HUD_W + from, h->shown + Y * FPVOS_HUD_W + from, (size_t)(to - from) * 4);
    }
}

/* ---- the flight controller's OSD ---- */

#define OSD_CW 36 /* a font dot is 3 x 3: the 53 x 20 cells fill the panel */
#define OSD_CH 54

static int osd_dot(int c, int x, int y) { /* 0 black, 2 white, else clear */
    return OSD_FONT_BF[c][(y * 12 + x) >> 2] >> (6 - 2 * (x & 3)) & 3;
}

static float osd_edge(float v) { /* an edge about 1.4 dots wide */
    v = (v - 0.5f) * 2.1f + 0.5f;
    return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
}

/* a character enlarged with smooth edges, straight alpha; made when first shown */
static const uint32_t *osd_glyph(int c) {
    static uint32_t glyph[256][OSD_CH * OSD_CW];
    static uint8_t made[256];
    if (made[c]) return glyph[c];
    for (int y = 0; y < OSD_CH; y++) {
        const float v = ((float)y + 0.5f) / 3.0f + 0.5f; /* (1 more than the dot's middle: never negative) */
        const int y1 = (int)v;
        const float fy = v - (float)y1;
        for (int x = 0; x < OSD_CW; x++) {
            const float u = ((float)x + 0.5f) / 3.0f + 0.5f;
            const int x1 = (int)u;
            const float fx = u - (float)x1;
            float white = 0.0f, ink = 0.0f;
            for (int i = 0; i < 4; i++) {
                int px = i & 1 ? x1 : x1 - 1, py = i & 2 ? y1 : y1 - 1;
                px = px < 0 ? 0 : px > 11 ? 11 : px; /* the cell's rim goes on: the next character joins */
                py = py < 0 ? 0 : py > 17 ? 17 : py;
                const float part = (i & 1 ? fx : 1.0f - fx) * (i & 2 ? fy : 1.0f - fy);
                const int d = osd_dot(c, px, py);
                if (d == 2) white += part;
                if (d == 2 || d == 0) ink += part;
            }
            white = osd_edge(white);
            ink = osd_edge(ink);
            if (ink < white) ink = white;
            const uint32_t grey = ink > 0.0f ? (uint32_t)(255.0f * white / ink + 0.5f) : 0u;
            glyph[c][y * OSD_CW + x] = (uint32_t)(255.0f * ink + 0.5f) << 24 | grey * 0x010101u;
        }
    }
    made[c] = 1;
    return glyph[c];
}

/* whether one of the HUD's panels is under any of this rectangle (the warning glow at the edges does not count) */
static int under_panel(const fpvos_hud *h, int x, int y, int w, int height) {
    for (int Y = y < MAP_Y0 ? MAP_Y0 : y; Y < y + height && Y < FPVOS_HUD_H; Y++)
        for (int side = 0; side < 2; side++) {
            if (!h->have[side]) continue;
            const int r = Y - MAP_Y0;
            const int from = x > h->span[side][r].from ? x : h->span[side][r].from;
            const int to = x + w < h->span[side][r].to ? x + w : h->span[side][r].to;
            for (int X = from; X < to; X++)
                if (h->shown[r * FPVOS_HUD_W + X] >> 24 > 16) return 1; /* (the ground's faint tips are free) */
        }
    return 0;
}

/* the codes that are plain text in Betaflight's table; every other code there is a symbol and keeps its own picture */
static int osd_is_text(int c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c && strchr(".,:-/%+()?!", c)); }

/* a letter or figure for the HD styles: the HUD's font, centred in the cell, with a black rim 2 px wide */
static const uint32_t *osd_text_glyph(const font_t *f, int small, int c) {
    static uint32_t cache[2][128][OSD_CH * OSD_CW];
    static uint8_t made[2][128];
    if (made[small][c]) return cache[small][c];
    const uint8_t *g = glyph(f, (uint32_t)c), *cap = glyph(f, 'H');
    if (!g || !cap) return NULL;
    const uint8_t *data = f->blob + 16 + f->count * 20;
    const int w = (int)le16(g + 4), h = (int)le16(g + 6), yo = (int16_t)le16(g + 10);
    const uint32_t off = le32(g + 16);
    if ((size_t)(data - f->blob) + off + (size_t)w * h > f->size) return NULL;
    const int wide = w > OSD_CW - 4 ? OSD_CW - 4 : w; /* (W and M are narrowed to their cell) */
    const int left = (OSD_CW - wide) / 2;
    const int top = (OSD_CH - (int)le16(cap + 6)) / 2 + yo - (int16_t)le16(cap + 10);
    uint8_t fill[OSD_CH][OSD_CW] = { { 0 } };
    for (int y = 0; y < h; y++)
        for (int x = 0; x < wide; x++)
            if (top + y >= 0 && top + y < OSD_CH) fill[top + y][left + x] = data[off + y * w + x * w / wide];
    for (int y = 0; y < OSD_CH; y++)
        for (int x = 0; x < OSD_CW; x++) {
            unsigned rim = 0;
            for (int j = -2; j <= 2; j++)
                for (int i = -2; i <= 2; i++)
                    if (i * i + j * j <= 5 && y + j >= 0 && y + j < OSD_CH && x + i >= 0 && x + i < OSD_CW && fill[y + j][x + i] > rim)
                        rim = fill[y + j][x + i];
            const unsigned white = fill[y][x], ink = white + rim * (255 - white) / 255 * 7 / 8;
            const unsigned grey = ink ? white * 255 / ink : 0;
            cache[small][c][y * OSD_CW + x] = (uint32_t)ink << 24 | grey * 0x010101u;
        }
    made[small][c] = 1;
    return cache[small][c];
}

/* fpvOS's own OSD: cells that touch are one run, laid out with each letter's width from the run's first cell */
static int fp_advance(const fpvos_hud *f, int c) { return (int)(le16(f->osd + 8 + c * 8 + 2) + 32) / 64; }

static void fp_cell(const surf_t s, const fpvos_hud *f, int c, int x0, int y0, int shadow) {
    const uint8_t *e = f->osd + 8 + c * 8;
    const int w = (int)le16(e);
    const size_t at = OSD_HEAD + (size_t)le32(e + 4) * 2;
    if (at + (size_t)w * OSD_CH * 2 > f->osd_size) return;
    for (int y = 0; y < OSD_CH; y++)
        for (int x = 0; x < w; x++) {
            const unsigned p = le16(f->osd + at + (size_t)(y * w + x) * 2), a = (p >> 12) * 17u;
            if (!a) continue;
            if (shadow)
                pixel(s, x0 + x + 2, y0 + y + 2, 0, a * 140u / 255u);
            else
                pixel(s, x0 + x, y0 + y, (p >> 8 & 15u) * 17u << 16 | (p >> 4 & 15u) * 17u << 8 | (p & 15u) * 17u, a * 235u / 255u);
        }
}

static int fp_text(int c) { return c >= 0x21 && c <= 0x5f && c != '$'; }

static void fp_osd(const fpvos_hud *h, const fpvos_hud *f, const surf_t s, const ar8030_osd_screen *o, int x0, int y0) {
    for (int r = 0; r < AR8030_OSD_ROWS; r++)
        for (int c = 0; c < AR8030_OSD_COLS;) {
            if (!o->cell[r][c] || o->cell[r][c] == ' ') { c++; continue; }
            int run[AR8030_OSD_COLS], n = 0, width = 0;
            const int left = x0 + c * OSD_CW, top = y0 + r * OSD_CH;
            for (; c < AR8030_OSD_COLS; c++) {
                const int v = o->cell[r][c] & 255;
                if (!v || v == ' ') { /* one space between two words stays in the run */
                    if (v != ' ' || !n || !fp_text(run[n - 1]) || c + 1 >= AR8030_OSD_COLS || !fp_text(o->cell[r][c + 1])) break;
                }
                run[n++] = v;
                width += fp_advance(f, v);
            }
            if (h && under_panel(h, left, top, width, OSD_CH)) continue;
            for (int pass = 1; pass >= 0; pass--) /* the whole run's shadow first */
                for (int i = 0, x = left; i < n; x += fp_advance(f, run[i++]))
                    fp_cell(s, f, run[i], x, top, pass);
        }
}

void fpvos_hud_osd(const fpvos_hud *h, const fpvos_hud *fonts, int style, uint32_t *px, const ar8030_osd_screen *o) {
    const surf_t s = { px, FPVOS_HUD_W, FPVOS_HUD_H };
    const int x0 = (FPVOS_HUD_W - AR8030_OSD_COLS * OSD_CW) / 2, y0 = (FPVOS_HUD_H - AR8030_OSD_ROWS * OSD_CH) / 2;
    if (style == FPVOS_OSD_FPVOS && fonts && fonts->osd) {
        fp_osd(h, fonts, s, o, x0, y0);
        return;
    }
    for (int r = 0; r < AR8030_OSD_ROWS; r++)
        for (int c = 0, end = 0, hidden = 0; c < AR8030_OSD_COLS; c++) {
            const int v = o->cell[r][c];
            if (!v || v == ' ') continue;
            /* a word or a number goes as a whole: half of one would read as another value */
            if (h && c >= end) {
                for (end = c; end < AR8030_OSD_COLS && o->cell[r][end] && o->cell[r][end] != ' '; end++) {}
                hidden = under_panel(h, x0 + c * OSD_CW, y0 + r * OSD_CH, (end - c) * OSD_CW, OSD_CH);
            }
            if (hidden) continue;
            const uint32_t *g = NULL;
            if (fonts && style != FPVOS_OSD_CLASSIC && osd_is_text(v))
                g = osd_text_glyph(&fonts->font[style == FPVOS_OSD_HD_SMALL ? F_STATE : F_MID], style == FPVOS_OSD_HD_SMALL, v);
            if (!g) g = osd_glyph(v);
            for (int y = 0; y < OSD_CH; y++)
                for (int x = 0; x < OSD_CW; x++) {
                    const uint32_t p = g[y * OSD_CW + x];
                    if (p >> 24) pixel(s, x0 + c * OSD_CW + x, y0 + r * OSD_CH + y, p & 0xffffffu, p >> 24);
                }
        }
}

/* ---- the readings, as fpvOS's default layout has them ---- */

#define WARN_V_MV 3500
#define LOW_V_MV  3300

typedef struct {
    const theme_t *t;
    const fpvos_hud_data *d;
    const font_t *font;
    float dim, content;      /* link dim; content = dim x the sweep's last phase */
    float fc_dim;            /* 0.75 while the flight controller says nothing */
    int cell_mv, alert;      /* per cell; 0 none, 1 low, 2 critical */
    int blink;               /* the critical headline is in its dark half */
} view_t;

typedef struct { const char *value, *unit; int known; } figure_t;

/* the headline: a big figure at the screen edge, smaller ones inboard with a bullet before each; returns the column of
 * the first smaller one, where the state word lines up */
static float figures(surf_t s, const view_t *v, int right, const figure_t *f, int n) {
    const font_t *big = &v->font[F_BIG], *unit = &v->font[F_UNIT], *note = &v->font[F_NOTE];
    const float base = 499.1f;
    float x = EDGE, state_x = EDGE + 46;
    int any = 0, first_small = 1;
    for (int i = 0; i < n; i++) {
        const int is_big = i == 0;
        if (!is_big && !f[i].known) continue;
        const float d = v->content * (right ? 1.0f : v->fc_dim);
        if (any) {
            wtext(s, unit, right, x, base, BULLET, scale_rgb(0xffffff, v->content * 0.42f));
            x += (float)advance(unit, BULLET) / KX + UNIT_X;
        }
        any = 1;
        if (!is_big && first_small) state_x = x, first_small = 0;
        if (!f[i].known) {
            wtext(s, big, right, x, base, "--", 0x737373);
            x += (float)advance(big, "--") / KX + UNIT_X;
            continue;
        }
        const font_t *vf = is_big ? big : unit, *uf = is_big && strlen(f[i].unit) <= 2 ? unit : note;
        uint32_t vc = is_big ? scale_rgb(v->t->text, d) : scale_rgb(0xffffff, d * 0.82f);
        uint32_t uc = scale_rgb(v->t->text, d * 0.72f);
        if (is_big && !right && v->alert)
            vc = uc = scale_rgb(v->alert == 2 ? v->t->crit : v->t->warn, d * (v->blink ? 0.22f : 1.0f));
        const float va = (float)number_advance(vf, f[i].value) / KX, ua = (float)advance(uf, f[i].unit) / KX;
        if (right) {
            wtext(s, uf, right, x, base, f[i].unit, uc);
            wtext(s, vf, right, x + ua, base, f[i].value, vc);
        } else {
            wtext(s, vf, right, x, base, f[i].value, vc);
            wtext(s, uf, right, x + va, base, f[i].unit, uc);
        }
        x += va + ua + UNIT_X;
    }
    return state_x;
}

typedef struct { const char *label; float level; uint32_t colour, name; float dim; int thin; } track_t;

static void tracks(surf_t s, const view_t *v, int right, const track_t *t, float sweep) {
    const font_t *f = &v->font[F_LABEL];
    float wide = 0;
    for (int i = 0; i < 2; i++) wide = fmaxf(wide, (float)advance(f, t[i].label) / KX);
    const float from = EDGE + wide + 12.0f;
    for (int i = 0; i < 2; i++) {
        const int thin = t[i].thin;
        const float lo = i == 0 ? 0.70f : thin ? 0.55f : 0.60f, hi = thin ? 0.85f : 1.0f;
        wtext(s, f, right, EDGE, i == 0 ? 524.2f : 534.2f, t[i].label, scale_rgb(t[i].name, t[i].dim));
        track(s, right, from, 271.0f, i == 0 ? 516.0f : 530.0f, i == 0 ? 9.0f : 4.0f, thin ? 12 : 20, t[i].level,
              t[i].colour, clamp01(lo * t[i].dim), clamp01(hi * t[i].dim), sweep);
    }
}

/* a row's pieces: an icon or a text, `gap` tenths of the icon gap after what is before it */
typedef struct { int icon; const char *text; uint32_t rgb; int gap; } part_t;

/* the row at design `y`, opening with its own icon; on the right the pieces end against it */
static void row(surf_t s, const view_t *v, int right, int which, float y, const part_t *p, int n) {
    const font_t *f = &v->font[F_ROW];
    const float igap = 8.0f, base = y - 4.05f, mid = y - 8.1f;
    const uint32_t white = scale_rgb(v->t->text, v->content);
    float x = EDGE;
    icon(s, right, x, mid, which, white);
    x += ICON_W + igap;
    for (int k = 0; k < n; k++) {
        const part_t *q = &p[right ? n - 1 - k : k];
        const float w = q->text ? (float)advance(f, q->text) / KX : ICON_W;
        if (k) x += igap * (float)p[right ? n - k : k].gap / 10.0f;
        if (!q->text) icon(s, right, x, mid, q->icon, white);
        else wtext(s, f, right, x, base, q->text, q->rgb);
        x += w;
    }
}

/* fpvOS's colour for a temperature: amber from `warn`, red from `hot` */
static uint32_t temp_rgb(int c, int warn, int hot, uint32_t normal) { return c >= hot ? RED : c >= warn ? AMBER : normal; }

static int snapped_fps(int fps) {
    static const int rates[] = { 24, 25, 30, 48, 50, 60, 90, 100, 120 };
    int best = fps, delta = 2;
    for (size_t i = 0; i < sizeof rates / sizeof *rates; i++)
        if (abs(fps - rates[i]) <= delta) delta = abs(fps - rates[i]), best = rates[i];
    return best;
}

/* ---- the frame ---- */

#define WIPE_US   900000u
#define HOLD_US   1800000u
#define SWEEP_US  420000u
#define IDLE_US   800000u
#define DROP_US   1500000u
#define ANIM_US   33000 /* between frames while something moves */

/* the soonest the caller has to draw again; 0: not until a value changes */
static void again(int *next, int us) {
    if (!*next || us < *next) *next = us;
}

/* fpvOS's link warning: a glow along the top and bottom edges, fading in fast, out slowly, breathing */
static void edge_glow(uint32_t *px, anim_t *a, uint64_t now, int level, int *next) {
    static const float INSET[] = { 0.0f, 0.04f, 0.12f, 0.45f, 1.0f }, ALPHA[] = { 1.0f, 1.0f, 0.55f, 0.18f, 0.0f };
    float dt = a->last_us && now > a->last_us ? (float)(now - a->last_us) / 1e6f : 1.0f / 30.0f;
    if (dt > 0.1f) dt = 0.1f;
    if ((a->edge_a <= 0.001f || a->edge_a >= 0.999f) && dt > 1.0f / 30.0f) dt = 1.0f / 30.0f;
    if (level && !a->edge_level) a->edge_since = now;
    const float target = level ? 1.0f : 0.0f, step = dt / (level ? 0.15f : 0.60f);
    a->edge_a = a->edge_a < target ? fminf(target, a->edge_a + step) : fmaxf(target, a->edge_a - step);
    if (level) a->edge_level = level;
    if (a->edge_a <= 0) { a->edge_level = 0; return; }
    again(next, a->edge_a != target ? ANIM_US : 125000); /* the breathing, 8 a second */
    const float t = (float)((now - a->edge_since) % 10000000u) / 1e6f;
    const float breath = floorf((0.65f + 0.35f * (0.5f + 0.5f * sinf(t * 7.54f))) * 24 + 0.5f) / 24;
    const uint32_t rgb = a->edge_level >= 2 ? RED : AMBER;
    const float depth = 0.15f * FPVOS_HUD_H, strength = 0.75f * a->edge_a * breath;
    const surf_t s = { px, FPVOS_HUD_W, FPVOS_HUD_H };
    uint16_t along[FPVOS_HUD_W];
    for (int x = 0; x < FPVOS_HUD_W; x++) {
        const float u = fabsf(((float)x + 0.5f) / FPVOS_HUD_W * 2 - 1);
        along[x] = (uint16_t)(256.0f * clamp01((0.88f - u) / (0.88f - 0.6336f)));
    }
    for (int j = 0; (float)j < depth; j++) {
        const float in = ((float)j + 0.5f) / depth;
        int k = 0;
        while (k < 3 && in > INSET[k + 1]) k++;
        const float al = ALPHA[k] + (ALPHA[k + 1] - ALPHA[k]) * (in - INSET[k]) / (INSET[k + 1] - INSET[k]);
        const unsigned row_a = (unsigned)(255.0f * strength * al);
        for (int x = 0; x < FPVOS_HUD_W; x++) {
            const unsigned al8 = row_a * along[x] >> 8;
            if (!al8) continue;
            /* mostly over nothing, which needs no blending */
            uint32_t *top = &px[j * FPVOS_HUD_W + x], *bot = &px[(FPVOS_HUD_H - 1 - j) * FPVOS_HUD_W + x];
            if (*top) pixel(s, x, j, rgb, al8);
            else *top = rgb | al8 << 24;
            if (*bot) pixel(s, x, FPVOS_HUD_H - 1 - j, rgb, al8);
            else *bot = rgb | al8 << 24;
        }
    }
}

/* a word's shown fraction once the wipe front is at design column `front` */
static float wiped(float front, float x, float w) { return w <= 0 ? 1.0f : clamp01((front - x) / w); }

int fpvos_hud_draw(fpvos_hud *h, uint32_t *px, const fpvos_hud_data *now_d, int theme, uint64_t now) {
    const theme_t *t = &THEMES[theme >= 0 && theme < FPVOS_HUD_THEMES ? theme : 0];
    const surf_t wing = { h->wing, WING_W, WING_H };
    anim_t *a = &h->anim;
    int next = 0;
    memset(px, 0, sizeof *px * FPVOS_HUD_W * FPVOS_HUD_H);

    /* whether an aircraft is there, held through 1.5 s of silence; its last readings stay while it is not */
    if (now_d->link_pct >= 0) {
        a->down_us = 0, a->present = 1, a->ever = 1;
        a->held = *now_d;
    } else if (a->present) {
        if (!a->down_us) a->down_us = now;
        if (now - a->down_us >= DROP_US) a->present = 0;
        else again(&next, 100000);
    }
    fpvos_hud_data d = a->ever ? a->held : *now_d;
    d.goggles_temp_c = now_d->goggles_temp_c, d.goggles_pct = now_d->goggles_pct;
    d.rec_s = now_d->rec_s, d.channel = now_d->channel;
    if (!a->present) d.armed = now_d->armed;

    if (a->present != a->linked_prev) {
        if (a->present) a->link_up = now;
        else a->link_down = now;
        a->linked_prev = a->present;
    }
    float idle_dim = 1, rail_dim = 1, mark = 0, f_rule = 1, f_shade = 1, f_block = 1;
    if (!a->ever) {
        /* fpvOS draws nothing before the first link; here the panels stay, dimmed, to show the HUD is there */
        idle_dim = rail_dim = 0.65f, mark = 1;
    } else if (!a->present) {
        const uint64_t e = now - a->link_down;
        idle_dim = rail_dim = 0.5f, mark = 1;
        if (e < IDLE_US) {
            again(&next, ANIM_US);
            idle_dim = rail_dim = 1 - 0.5f * fminf(1.0f, (float)e / 240000.0f);
            const float pt = ((float)e - 240000.0f) / 360000.0f;
            if (pt > 0 && pt < 1) rail_dim = 0.5f + 0.5f * sinf(pt * 3.14159265f);
            mark = clamp01(((float)e - 440000.0f) / 240000.0f);
        }
    }
    if (a->present && now - a->link_up < SWEEP_US) {
        const float e = (float)(now - a->link_up);
        again(&next, ANIM_US);
        f_rule = fminf(1.0f, e / 120000.0f);
        f_shade = clamp01((e - 120000.0f) / 140000.0f);
        f_block = clamp01((e - 260000.0f) / 160000.0f);
    }

    const int armed = d.armed == 1;
    const int fc = d.pack_mv > 0 || d.mode[0] || d.have_alt || d.speed_kmh >= 0 || d.dist_m >= 0;
    view_t v = { .t = t, .d = &d, .font = h->font, .dim = idle_dim, .content = idle_dim * f_block, .fc_dim = fc ? 1.0f : 0.75f };
    v.cell_mv = d.pack_mv > 0 && d.cells > 0 ? d.pack_mv / d.cells : 0;
    v.alert = !a->present || !v.cell_mv ? 0 : v.cell_mv <= LOW_V_MV ? 2 : v.cell_mv <= WARN_V_MV ? 1 : 0;
    v.blink = v.alert == 2 && now / 200000u % 2 == 1;
    if (v.alert == 2) again(&next, 200000);
    else if (v.alert) again(&next, 600000);

    /* arm or disarm: the rails and the state word change from one end over 0.9 s */
    if (d.armed != a->arm_prev) {
        if (armed != (a->arm_prev == 1) || a->arm_prev == -2) {
            a->arm_change = a->arm_prev == -2 ? 0 : now;
            memcpy(a->tag_old, a->tag_shown, sizeof a->tag_old);
        }
        a->arm_prev = d.armed;
    }
    float wipe = 1;
    if (a->arm_change && now - a->arm_change < WIPE_US) wipe = (float)(now - a->arm_change) / WIPE_US, again(&next, ANIM_US);
    const float span = FRAME_END + BLEED, front = armed ? -BLEED + span * wipe : FRAME_END - span * wipe;
    const uint32_t nc = armed ? t->accent : REST, oc = armed ? REST : t->accent;
    const rail_t lr = { .front = front, .reach = FRAME_END * f_rule, .dim = rail_dim, .head = armed ? nc : oc, .tail = armed ? oc : nc };
    const rail_t rr = lr;
    const font_t *fs = &h->font[F_STATE], *frow = &h->font[F_ROW];

    /* ---- the left panel: the aircraft and these goggles ---- */
    memset(h->wing, 0, sizeof h->wing);
    wedge(wing, 0, t->ground, f_shade * idle_dim);

    char volts[16] = "", amps[16] = "";
    const int shown_mv = v.cell_mv ? v.cell_mv : d.pack_mv;
    if (shown_mv > 0) snprintf(volts, sizeof volts, "%d.%02d", shown_mv / 1000, shown_mv % 1000 / 10);
    if (d.pack_mv > 0) snprintf(amps, sizeof amps, "%d.%d", d.amps_ca / 100, abs(d.amps_ca % 100) / 10);
    const figure_t lf[2] = { { volts, "V", shown_mv > 0 }, { amps, "A", d.pack_mv > 0 } };
    const float state_x = figures(wing, &v, 0, lf, 2);

    /* the top rail, broken around REC and the state word */
    const int hold = a->arm_change && now - a->arm_change < HOLD_US;
    if (hold) again(&next, 100000);
    char tagbuf[16];
    const char *tag = NULL;
    if (armed && d.flight_s >= 0 && !hold) snprintf(tagbuf, sizeof tagbuf, "%d'%02d\"", d.flight_s / 60, d.flight_s % 60), tag = tagbuf;
    else if (armed) tag = "ARMED";
    else if (d.armed == 0) tag = "DISARMED";
    if (!v.alert) a->warn_since = 0;
    else if (!a->warn_since && !(hold && armed)) a->warn_since = now;
    const char *warning = a->warn_since && !(tag && (now - a->warn_since) / 1200000u % 2 == 1)
                              ? v.alert == 2 ? "LAND NOW" : "LOW BATT" : NULL;
    if (warning) tag = warning;

    const int rec = d.rec_s >= 0;
    if (!rec) a->rec_since = 0;
    else if (!a->rec_since) a->rec_since = now;
    const float rec_word = (float)advance(frow, "REC") / KX, bar_w = 8.4f + 6.0f + rec_word;
    float lx = state_x;
    if (tag && rec) lx += bar_w + 24.0f;

    const char *old = a->tag_old[0] && !warning && wipe < 1 ? a->tag_old : NULL;
    float new_from = 0, new_to = 1, old_from = 1, old_to = 1, new_w = 0, old_w = 0;
    float gap[2][2];
    int gaps = 0;
    if (tag) {
        new_w = (float)advance(fs, tag) / KX;
        if (old) {
            old_w = (float)advance(fs, old) / KX;
            const float fn = wiped(front, lx, new_w), fo = wiped(front, lx, old_w);
            if (armed) new_to = fn, old_from = fo;
            else new_from = fn, old_from = 0, old_to = fo;
        }
        if (new_to > new_from) gap[gaps][0] = lx + new_w * new_from - 8, gap[gaps][1] = lx + new_w * new_to + 10, gaps++;
        if (old && old_to > old_from) gap[gaps][0] = lx + old_w * old_from - 8, gap[gaps][1] = lx + old_w * old_to + 10, gaps++;
        if (gaps == 2 && gap[1][0] < gap[0][0]) {
            const float x0 = gap[0][0], x1 = gap[0][1];
            gap[0][0] = gap[1][0], gap[0][1] = gap[1][1], gap[1][0] = x0, gap[1][1] = x1;
        }
        if (gaps == 2 && gap[1][0] <= gap[0][1]) gap[0][1] = fmaxf(gap[0][1], gap[1][1]), gaps = 1;
    }
    const float rec_b = tag ? lx - 14.0f : lx - 8.0f + bar_w + 18.0f;
    const float rec_a = fmaxf(0.0f, rec_b - bar_w - 18.0f), rec_x = rec_a + 8.0f;
    float from = -BLEED;
    if (rec) {
        if (rec_a > from) rail(wing, 0, from, rec_a, 456, &lr);
        from = rec_b;
    }
    for (int i = 0; i < gaps; i++) {
        if (gap[i][0] > from) rail(wing, 0, from, gap[i][0], 456, &lr);
        from = fmaxf(from, gap[i][1]);
    }
    if (from < FRAME_END) rail(wing, 0, from, FRAME_END, 456, &lr);
    if (tag) {
        const float base = 464.7f, x = fx_of(0, lx), y = fy_of(base);
        if (warning) glyphs(wing, fs, x, y, tag, scale_rgb(v.alert == 2 ? t->crit : t->warn, v.content * (v.blink ? 0.30f : 1.0f)), 0, 1);
        else {
            glyphs(wing, fs, x, y, tag, nc, new_from, new_to);
            if (old) glyphs(wing, fs, x, y, old, oc, old_from, old_to);
        }
    }
    if (!warning && wipe >= 1) snprintf(a->tag_shown, sizeof a->tag_shown, "%s", tag ? tag : "");
    if (rec) {
        again(&next, 500000);
        if ((now - a->rec_since) / 500000u % 2 == 0) {
            const float cx = fx_of(0, rec_x + 4.2f), cy = fy_of(456), rx = 4.2f * KX, ry = 4.2f * KY;
            for (int j = (int)(cy - ry) - 1; j <= (int)(cy + ry) + 1; j++)
                for (int i = (int)(cx - rx) - 1; i <= (int)(cx + rx) + 1; i++) {
                    const float r = hypotf(((float)i + 0.5f - cx) / rx, ((float)j + 0.5f - cy) / ry);
                    const float c = clamp01((1 - r) * rx + 0.5f);
                    if (c > 0) pixel(wing, i, j, scale_rgb(RED, v.content), (unsigned)(255 * c));
                }
        }
        const float wx_ = rec_x + 14.4f, f = wiped(front, wx_, rec_word), x = fx_of(0, wx_), y = fy_of(460.0f);
        if (f > 0) glyphs(wing, frow, x, y, "REC", scale_rgb(t->accent, v.content), 0, f);
        if (f < 1) glyphs(wing, frow, x, y, "REC", scale_rgb(t->text, v.content), f, 1);
    }
    rail(wing, 0, -BLEED, FRAME_END, 596, &lr);

    const float fcd = v.content * v.fc_dim;
    const uint32_t batt = v.alert == 2 ? t->crit : t->warn;
    const float cell_level = v.cell_mv > 2500 ? clamp01(((float)v.cell_mv - 3300.0f) / 900.0f) : 0;
    const track_t lt[2] = {
        { "CELL", v.alert ? fmaxf(0.12f, cell_level) : cell_level, v.alert ? batt : t->data, v.alert ? batt : t->text,
          fcd * (v.blink ? 0.22f : 1.0f), 0 },
        { "SAG", v.cell_mv ? clamp01((float)d.sag_mv / 500.0f) : 0, t->accent, t->accent, fcd, 0 },
    };
    tracks(wing, &v, 0, lt, f_block);

    const uint32_t white = scale_rgb(t->text, v.content), soft = scale_rgb(t->text, v.content * 0.68f);
    char home[24] = "", gtemp[16] = "--C", gpct[16] = "";
    part_t p[5];
    int n = 0;
    if (d.mode[0]) p[n++] = (part_t){ 0, d.mode, white, 10 };
    if (d.dist_m >= 0) {
        if (d.dist_m >= 1000) snprintf(home, sizeof home, "%d.%02dkm", d.dist_m / 1000, d.dist_m % 1000 / 10);
        else snprintf(home, sizeof home, "%dm", d.dist_m);
        p[n++] = (part_t){ 0, BULLET, soft, 10 };
        p[n++] = (part_t){ ICON_DISTANCE, NULL, 0, 10 };
        p[n++] = (part_t){ 0, home, white, 10 };
    }
    row(wing, &v, 0, ICON_DRONE, 560, p, n);
    n = 0;
    /* a processor chip runs warmer than fpvOS's 70 and 85: amber from 85, red from 95 */
    if (d.goggles_temp_c != AR8030_NO_TEMP) snprintf(gtemp, sizeof gtemp, "%dC", d.goggles_temp_c);
    p[n++] = (part_t){ 0, gtemp, d.goggles_temp_c != AR8030_NO_TEMP ? scale_rgb(temp_rgb(d.goggles_temp_c, 85, 95, t->text), v.content) : white, 10 };
    if (d.goggles_pct >= 0) {
        snprintf(gpct, sizeof gpct, "%d%%", d.goggles_pct);
        p[n++] = (part_t){ 0, gpct, scale_rgb(d.goggles_pct <= 15 ? RED : d.goggles_pct <= 25 ? AMBER : t->text, v.content), 16 };
    }
    row(wing, &v, 0, ICON_GOGGLES, 584, p, n);
    project_wing(h, px, 0);

    /* ---- the right panel: the links ---- */
    memset(h->wing, 0, sizeof h->wing);
    wedge(wing, 1, t->ground, f_shade * idle_dim);

    const float disarmed_end = EDGE + 46.0f + (float)advance(fs, "DISARMED") / KX;
    if (d.low_power != a->standby_prev) a->standby_prev = d.low_power, a->standby_change = a->ever ? now : 0;
    float standby = d.low_power == 1 ? 1.0f : 0.0f;
    const float sb_w = (float)advance(fs, "STANDBY") / KX, sb_lx = disarmed_end - sb_w;
    if (a->standby_change && now - a->standby_change < WIPE_US) {
        const float q = (float)(now - a->standby_change) / WIPE_US;
        const float f = d.low_power == 1 ? FRAME_END - span * q : -BLEED + span * q;
        standby = clamp01((sb_lx + sb_w - f) / sb_w);
        again(&next, ANIM_US);
    }
    const int hot = a->present && d.air_temp_c != AR8030_NO_TEMP && d.air_temp_c >= 90;
    if (!hot) a->heat_since = 0;
    else if (!a->heat_since) a->heat_since = now;
    if (hot) again(&next, 600000);

    if (hot) {
        const char *word = !armed && (now - a->heat_since) / 1200000u % 2 == 1 ? "CAM OFF SOON" : "VTX HOT";
        const float w = (float)advance(fs, word) / KX, x = fmaxf(EDGE, disarmed_end - w);
        const float end = 200.0f + (FRAME_END - 200.0f) * mark;
        rail(wing, 1, -BLEED, x - 8, 456, &rr);
        if (x + w + 10 < (mark > 0 ? end : FRAME_END)) rail(wing, 1, x + w + 10, mark > 0 ? end : FRAME_END, 456, &rr);
        wtext(wing, fs, 1, x, 464.7f, word, t->crit);
    } else if (mark > 0) {
        const float w = (float)advance(fs, "IDLE") / KX, x = disarmed_end - w, mid = x + w / 2;
        const float ga = mid + (x - 8 - mid) * mark, gb = mid + (x + w + 10 - mid) * mark;
        const float end = 200.0f + (FRAME_END - 200.0f) * mark;
        rail(wing, 1, -BLEED, ga, 456, &rr);
        if (gb < end) rail(wing, 1, gb, end, 456, &rr);
        wtext(wing, fs, 1, x, 464.7f, "IDLE", scale_rgb(t->quiet, mark));
    } else if (standby > 0) {
        const float ga = sb_lx + sb_w * (1 - standby) - 8 * standby, gb = sb_lx + sb_w + 10 * standby;
        rail(wing, 1, -BLEED, ga, 456, &rr);
        if (gb < FRAME_END) rail(wing, 1, gb, FRAME_END, 456, &rr);
        /* the word wipes in from its left end */
        glyphs(wing, fs, fx_of(1, sb_lx) - (float)advance(fs, "STANDBY"), fy_of(464.7f), "STANDBY", REST, 0, standby);
    } else rail(wing, 1, -BLEED, FRAME_END, 456, &rr);
    rail(wing, 1, -BLEED, FRAME_END, 596, &rr);

    char spd[16] = "", dist[16] = "";
    if (d.speed_kmh >= 0) snprintf(spd, sizeof spd, "%d", d.speed_kmh);
    if (d.dist_m >= 0) snprintf(dist, sizeof dist, "%d", d.dist_m);
    const figure_t rf[2] = { { spd, "km/h", d.speed_kmh >= 0 }, { dist, "m", d.dist_m >= 0 } };
    view_t vr = v;
    vr.fc_dim = 1, vr.alert = 0;
    if (!fc) vr.content *= 0.75f;
    figures(wing, &vr, 1, rf, 2);

    /* fpvOS warns by the range left; here by the link's quality: amber under 50 %, red under 25 % */
    const int link_warn = !a->present || d.link_pct < 0 ? 0 : d.link_pct < 25 ? 2 : d.link_pct < 50 ? 1 : 0;
    const uint32_t video = link_warn == 2 ? RED : link_warn ? AMBER : t->accent;
    /* fpvOS's RC track: the control link's quality, where the OSD shows it */
    char rc[16] = "RC --";
    if (d.rc_lq >= 0) snprintf(rc, sizeof rc, "RC %d%%", d.rc_lq > 999 ? 999 : d.rc_lq);
    const track_t rt[2] = {
        { rc, d.rc_lq > 0 ? clamp01((float)d.rc_lq / 100.0f) : 0, t->data, t->text, v.content, 0 },
        { "VIDEO", d.link_pct > 0 ? (float)d.link_pct / 100.0f : 0, video, video, v.content, 1 },
    };
    tracks(wing, &v, 1, rt, f_block);

    char head[64] = "", temp[16] = "", rate[64];
    if (d.mhz > 0) snprintf(head, sizeof head, "VTX %d@%dMHz", d.mhz, d.width_mhz);
    else snprintf(head, sizeof head, "VTX CH%d", fpvos_ch_number(d.channel));
    size_t at = strlen(head);
    const char *cap = d.air_auto ? " (A)" : "";
    if (d.air_mw >= 1000) snprintf(head + at, sizeof head - at, " " BULLET " %d.%dW%s", d.air_mw / 1000, d.air_mw % 1000 / 100, cap);
    else if (d.air_mw > 0) snprintf(head + at, sizeof head - at, " " BULLET " %dmW%s", d.air_mw, cap);
    n = 0;
    p[n++] = (part_t){ 0, head, white, 10 };
    if (d.air_temp_c != AR8030_NO_TEMP) {
        at = strlen(head);
        snprintf(head + at, sizeof head - at, " " BULLET " ");
        snprintf(temp, sizeof temp, "%dC", d.air_temp_c);
        p[n++] = (part_t){ 0, temp, scale_rgb(temp_rgb(d.air_temp_c, 70, 85, t->text), v.content), 0 };
    }
    row(wing, &v, 1, ICON_DRONE, 560, p, n);

    char mbps[24] = "--", lat[16] = "--", mode[24] = "--";
    if (a->present) {
        if (d.kbps > 50) snprintf(mbps, sizeof mbps, "%d.%dMbps", d.kbps / 1000, d.kbps % 1000 / 100);
        if (d.latency_ms >= 0) snprintf(lat, sizeof lat, "%dms", d.latency_ms);
        if (d.pic_h > 0 && d.fps > 0) snprintf(mode, sizeof mode, "%dp%d", d.pic_h, snapped_fps(d.fps));
    }
    snprintf(rate, sizeof rate, "%s " BULLET " %s " BULLET " %s", mbps, lat, mode);
    p[0] = (part_t){ 0, rate, white, 10 };
    row(wing, &v, 1, ICON_GOGGLES, 584, p, 1);
    project_wing(h, px, 1);

    edge_glow(px, a, now, link_warn, &next);
    a->last_us = now;
    return next;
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

/* how far a point is from the segment (ax, ay)-(bx, by) */
static float off_segment(float x, float y, float ax, float ay, float bx, float by) {
    const float dx = bx - ax, dy = by - ay, len = dx * dx + dy * dy;
    const float u = len > 0 ? clamp01(((x - ax) * dx + (y - ay) * dy) / len) : 0.0f;
    const float ex = x - ax - u * dx, ey = y - ay - u * dy;
    return sqrtf(ex * ex + ey * ey);
}

/* an X of four strokes around a dot, white with a dark rim */
void fpvos_hud_crosshair(uint32_t *px) {
    const float cx = FPVOS_HUD_W / 2.0f, cy = FPVOS_HUD_H / 2.0f;
    const float in = 11.0f, out = 24.0f, half = 1.4f, dot = 2.4f, rim = 1.2f;
    for (int y = (int)(cy - out) - 4; y <= (int)(cy + out) + 4; y++)
        for (int x = (int)(cx - out) - 4; x <= (int)(cx + out) + 4; x++) {
            /* the four strokes are one, folded into a quarter */
            const float fx = fabsf((float)x + 0.5f - cx), fy = fabsf((float)y + 0.5f - cy);
            const float stroke_d = off_segment(fx, fy, in, in, out, out) - half;
            const float d = fminf(stroke_d, sqrtf(fx * fx + fy * fy) - dot);
            const float dark = clamp01(0.5f - (d - rim)), white = clamp01(0.5f - d);
            uint32_t *p = &px[y * FPVOS_HUD_W + x];
            if (dark > 0.0f) blend(p, 0x000000u, (unsigned)(150.0f * dark));
            if (white > 0.0f) blend(p, 0xffffffu, (unsigned)(235.0f * white));
        }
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
    int tabs[FPVOS_MENU_SIDE_TABS];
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
        at += wide + 30;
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
