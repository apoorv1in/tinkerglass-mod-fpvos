/* Draws the HUD with made-up values over a made-up sky: preview FONT_DIR THEMES_DIR SCREENS_DIR (writes PPM). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fpvos_hud.h"

static void put_osd(ar8030_osd_screen *o, int r, int c, const char *s) { memcpy(&o->cell[r][c], s, strlen(s)); }

/* over a made-up sky and ground */
static int write_ppm(const char *path, const uint32_t *px) {
    FILE *f = fopen(path, "wb");
    if (!f) return 1;
    fprintf(f, "P6\n%d %d\n255\n", FPVOS_HUD_W, FPVOS_HUD_H);
    for (int y = 0; y < FPVOS_HUD_H; y++)
        for (int x = 0; x < FPVOS_HUD_W; x++) {
            const uint32_t p = px[y * FPVOS_HUD_W + x];
            const unsigned a = p >> 24;
            unsigned bg[3] = { 120, 170, 225 };
            if (y > 600 + x / 12) { bg[0] = 74; bg[1] = 128; bg[2] = 70; }
            for (int k = 0; k < 3; k++)
                fputc((int)((((p >> (16 - 8 * k)) & 255) * a + bg[k] * (255 - a)) / 255), f);
        }
    return fclose(f) != 0;
}

static int write_ppm_in(const char *dir, const char *name, const uint32_t *px) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    return write_ppm(path, px);
}

/* the menu as its own logic has it, driven by buttons, with a made-up air unit */
static int menus(fpvos_hud *h, uint32_t *px, const fpvos_hud_data *d, const char *dir) {
    static const uint8_t ch[] = { 23, 24, 25, 15 };
    static const uint16_t mhz[] = { 5740, 5770, 5805, 5839 };
    static ar8030_air_report air;
    fpvos_menu m;
    fpvos_menu_init(&m);
    air.have_info = air.have_settings = 1;
    air.temp_c = 55;
    air.power = 25;
    snprintf(air.modes, sizeof air.modes, "1920x1080@60,1920x1080@50,1280x720@100,1280x720@90");
    const fpvos_menu_world w = { .linked = 1, .can_send = 1, .channel = 15, .channels = ch, .mhz = mhz,
                                 .channel_count = 4, .air = &air };
    /* the keys pressed before each picture, and its name */
    static const struct { const char *keys, *name; } step[] = {
        { "O", "04-menu.ppm" },           { "lO", "05-goggle-hud.ppm" },  { "r", "05b-display.ppm" },
        { "r", "05c-dvr.ppm" },           { "r", "05d-alerts.ppm" },     { "r", "05e-system.ppm" },
        { "BBOrO", "07-air-video.ppm" },  { "Od", "07b-air-video-edit.ppm" }, { "Br", "08-air-radio.ppm" },
        { "r", "08b-air-serial.ppm" },    { "r", "09-air-info.ppm" },
    };
    for (size_t i = 0; i < sizeof step / sizeof *step; i++) {
        for (const char *k = step[i].keys; *k; k++)
            fpvos_menu_key(&m, &w, *k == 'O' ? FPVOS_KEY_OK : *k == 'B' ? FPVOS_KEY_BACK : *k == 'l' ? FPVOS_KEY_LEFT
                           : *k == 'r' ? FPVOS_KEY_RIGHT : *k == 'u' ? FPVOS_KEY_UP : FPVOS_KEY_DOWN);
        fpvos_hud_draw(h, px, d, 0, 60000000u);
        fpvos_hud_menu(h, px, &m, &w, 0);
        if (write_ppm_in(dir, step[i].name, px)) return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    fpvos_hud *h = fpvos_hud_open(argv[1]);
    uint32_t *px = malloc(sizeof *px * FPVOS_HUD_W * FPVOS_HUD_H);
    static ar8030_osd_screen osd;
    if (!h || !px) { fprintf(stderr, "no font\n"); return 1; }
    put_osd(&osd, 16, 23, "16.4V");
    put_osd(&osd, 17, 23, "ACRO");
    put_osd(&osd, 3, 24, "01:42");
    put_osd(&osd, 12, 2, "ALT 12M"); /* free of the panels: shown */
    put_osd(&osd, 17, 3, "1250MAH"); /* on the left panel: left out */
    put_osd(&osd, 17, 42, "LQ 99");   /* on the right panel: left out */
    fpvos_hud_data d = fpvos_hud_none();
    d.link_pct = 92, d.kbps = 7800, d.latency_ms = 26, d.fps = 60, d.pic_h = 720;
    d.air_temp_c = 42, d.air_mw = 25, d.goggles_temp_c = 38, d.goggles_pct = 85;
    d.channel = 15, d.mhz = 5839, d.width_mhz = 5;
    d.armed = 1, d.flight_s = 19, d.rec_s = 44;
    d.pack_mv = 15400, d.cells = 4, d.amps_ca = 510, d.sag_mv = 180;
    d.have_alt = 1, d.alt_m = 12, d.speed_kmh = 35, d.dist_m = 171;
    memcpy(d.mode, "ACRO", 5);
    for (int th = 0; th < FPVOS_HUD_THEMES; th++) {
        char path[512];
        fpvos_hud_draw(h, px, &d, th, 10000000u);
        fpvos_hud_draw(h, px, &d, th, 20000000u); /* past the link sweep */
        fpvos_hud_osd(h, h, FPVOS_OSD_HD, px, &osd);
        snprintf(path, sizeof path, "%s/hud-%s.ppm", argv[2], fpvos_hud_theme_name(th));
        if (write_ppm(path, px)) return 1;
    }
    fpvos_hud_draw(h, px, &d, 0, 21000000u);
    fpvos_hud_crosshair(px);
    if (write_ppm_in(argv[3], "02-hud.ppm", px)) return 1;
    d.link_pct = 20;
    d.kbps = 600;
    d.pack_mv = 13100;
    fpvos_hud_draw(h, px, &d, 0, 22000000u);
    fpvos_hud_draw(h, px, &d, 0, 22400000u); /* a lit half of the critical blink */
    if (write_ppm_in(argv[3], "03-hud-warning.ppm", px)) return 1;
    d.link_pct = 92;
    d.kbps = 7800;
    d.pack_mv = 16400;
    d.armed = 0, d.flight_s = -1, d.rec_s = -1;
    fpvos_hud_draw(h, px, &d, 0, 30000000u);
    for (uint64_t t = 30100000u; t <= 40000000u; t += 100000u) fpvos_hud_draw(h, px, &d, 0, t); /* the warning glow fades */
    if (write_ppm_in(argv[3], "03b-hud-disarmed.ppm", px)) return 1;
    d.armed = 1;
    fpvos_hud_draw(h, px, &d, 0, 50000000u);
    fpvos_hud_draw(h, px, &d, 0, 50450000u); /* half way through the arm wipe */
    if (write_ppm_in(argv[3], "03c-hud-arming.ppm", px)) return 1;
    d.link_pct = -1;
    for (uint64_t t = 51000000u; t <= 56000000u; t += 500000u) fpvos_hud_draw(h, px, &d, 0, t);
    if (write_ppm_in(argv[3], "03d-hud-idle.ppm", px)) return 1;
    d.link_pct = 92, d.flight_s = 19, d.rec_s = 44;
    fpvos_hud_draw(h, px, &d, 0, 57000000u);
    if (menus(h, px, &d, argv[3])) return 1;
    free(px);
    fpvos_hud_close(h);
    return 0;
}
