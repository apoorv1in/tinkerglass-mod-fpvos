/*
 * fpvos_hud.h — the flight HUD, drawn into an ARGB picture of its own.
 *
 * Colours and layout after kestrel-gnd (github.com/gehee/kestrel-gnd, GPL-3.0);
 * the drawing code here is new. Font: Chakra Petch (service/hud_font/OFL.txt).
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

/* A negative value (AR8030_NO_TEMP for the temperature) is shown as "--". */
typedef struct {
    int link_pct, kbps, latency_ms, fps;
    int air_temp_c, air_mw;
    int channel, mhz, width_mhz;
    const ar8030_osd_screen *osd; /* the flight controller's OSD, or NULL */
} fpvos_hud_data;

typedef struct fpvos_hud fpvos_hud;

fpvos_hud  *fpvos_hud_open(const char *font_dir);
void        fpvos_hud_close(fpvos_hud *h);
const char *fpvos_hud_theme_name(int theme);
/* px is FPVOS_HUD_W x FPVOS_HUD_H, straight alpha; it is cleared first. */
void        fpvos_hud_draw(fpvos_hud *h, uint32_t *px, const fpvos_hud_data *d, int theme);
/* The menu over what is in px; nothing while it is closed. Flat panels, as in fpvOS. */
void        fpvos_hud_menu(fpvos_hud *h, uint32_t *px, const fpvos_menu *m, const fpvos_menu_world *w, int theme);

#endif /* FPVOS_HUD_INCLUDED */
