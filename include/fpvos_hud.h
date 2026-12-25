/*
 * fpvos_hud.h — the flight HUD, drawn into an ARGB picture of its own.
 *
 * The side panels are fpvOS's, ported from kestrel-gnd
 * (github.com/gehee/kestrel-gnd, GPL-3.0). Font: Chakra Petch (service/hud_font/OFL.txt).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FPVOS_HUD_INCLUDED
#define FPVOS_HUD_INCLUDED

#include <stdint.h>

#include "ar8030_osd.h"
#include "fpvos_menu.h"

#define FPVOS_HUD_W      1920
#define FPVOS_HUD_H      1080
#define FPVOS_HUD_THEMES 5

/* A negative value (AR8030_NO_TEMP for a temperature) is not known and shown as "--" or left out. */
typedef struct {
    int link_pct, kbps, latency_ms, fps;
    int air_temp_c, air_mw;
    int air_auto; /* the power set is AUTO, with air_mw its cap */
    int goggles_temp_c, goggles_pct; /* the goggles: their processor chip, degrees C; their battery, percent charged */
    int channel, mhz, width_mhz;
    /* the flight controller's, where the air unit sends them on */
    int armed;                       /* 1: armed, 0: not */
    int pack_mv, cells, amps_ca;     /* amps in 0.01 A, shown with the voltage only */
    int sag_mv;                      /* how far a cell sits under its own 10 s average */
    int rc_lq;                       /* the radio control's link quality, percent */
    int have_alt, alt_m, speed_kmh, dist_m;
    char mode[5];
    int flight_s, rec_s;             /* since arming, since the recording began */
    int pic_h;                       /* the picture's lines */
    int low_power;                   /* 1: the air unit says it transmits at its standby level */
} fpvos_hud_data;

/* nothing known yet */
static inline fpvos_hud_data fpvos_hud_none(void) {
    return (fpvos_hud_data){ .link_pct = -1, .kbps = -1, .latency_ms = -1, .fps = -1, .air_temp_c = AR8030_NO_TEMP,
                             .air_mw = -1, .goggles_temp_c = AR8030_NO_TEMP, .goggles_pct = -1, .armed = -1,
                             .speed_kmh = -1, .dist_m = -1, .flight_s = -1, .rec_s = -1, .rc_lq = -1 };
}

typedef struct fpvos_hud fpvos_hud;

fpvos_hud  *fpvos_hud_open(const char *font_dir);
void        fpvos_hud_close(fpvos_hud *h);
const char *fpvos_hud_theme_name(int theme);
/* how the flight controller's OSD is drawn: the menu's "Flight controller OSD" values; 0 is off. `fonts` draws the
 * letters and figures of the HD styles (NULL: Betaflight's). */
enum { FPVOS_OSD_OFF, FPVOS_OSD_HD, FPVOS_OSD_HD_SMALL, FPVOS_OSD_CLASSIC, FPVOS_OSD_FPVOS };
/* The flight controller's OSD with Betaflight's characters, its 53 x 20 cells over the whole panel, on top of what
 * `px` holds. With `h`, the HUD that was just drawn into `px`: a word of the OSD that would fall on one of its panels is
 * left out. NULL when the HUD is not on the screen. One thread only. */
void        fpvos_hud_osd(const fpvos_hud *h, const fpvos_hud *fonts, int style, uint32_t *px, const ar8030_osd_screen *o);
/* An X around a dot at the middle of the picture, on top of what `px` holds; with or without the HUD. */
void        fpvos_hud_crosshair(uint32_t *px);
/* px is FPVOS_HUD_W x FPVOS_HUD_H, straight alpha; it is cleared first. `now_us` drives the animations (any clock that
 * only goes forward). Returns in how many microseconds it wants drawing again with the same values, because something
 * moves or blinks; 0: only when a value changes. */
int         fpvos_hud_draw(fpvos_hud *h, uint32_t *px, const fpvos_hud_data *d, int theme, uint64_t now_us);
/* The menu over what is in px; nothing while it is closed. Flat panels, as in fpvOS. */
void        fpvos_hud_menu(fpvos_hud *h, uint32_t *px, const fpvos_menu *m, const fpvos_menu_world *w, int theme);

#endif /* FPVOS_HUD_INCLUDED */
