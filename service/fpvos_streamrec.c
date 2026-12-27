/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* See fpvos_streamrec.h. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "fpvos_streamrec.h"

#define TIMESCALE    90000u
#define QUEUE_BYTES  (16u << 20)                /* waiting for the card at most */
#define FRAG_TICKS   TIMESCALE                  /* a fragment holds about a second */
#define FRAG_BYTES   (4u << 20)
#define ROOM_LEFT    (200ull << 20)             /* left free on the card */
#define POLL_US      100000u
#define IDLE_US      1000000u                   /* no pictures this long: what is held goes to the card */
#define SET_MAX      256u                       /* a VPS, SPS or PPS */
#define NOMINAL      (TIMESCALE / 60u)
#define CELLS        (AR8030_OSD_ROWS * AR8030_OSD_COLS)
#define SNAPSHOT     (2u * TIMESCALE)
#define VALUES_MAX   3072u
#define TEXT_MAX     192u
#define HUD_BYTES    3072u                      /* a hud_v1, before it is written in hex */

enum { PICTURE, SCREEN, READINGS };             /* what a queued item is */

typedef struct { fpvos_hud_data d; fpvos_srec_more m; } readings;

typedef struct au {
    struct au *next;
    uint64_t time_us;
    size_t len;
    int kind, key;
    uint8_t data[];
} au;

typedef struct {
    uint8_t *p;
    size_t len, cap;
    int bad;                                    /* no memory: what is in it is not to be written */
} buf;

typedef struct { uint32_t size, dur; uint8_t key; } sample;
typedef struct { uint64_t off; uint32_t count; } chunk;

typedef struct {
    uint8_t nal[3][SET_MAX];                    /* VPS, SPS, PPS */
    size_t len[3];
} params;

typedef struct {
    int width, height, chroma, depth_luma, depth_chroma;
    uint8_t ptl[12];
} sps_info;

struct fpvos_srec {
    char request[320], dir[320], mount[128];
    uint64_t max_bytes;
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    au *head, *tail;
    size_t queued;
    uint32_t dropped;
    const char *failure; /* refuse()'s, until the HUD takes it */
    int quit;
    int on, waiting;                            /* atomics, for the caller's thread */

    /* the writer thread's from here */
    int fd;
    char name[400];
    uint64_t pos, hole, created;                /* hole: the placeholder before the first index */
    params set;
    sps_info info;
    buf frag;
    sample *samples;
    size_t n_samples, cap_samples, frag_first;  /* frag_first: the first sample not yet on the card */
    chunk *chunks;
    size_t n_chunks, cap_chunks;
    uint64_t decode_time, frag_ticks, last_ticks;
    FILE *tele;                                 /* the telemetry beside the file */
    uint64_t snapshot_at;                       /* video time of the last one */
    int snapshot_due;
    uint16_t grid[CELLS];                       /* the screen and the readings as they are */
    char values[VALUES_MAX], text[TEXT_MAX], hud[2u * HUD_BYTES + 1u];
};

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)(t.tv_nsec / 1000);
}

/* ---- bytes and boxes ---- */

static void put(buf *b, const void *p, size_t n)
{
    if (b->bad) return;
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096u;
        while (cap < b->len + n) cap *= 2u;
        uint8_t *q = realloc(b->p, cap);
        if (!q) { b->bad = 1; return; }
        b->p = q;
        b->cap = cap;
    }
    if (p) memcpy(b->p + b->len, p, n);
    else memset(b->p + b->len, 0, n);
    b->len += n;
}

static void u8(buf *b, unsigned v) { const uint8_t x = (uint8_t)v; put(b, &x, 1); }
static void u16(buf *b, unsigned v) { u8(b, v >> 8); u8(b, v); }
static void u32(buf *b, uint32_t v) { u16(b, v >> 16); u16(b, v & 0xffffu); }
static void u64(buf *b, uint64_t v) { u32(b, (uint32_t)(v >> 32)); u32(b, (uint32_t)v); }
static void zero(buf *b, size_t n) { put(b, NULL, n); }

static void set32(buf *b, size_t at, uint32_t v)
{
    if (b->bad) return;
    b->p[at] = (uint8_t)(v >> 24), b->p[at + 1] = (uint8_t)(v >> 16), b->p[at + 2] = (uint8_t)(v >> 8), b->p[at + 3] = (uint8_t)v;
}

static size_t box(buf *b, const char *type)
{
    const size_t at = b->len;
    u32(b, 0);
    put(b, type, 4);
    return at;
}

static size_t full(buf *b, const char *type, unsigned version, uint32_t flags)
{
    const size_t at = box(b, type);
    u32(b, (uint32_t)version << 24 | flags);
    return at;
}

static void end(buf *b, size_t at) { set32(b, at, (uint32_t)(b->len - at)); }

/* ---- H.265 ---- */

/* The next NAL unit at or after *at: its first byte and length, 0 when there is none */
static size_t next_nal(const uint8_t *p, size_t len, size_t *at, const uint8_t **nal)
{
    size_t i = *at;
    while (i + 3u <= len && !(p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1)) i++;
    if (i + 3u > len) return 0;
    const size_t from = i + 3u;
    size_t to = from;
    while (to + 3u <= len && !(p[to] == 0 && p[to + 1] == 0 && p[to + 2] <= 1)) to++;
    if (to + 3u > len) to = len;
    *at = to;
    *nal = p + from;
    return to - from;
}

typedef struct { const uint8_t *p; size_t len, bit; } bits;

static uint32_t get(bits *b, unsigned n)
{
    uint32_t v = 0;
    while (n--) {
        const unsigned x = b->bit / 8u < b->len ? b->p[b->bit / 8u] >> (7u - b->bit % 8u) & 1u : 0u;
        v = v << 1 | x;
        b->bit++;
    }
    return v;
}

static uint32_t ue(bits *b)
{
    unsigned n = 0;
    while (n < 31u && !get(b, 1)) n++;
    return (1u << n) - 1u + get(b, n);
}

static int parse_sps(const uint8_t *nal, size_t len, sps_info *s)
{
    uint8_t r[SET_MAX];
    size_t n = 0;
    for (size_t i = 2; i < len && n < sizeof r; i++) { /* without the emulation prevention bytes */
        if (i >= 4u && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0) continue;
        r[n++] = nal[i];
    }
    if (n < 15u) return -1;
    const unsigned layers = r[0] >> 1 & 7u;
    memcpy(s->ptl, r + 1, sizeof s->ptl);
    bits b = { r, n, 13u * 8u };
    unsigned profile[8] = { 0 }, level[8] = { 0 };
    for (unsigned i = 0; i < layers; i++) profile[i] = get(&b, 1), level[i] = get(&b, 1);
    if (layers) get(&b, 2u * (8u - layers));
    for (unsigned i = 0; i < layers; i++) {
        if (profile[i]) get(&b, 32), get(&b, 32), get(&b, 24);
        if (level[i]) get(&b, 8);
    }
    (void)ue(&b); /* the SPS's number */
    s->chroma = (int)ue(&b);
    if (s->chroma == 3) get(&b, 1);
    s->width = (int)ue(&b);
    s->height = (int)ue(&b);
    if (get(&b, 1)) { /* cropped */
        const unsigned sub_w = s->chroma == 1 || s->chroma == 2 ? 2u : 1u, sub_h = s->chroma == 1 ? 2u : 1u;
        const unsigned l = ue(&b), rr = ue(&b), t = ue(&b), bt = ue(&b);
        s->width -= (int)(sub_w * (l + rr));
        s->height -= (int)(sub_h * (t + bt));
    }
    s->depth_luma = (int)ue(&b);
    s->depth_chroma = (int)ue(&b);
    return s->width > 0 && s->width <= 8192 && s->height > 0 && s->height <= 8192 && s->chroma <= 3 ? 0 : -1;
}

/* The parameter sets in a picture. Returns 1 when all three are there. */
static int take_params(const uint8_t *p, size_t len, params *set)
{
    size_t at = 0, n;
    const uint8_t *nal;
    memset(set, 0, sizeof *set);
    while ((n = next_nal(p, len, &at, &nal)) != 0) {
        const int type = nal[0] >> 1 & 0x3f;
        if (type < 32 || type > 34) continue;
        while (n && !nal[n - 1]) n--;
        if (n > SET_MAX) return 0;
        memcpy(set->nal[type - 32], nal, n);
        set->len[type - 32] = n;
    }
    return set->len[0] && set->len[1] && set->len[2];
}

/* ---- the boxes of the file ---- */

static void matrix(buf *b)
{
    static const uint32_t m[9] = { 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000 };
    for (int i = 0; i < 9; i++) u32(b, m[i]);
}

static void stsd(buf *b, const fpvos_srec *r)
{
    const size_t d = full(b, "stsd", 0, 0);
    u32(b, 1);
    const size_t v = box(b, "hvc1");
    zero(b, 6), u16(b, 1), zero(b, 16);
    u16(b, (unsigned)r->info.width), u16(b, (unsigned)r->info.height);
    u32(b, 0x480000), u32(b, 0x480000), u32(b, 0), u16(b, 1), zero(b, 32), u16(b, 24), u16(b, 0xffff);
    const size_t c = box(b, "hvcC");
    u8(b, 1);
    put(b, r->info.ptl, sizeof r->info.ptl); /* profile, compatibility, constraints, level */
    u16(b, 0xf000), u8(b, 0xfc);
    u8(b, 0xfc | (unsigned)r->info.chroma);
    u8(b, 0xf8 | (unsigned)r->info.depth_luma);
    u8(b, 0xf8 | (unsigned)r->info.depth_chroma);
    u16(b, 0);
    u8(b, 0x0f); /* one layer, NAL lengths of four bytes */
    u8(b, 3);
    for (int i = 0; i < 3; i++) {
        u8(b, 0x80 | (32 + i));
        u16(b, 1);
        u16(b, (unsigned)r->set.len[i]);
        put(b, r->set.nal[i], r->set.len[i]);
    }
    end(b, c);
    end(b, v);
    end(b, d);
}

/* The index. whole: of all that was written; else the empty one a fragmented file begins with. */
static void moov(buf *b, const fpvos_srec *r, int whole)
{
    const uint32_t dur = whole ? (uint32_t)r->decode_time : 0u, when = (uint32_t)r->created;
    const size_t m = box(b, "moov");

    const size_t mvhd = full(b, "mvhd", 0, 0);
    u32(b, when), u32(b, when), u32(b, TIMESCALE), u32(b, dur), u32(b, 0x10000), u16(b, 0x100), zero(b, 10);
    matrix(b);
    zero(b, 24), u32(b, 2);
    end(b, mvhd);

    const size_t trak = box(b, "trak");
    const size_t tkhd = full(b, "tkhd", 0, 7);
    u32(b, when), u32(b, when), u32(b, 1), u32(b, 0), u32(b, dur), zero(b, 16);
    matrix(b);
    u32(b, (uint32_t)r->info.width << 16), u32(b, (uint32_t)r->info.height << 16);
    end(b, tkhd);
    const size_t mdia = box(b, "mdia");
    const size_t mdhd = full(b, "mdhd", 0, 0);
    u32(b, when), u32(b, when), u32(b, TIMESCALE), u32(b, dur), u16(b, 0x55c4), u16(b, 0);
    end(b, mdhd);
    const size_t hdlr = full(b, "hdlr", 0, 0);
    u32(b, 0), put(b, "vide", 4), zero(b, 12), put(b, "VideoHandler", 13);
    end(b, hdlr);
    const size_t minf = box(b, "minf");
    const size_t vmhd = full(b, "vmhd", 0, 1);
    zero(b, 8);
    end(b, vmhd);
    const size_t dinf = box(b, "dinf");
    const size_t dref = full(b, "dref", 0, 0);
    u32(b, 1);
    const size_t url = full(b, "url ", 0, 1);
    end(b, url);
    end(b, dref);
    end(b, dinf);
    const size_t stbl = box(b, "stbl");
    stsd(b, r);

    const size_t n = whole ? r->n_samples : 0u, nc = whole ? r->n_chunks : 0u;
    const size_t stts = full(b, "stts", 0, 0), stts_n = b->len;
    u32(b, 0);
    uint32_t runs = 0;
    for (size_t i = 0, j; i < n; i = j, runs++) {
        for (j = i + 1; j < n && r->samples[j].dur == r->samples[i].dur; j++) { }
        u32(b, (uint32_t)(j - i)), u32(b, r->samples[i].dur);
    }
    set32(b, stts_n, runs);
    end(b, stts);
    if (whole) {
        const size_t stss = full(b, "stss", 0, 0), stss_n = b->len;
        u32(b, 0);
        uint32_t keys = 0;
        for (size_t i = 0; i < n; i++)
            if (r->samples[i].key) u32(b, (uint32_t)i + 1u), keys++;
        set32(b, stss_n, keys);
        end(b, stss);
    }
    const size_t stsc = full(b, "stsc", 0, 0), stsc_n = b->len;
    u32(b, 0);
    runs = 0;
    for (size_t i = 0; i < nc; i++) {
        if (i && r->chunks[i].count == r->chunks[i - 1].count) continue;
        u32(b, (uint32_t)i + 1u), u32(b, r->chunks[i].count), u32(b, 1), runs++;
    }
    set32(b, stsc_n, runs);
    end(b, stsc);
    const size_t stsz = full(b, "stsz", 0, 0);
    u32(b, 0), u32(b, (uint32_t)n);
    for (size_t i = 0; i < n; i++) u32(b, r->samples[i].size);
    end(b, stsz);
    const size_t co64 = full(b, "co64", 0, 0);
    u32(b, (uint32_t)nc);
    for (size_t i = 0; i < nc; i++) u64(b, r->chunks[i].off);
    end(b, co64);
    end(b, stbl);
    end(b, minf);
    end(b, mdia);
    end(b, trak);

    if (!whole) {
        const size_t mvex = box(b, "mvex");
        const size_t trex = full(b, "trex", 0, 0);
        u32(b, 1), u32(b, 1), u32(b, 0), u32(b, 0), u32(b, 0);
        end(b, trex);
        end(b, mvex);
    }
    end(b, m);
}

/* ---- the telemetry ---- */

static unsigned long long video_us(const fpvos_srec *r) { return (unsigned long long)(r->decode_time * 100u / 9u); }

static void snapshot(fpvos_srec *r)
{
    if (!r->tele) return;
    fputs("{\"data\":{\"grid\":[", r->tele);
    for (int i = 0; i < CELLS; i++) fprintf(r->tele, i ? ",%u" : "%u", r->grid[i]);
    fputc(']', r->tele);
    if (*r->hud) fprintf(r->tele, ",\"hud_v1\":\"%s\",\"text\":{%s}", r->hud, r->text);
    fprintf(r->tele, ",\"values\":{%s}},\"t_us\":%llu,\"type\":\"snapshot\"}\n", r->values, video_us(r));
    r->snapshot_at = r->decode_time;
    r->snapshot_due = 0;
}

static void screen_changed(fpvos_srec *r, const uint8_t *data)
{
    uint16_t now[CELLS];
    memcpy(now, data, sizeof now);
    if (r->tele && !r->snapshot_due && memcmp(now, r->grid, sizeof now)) {
        fputs("{\"data\":{\"grid_updates\":[", r->tele);
        const char *comma = "";
        for (int i = 0; i < CELLS; i++)
            if (now[i] != r->grid[i]) fprintf(r->tele, "%s[%d,%u]", comma, i, now[i]), comma = ",";
        fprintf(r->tele, "]},\"t_us\":%llu,\"type\":\"update\"}\n", video_us(r));
    }
    memcpy(r->grid, now, sizeof now);
}

/* ---- fpvOS's HUD block and readings, from ours ---- */

/* fpvOS's icons and bullet, UTF-8 */
#define I_DRONE    "\xee\x80\x80"
#define I_GOGGLES  "\xee\x80\x81"
#define I_DISTANCE "\xee\x80\x82"
#define DOT        "\xe2\x80\xa2"
#define NO_VALUE   "-2147483648"

typedef struct { uint8_t p[HUD_BYTES]; size_t n; } packed;

static void pk(packed *h, const void *p, size_t n)
{
    if (h->n + n > sizeof h->p) return;
    memcpy(h->p + h->n, p, n);
    h->n += n;
}
static void pk8(packed *h, unsigned v) { const uint8_t x = (uint8_t)v; pk(h, &x, 1); }
static void pk16(packed *h, unsigned v) { pk8(h, v & 0xffu), pk8(h, v >> 8); }
static void pk32(packed *h, uint32_t v) { pk16(h, v & 0xffffu), pk16(h, v >> 16); }
static void pkf(packed *h, float v)
{
    uint32_t bits;
    v = !(v > 0) ? 0.0f : v > 1 ? 1.0f : v;
    memcpy(&bits, &v, 4);
    pk32(h, bits);
}
static void pks(packed *h, const char *s)
{
    size_t n = strlen(s);
    if (n > 128u) n = 128u;
    pk16(h, (unsigned)n);
    pk(h, s, n);
}

/* What may stand in a JSON string and on the HUD: the flight controller's word, without anything odd */
static void plain(char *out, size_t cap, const char *in, size_t len)
{
    size_t n = 0;
    for (size_t i = 0; i < len && in[i] && n + 1u < cap; i++)
        if (in[i] >= 32 && in[i] < 127 && in[i] != '"' && in[i] != '\\') out[n++] = in[i];
    out[n] = 0;
}

static int hot(int c, int amber, int red) { return c == AR8030_NO_TEMP ? 0 : c >= red ? 2 : c >= amber ? 1 : 0; }

typedef struct {
    float upper_level, lower_level, state_opacity;
    char primary[16], secondary[16], state[16], upper[16], detail1[129], detail2[129], tail[32];
    const char *primary_unit, *secondary_unit, *lower;
    int quiet, alert1, alert2, lower_alert;
} panel;

static void metric(packed *h, int id, int valid, int metered, float level, const char *label, const char *value, const char *unit,
                   const char *const *scale, unsigned n)
{
    pk16(h, (unsigned)id), pk8(h, valid != 0), pk8(h, metered != 0);
    pkf(h, level);
    pks(h, label), pks(h, valid ? value : "--"), pks(h, unit);
    pk8(h, n);
    for (unsigned i = 0; i < n; i++) pks(h, scale[i]);
}

/* HudData as kestrel-gnd's hud_protocol.cpp packs it, filled as its hud_data.cpp does */
static void hud_pack(packed *h, const fpvos_hud_data *d, const fpvos_srec_more *m, const char *mode)
{
    const int fc = d->pack_mv > 0 || mode[0] || d->have_alt || d->speed_kmh >= 0 || d->dist_m >= 0 || d->armed >= 0;
    const int armed = d->armed == 1;
    const int cell_mv = d->pack_mv > 0 && d->cells > 0 ? d->pack_mv / d->cells : 0;
    const int shown_mv = cell_mv ? cell_mv : d->pack_mv;
    const int link_warn = !m->linked || d->link_pct < 0 ? 0 : d->link_pct < 25 ? 2 : d->link_pct < 50 ? 1 : 0;
    char rec[32] = "", power[24] = "--mW", temp[16] = "";
    if (d->rec_s >= 0) snprintf(rec, sizeof rec, "REC %d:%02d", d->rec_s / 60, d->rec_s % 60);

    panel l = { .primary = "--", .primary_unit = "", .secondary_unit = "", .upper = "CELL", .lower = "SAG", .state_opacity = 1 };
    if (shown_mv > 0) snprintf(l.primary, sizeof l.primary, "%d.%02d", shown_mv / 1000, shown_mv % 1000 / 10), l.primary_unit = "V";
    if (d->pack_mv > 0) snprintf(l.secondary, sizeof l.secondary, "%.1f", d->amps_ca / 100.0), l.secondary_unit = "A";
    if (d->armed == 0) strcpy(l.state, "DISARMED");
    else if (armed && d->flight_s >= 2) snprintf(l.state, sizeof l.state, "%d'%02d\"", d->flight_s / 60 % 1000, d->flight_s % 60);
    else if (armed) strcpy(l.state, "ARMED");
    l.upper_level = cell_mv > 2500 ? ((float)cell_mv - 3300.0f) / 900.0f : 0.0f;
    l.lower_level = cell_mv ? (float)d->sag_mv / 500.0f : 0.0f;
    size_t at = (size_t)snprintf(l.detail1, sizeof l.detail1, I_DRONE "   %s", mode);
    if (d->dist_m >= 1000)
        snprintf(l.detail1 + at, sizeof l.detail1 - at, "%s " I_DISTANCE " %d.%02dkm", *mode ? "  " DOT : DOT, d->dist_m / 1000,
                 d->dist_m % 1000 / 10);
    else if (d->dist_m >= 0)
        snprintf(l.detail1 + at, sizeof l.detail1 - at, "%s " I_DISTANCE " %dm", *mode ? "  " DOT : DOT, d->dist_m);
    l.quiet = !*mode && d->dist_m < 0;
    if (d->goggles_temp_c != AR8030_NO_TEMP) snprintf(l.detail2, sizeof l.detail2, I_GOGGLES "   VRX %dC", d->goggles_temp_c);
    else snprintf(l.detail2, sizeof l.detail2, I_GOGGLES "   VRX --C");
    l.alert2 = hot(d->goggles_temp_c, 85, 95);

    panel r = { .primary = "--", .primary_unit = "", .secondary_unit = "", .upper = "RC LQ", .lower = "VIDEO" };
    if (d->speed_kmh >= 0) snprintf(r.primary, sizeof r.primary, "%d", d->speed_kmh), r.primary_unit = "km/h";
    if (d->dist_m >= 0) snprintf(r.secondary, sizeof r.secondary, "%d", d->dist_m), r.secondary_unit = "m";
    if (m->linked && d->low_power == 1) strcpy(r.state, "STANDBY"), r.state_opacity = 1;
    r.upper_level = d->rc_lq > 0 ? (float)d->rc_lq / 100.0f : 0.0f;
    r.lower_level = d->link_pct > 0 ? (float)d->link_pct / 100.0f : 0.0f;
    r.lower_alert = link_warn;
    if (d->air_mw >= 0) snprintf(power, sizeof power, "%dmW%s", d->air_mw, d->air_auto ? " AUTO" : "");
    const int have_temp = m->linked && d->air_temp_c != AR8030_NO_TEMP, have_power = m->linked && d->air_mw > 0;
    at = 0;
    if (m->linked && d->mhz > 0) at = (size_t)snprintf(r.detail1, sizeof r.detail1, "VTX %d@%dMHz", d->mhz, d->width_mhz);
    if (have_power) at += (size_t)snprintf(r.detail1 + at, sizeof r.detail1 - at, at ? " " DOT " %s" : "VTX %s", power);
    if (have_temp) {
        snprintf(r.detail1 + at, sizeof r.detail1 - at, at ? " " DOT " " : "VTX ");
        snprintf(temp, sizeof temp, "%dC", d->air_temp_c);
    }
    snprintf(r.tail, sizeof r.tail, "%s   " I_DRONE, temp);
    r.alert1 = have_temp ? hot(d->air_temp_c, 70, 85) : 0;
    char rate[24] = "--", lat[16] = "--", pic[24] = "--";
    if (m->linked && d->kbps > 50) snprintf(rate, sizeof rate, "%.1fMbps", d->kbps / 1000.0);
    if (d->latency_ms >= 0) snprintf(lat, sizeof lat, "%dms", d->latency_ms);
    if (d->pic_h > 0 && d->fps > 0) snprintf(pic, sizeof pic, "%dp%d", d->pic_h, d->fps);
    else if (d->pic_h > 0) snprintf(pic, sizeof pic, "%dp", d->pic_h);
    snprintf(r.detail2, sizeof r.detail2, "%s " DOT " %s " DOT " %s   " I_GOGGLES, rate, lat, pic);

    h->n = 0;
    pk8(h, 1), pk8(h, 1), pk8(h, 0); /* enabled, details, no status line */
    pk32(h, 0);                      /* theme */
    pks(h, m->linked ? "RECEIVING VIDEO" : "NO SIGNAL");
    const panel *const both[2] = { &l, &r };
    for (int i = 0; i < 2; i++) {
        const panel *p = both[i];
        pk8(h, 1), pk8(h, 0), pk8(h, fc && m->linked), pk8(h, armed), pk8(h, p->quiet);
        const float f[8] = { 1, 1, 1, 1, 1, p->upper_level, p->lower_level, p->state_opacity };
        for (int k = 0; k < 8; k++) pkf(h, f[k]);
        pks(h, p->primary), pks(h, p->primary_unit), pks(h, p->secondary), pks(h, p->secondary_unit), pks(h, p->state);
        pks(h, p->upper), pks(h, p->lower), pks(h, p->detail1), pks(h, p->detail2);
    }

    /* the same readings once more, one by one */
    static const char *const volts_scale[4] = { "0", "10", "20", "30" }, *const pct_scale[5] = { "0", "25", "50", "75", "100" };
    char a[32];
    pk8(h, 0), pk16(h, 20); /* not simulated, 20 of them */
    snprintf(a, sizeof a, "%.2f", d->pack_mv / 1000.0);
    metric(h, 1, d->pack_mv > 0, 1, (float)d->pack_mv / 30000.0f, "PACK", a, "V", volts_scale, 4);
    snprintf(a, sizeof a, "%.2f", d->amps_ca / 100.0);
    metric(h, 2, d->pack_mv > 0, 0, 0, "CURRENT", a, "A", NULL, 0);
    snprintf(a, sizeof a, "%d", d->rc_lq);
    metric(h, 3, d->rc_lq >= 0, 1, r.upper_level, "RC LQ", a, "%", pct_scale, 5);
    snprintf(a, sizeof a, "%d", m->mcs);
    metric(h, 4, m->mcs > -99, 1, r.lower_level, "VIDEO MCS", a, "", NULL, 0);
    snprintf(a, sizeof a, "%d MHz", d->mhz);
    metric(h, 5, m->linked && d->mhz > 0, 0, 0, "FREQUENCY", a, "", NULL, 0);
    metric(h, 6, 0, 0, 0, "RX SUPPLY", "", "V", NULL, 0);
    snprintf(a, sizeof a, "%d", d->goggles_temp_c);
    metric(h, 7, d->goggles_temp_c != AR8030_NO_TEMP, 0, 0, "VRX CPU", a, "C", NULL, 0);
    metric(h, 8, 0, 0, 0, "RF TEMP RAW", "", "", NULL, 0);
    metric(h, 9, d->armed >= 0, 0, 0, "FC STATE", armed ? "ARMED" : "DISARMED", "", NULL, 0);
    metric(h, 10, *mode != 0, 0, 0, "MODE", mode, "", NULL, 0);
    snprintf(a, sizeof a, "%d", d->flight_s);
    metric(h, 11, d->flight_s >= 0, 0, 0, "FLIGHT TIMER", a, "s", NULL, 0);
    snprintf(a, sizeof a, "%d", d->speed_kmh);
    metric(h, 12, d->speed_kmh >= 0, 0, 0, "SPEED", a, "km/h", NULL, 0);
    snprintf(a, sizeof a, "%d.0", d->alt_m);
    metric(h, 13, d->have_alt, 0, 0, "ALTITUDE", a, "m", NULL, 0);
    metric(h, 14, 0, 0, 0, "FC", "", "", NULL, 0);
    metric(h, 15, 0, 0, 0, "FC FW", "", "", NULL, 0);
    metric(h, 16, fc, 0, 0, "MSP FEED", "ACTIVE", "", NULL, 0);
    metric(h, 17, 1, 0, 0, "RECEIVER LINK", m->linked ? "RF CONNECTED" : "NO SIGNAL", "", NULL, 0);
    metric(h, 18, 0, 0, 0, "QUALITY RAW", "", "", NULL, 0);
    metric(h, 19, 0, 0, 0, "DISTANCE RAW", "", "", NULL, 0);
    metric(h, 20, 1, 0, 0, "UI LIMIT", "60", "Hz", NULL, 0);

    pk8(h, 10); /* text size, in tenths */
    for (int i = 0; i < 2; i++) {
        const panel *p = both[i];
        pks(h, p->tail), pks(h, ""), pks(h, i == 0 ? rec : "");
        pk8(h, (unsigned)p->alert1), pk8(h, (unsigned)p->alert2), pk8(h, (unsigned)p->lower_alert), pk8(h, 0);
    }
}

/* Every reading by fpvOS's name, with what it writes for one that is not known */
static void values_json(char *out, size_t cap, const fpvos_hud_data *d, const fpvos_srec_more *m, const char *mode)
{
    const int cell_mv = d->pack_mv > 0 && d->cells > 0 ? d->pack_mv / d->cells : 0;
    const int fc = d->pack_mv > 0 || *mode || d->have_alt || d->speed_kmh >= 0 || d->dist_m >= 0 || d->armed >= 0;
    const int have_temp = m->linked && d->air_temp_c != AR8030_NO_TEMP;
    const int step = !m->linked ? -1 : d->width_mhz == 40 ? 5 : d->width_mhz == 20 ? 4 : d->width_mhz == 10 ? 3 : 2;
    char cpu[16] = NO_VALUE;
    if (d->goggles_temp_c != AR8030_NO_TEMP) snprintf(cpu, sizeof cpu, "%d", d->goggles_temp_c * 100);
    size_t at = 0;
#define ADD(...) do { if (at < cap) at += (size_t)snprintf(out + at, cap - at, __VA_ARGS__); } while (0)
    ADD("\"flight.alt_m\":%d,\"flight.amps\":%.2f,\"flight.arm\":%d,\"flight.batt_pct\":0,\"flight.cell_v\":%.3f,\"flight.fresh\":%d,",
        d->have_alt ? d->alt_m : 0, d->pack_mv > 0 ? d->amps_ca / 100.0 : 0.0, d->armed, cell_mv / 1000.0, fc && m->linked);
    ADD("\"flight.gps_fix\":%d,\"flight.have_alt\":%d,\"flight.have_amps\":%d,\"flight.have_batt_pct\":0,\"flight.have_cell_v\":%d,",
        m->sats >= 5, d->have_alt != 0, d->pack_mv > 0, cell_mv > 0);
    ADD("\"flight.have_dbm\":0,\"flight.have_gps\":%d,\"flight.have_home\":%d,\"flight.have_lq\":%d,\"flight.have_mode\":%d,",
        m->sats >= 0, d->dist_m >= 0, d->rc_lq >= 0, *mode != 0);
    ADD("\"flight.have_pack_v\":%d,\"flight.have_pitch\":0,\"flight.have_pos\":0,\"flight.have_roll\":0,\"flight.have_rssi\":0,",
        d->pack_mv > 0);
    ADD("\"flight.have_speed\":%d,\"flight.have_timer\":%d,\"flight.home_dir_deg\":0,\"flight.home_dist_m\":%d,\"flight.lat\":0,",
        d->speed_kmh >= 0, d->flight_s >= 0, d->dist_m >= 0 ? d->dist_m : 0);
    ADD("\"flight.lon\":0,\"flight.lq_pct\":%d,\"flight.osd_src\":0,\"flight.pack_v\":%.2f,\"flight.pitch_deg\":0,",
        d->rc_lq >= 0 ? d->rc_lq : 0, d->pack_mv > 0 ? d->pack_mv / 1000.0 : 0.0);
    ADD("\"flight.roll_deg\":0,\"flight.rssi_dbm\":0,\"flight.rssi_pct\":0,\"flight.sats\":%d,\"flight.speed_kmh\":%d,",
        m->sats >= 0 ? m->sats : 0, d->speed_kmh >= 0 ? d->speed_kmh : 0);
    ADD("\"flight.timer_s\":%d,\"imu.orientation_valid\":0,\"imu.rate_valid\":0,\"link.air_live_dbm\":0,\"link.air_power_mw\":%d,",
        d->flight_s >= 0 ? d->flight_s : 0, m->linked && d->air_mw > 0 ? d->air_mw + (d->air_auto != 0) : 0);
    ADD("\"link.bandwidth_step\":%d,\"link.distance_m\":%d,\"link.link_mbps\":0,\"link.standby\":%d,\"link.video_mbps\":%.2f,", step,
        m->linked && d->dist_m >= 0 ? d->dist_m : -1, m->linked && d->low_power == 1, m->linked && d->kbps > 0 ? d->kbps / 1000.0 : 0.0);
    ADD("\"link.vtx_temperature_c\":%d,\"link.vtx_temperature_valid\":%d,\"link.warning\":%d,", have_temp ? d->air_temp_c : 0, have_temp,
        !m->linked || d->link_pct < 0 ? 0 : d->link_pct < 25 ? 2 : d->link_pct < 50 ? 1 : 0);
    ADD("\"motion.bank_rad\":0,\"motion.dx\":0,\"motion.dy\":0,\"motion.reactivity\":0,\"osd.fresh\":%d,\"video.fps\":%d,", m->osd_fresh,
        m->linked && d->fps > 0 ? d->fps : 0);
    ADD("\"video.fresh\":%d,\"video.height\":%d,\"video.latency_ms\":%d,\"video.width\":%d,", m->linked, m->linked ? d->pic_h : 0,
        m->linked ? d->latency_ms : -1, m->linked ? m->video_width : 0);
    ADD("\"vrx.connected\":1,\"vrx.cpu_temperature_x100\":%s,\"vrx.distance_raw\":" NO_VALUE ",\"vrx.frequency_mhz\":%d,", cpu,
        m->linked ? d->mhz : 0);
    ADD("\"vrx.frequency_raw\":" NO_VALUE ",\"vrx.fresh\":1,\"vrx.link_valid\":%d,\"vrx.mcs\":%d,\"vrx.quality_raw\":" NO_VALUE ",",
        m->linked, m->mcs > -99 ? m->mcs + 2 : -1); /* the radio's number, two over the menu's */
    ADD("\"vrx.rf_temperature_raw\":" NO_VALUE ",\"vrx.voltage_mv\":0");
#undef ADD
}

/* The readings arrived: what of them changed goes into one "update", and into the next "snapshot" */
static void readings_changed(fpvos_srec *r, const uint8_t *data)
{
    readings in;
    memcpy(&in, data, sizeof in);
    char mode[8], values[VALUES_MAX], text[TEXT_MAX], hud[2u * HUD_BYTES + 1u];
    plain(mode, sizeof mode, in.d.mode, sizeof in.d.mode);
    values_json(values, sizeof values, &in.d, &in.m, mode);
    snprintf(text, sizeof text,
             "\"clock\":\"\",\"fc.firmware\":\"\",\"fc.variant\":\"\",\"flight.mode\":\"%s\",\"vtx.firmware\":\"\",\"vtx.identity\":\"\"", mode);
    packed p;
    hud_pack(&p, &in.d, &in.m, mode);
    for (size_t i = 0; i < p.n; i++) snprintf(hud + 2u * i, 3, "%02x", p.p[i]);

    const int new_hud = strcmp(hud, r->hud) != 0, new_text = strcmp(text, r->text) != 0, new_values = strcmp(values, r->values) != 0;
    if (r->tele && !r->snapshot_due && (new_hud || new_text || new_values)) {
        const char *comma = "";
        fputs("{\"data\":{", r->tele);
        if (new_hud) fprintf(r->tele, "\"hud_v1\":\"%s\"", hud), comma = ",";
        if (new_text) fprintf(r->tele, "%s\"text\":{%s}", comma, text), comma = ",";
        if (new_values) fprintf(r->tele, "%s\"values\":{%s}", comma, values);
        fprintf(r->tele, "},\"t_us\":%llu,\"type\":\"update\"}\n", video_us(r));
    }
    memcpy(r->hud, hud, sizeof r->hud);
    memcpy(r->text, text, sizeof r->text);
    memcpy(r->values, values, sizeof r->values);
}

/* ---- the file ---- */

static int write_all(fpvos_srec *r, const uint8_t *p, size_t n)
{
    while (n) {
        const ssize_t w = write(r->fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w, n -= (size_t)w, r->pos += (uint64_t)w;
    }
    return 0;
}

static int card_there(const char *mount)
{
    if (!*mount) return 1;
    FILE *f = fopen("/proc/mounts", "re");
    char line[512];
    int there = 0;
    while (f && !there && fgets(line, sizeof line, f)) {
        char at[256];
        there = sscanf(line, "%*s %255s", at) == 1 && !strcmp(at, mount);
    }
    if (f) fclose(f);
    return there;
}

static int room(const fpvos_srec *r)
{
    struct statvfs v;
    return statvfs(r->dir, &v) != 0 || (uint64_t)v.f_bavail * v.f_frsize > ROOM_LEFT;
}

static void make_dirs(const char *dir)
{
    char p[320];
    snprintf(p, sizeof p, "%s", dir);
    for (char *s = p + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        (void)mkdir(p, 0775);
        *s = '/';
    }
    (void)mkdir(p, 0775);
}

/* DJI_nnnn.MP4 after the highest number there, whoever took it. Never an existing file. */
static int new_file(fpvos_srec *r)
{
    make_dirs(r->dir);
    unsigned most = 0;
    DIR *d = opendir(r->dir);
    if (!d) return -1;
    for (struct dirent *e; (e = readdir(d)) != NULL; ) {
        unsigned n;
        if (sscanf(e->d_name, "DJI_%4u", &n) == 1 && n > most) most = n;
    }
    closedir(d);
    for (unsigned n = most + 1u; n < most + 100u; n++) {
        snprintf(r->name, sizeof r->name, "%s/DJI_%04u.MP4", r->dir, n % 10000u);
        r->fd = open(r->name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0664);
        if (r->fd >= 0) return 0;
        if (errno != EEXIST) break;
    }
    return -1;
}

static int file_open(fpvos_srec *r)
{
    if (new_file(r) != 0) return -1;
    r->pos = 0, r->decode_time = 0, r->frag_ticks = 0;
    r->n_samples = 0, r->n_chunks = 0, r->frag_first = 0;
    r->frag.len = 0, r->frag.bad = 0;
    r->created = (uint64_t)time(NULL) + 2082844800ull; /* from 1904 */

    buf b = { 0 };
    const size_t ftyp = box(&b, "ftyp");
    put(&b, "isom", 4), u32(&b, 0x200), put(&b, "isomiso6mp41", 12);
    end(&b, ftyp);
    r->hole = b.len;
    const size_t fr = box(&b, "free"); /* room for a data box's 64-bit header */
    zero(&b, 8);
    end(&b, fr);
    moov(&b, r, 0);
    const int bad = b.bad || write_all(r, b.p, b.len) != 0;
    free(b.p);
    if (bad) return -1;
    char side[sizeof r->name + 24];
    snprintf(side, sizeof side, "%s.telemetry.jsonl", r->name);
    r->tele = fopen(side, "we"); /* the video is recorded without it too */
    if (r->tele) fputs("{\"format\":\"kestrel.telemetry\",\"hud_codec\":1,\"timebase\":\"mp4_microseconds\",\"version\":1}\n", r->tele);
    r->snapshot_at = 0, r->snapshot_due = 1;
    printf("join: record: %s, %dx%d\n", r->name, r->info.width, r->info.height);
    return 0;
}

/* What is held goes to the card as one fragment */
static int fragment(fpvos_srec *r)
{
    const size_t n = r->n_samples - r->frag_first;
    if (!n) return 0;
    if (r->n_chunks == r->cap_chunks) {
        const size_t cap = r->cap_chunks ? r->cap_chunks * 2u : 1024u;
        chunk *c = realloc(r->chunks, cap * sizeof *c);
        if (!c) return -1;
        r->chunks = c, r->cap_chunks = cap;
    }
    uint64_t time = r->decode_time;
    for (size_t i = r->frag_first; i < r->n_samples; i++) time -= r->samples[i].dur;

    buf b = { 0 };
    const size_t moof = box(&b, "moof");
    const size_t mfhd = full(&b, "mfhd", 0, 0);
    u32(&b, (uint32_t)r->n_chunks + 1u);
    end(&b, mfhd);
    const size_t traf = box(&b, "traf");
    const size_t tfhd = full(&b, "tfhd", 0, 0x020000); /* offsets count from the moof */
    u32(&b, 1);
    end(&b, tfhd);
    const size_t tfdt = full(&b, "tfdt", 1, 0);
    u64(&b, time);
    end(&b, tfdt);
    const size_t trun = full(&b, "trun", 0, 0x000701); /* data offset; duration, size and flags of each */
    u32(&b, (uint32_t)n);
    const size_t offset = b.len;
    u32(&b, 0);
    for (size_t i = r->frag_first; i < r->n_samples; i++)
        u32(&b, r->samples[i].dur), u32(&b, r->samples[i].size), u32(&b, r->samples[i].key ? 0x02000000u : 0x01010000u);
    end(&b, trun);
    end(&b, traf);
    end(&b, moof);
    set32(&b, offset, (uint32_t)(b.len - moof + 8u));
    u32(&b, (uint32_t)(r->frag.len + 8u));
    put(&b, "mdat", 4);

    const uint64_t data = r->pos + b.len;
    const int bad = b.bad || r->frag.bad || write_all(r, b.p, b.len) != 0 || write_all(r, r->frag.p, r->frag.len) != 0;
    free(b.p);
    if (bad) return -1;
    (void)fdatasync(r->fd);
    if (r->tele && fflush(r->tele) == 0) (void)fdatasync(fileno(r->tele));
    r->chunks[r->n_chunks++] = (chunk){ data, (uint32_t)n };
    r->frag_first = r->n_samples;
    r->frag.len = 0;
    r->frag_ticks = 0;
    return 0;
}

/* The fragmented file becomes an ordinary one. It stays a playable fragmented file if this cannot be done. */
static void file_close(fpvos_srec *r)
{
    if (r->fd < 0) return;
    if (fragment(r) == 0 && r->n_chunks) {
        buf b = { 0 };
        const uint64_t index = r->pos;
        moov(&b, r, 1);
        if (!b.bad && write_all(r, b.p, b.len) == 0 && fdatasync(r->fd) == 0) {
            const uint64_t size = index - r->hole;
            uint8_t h[16] = { 0, 0, 0, 1, 'm', 'd', 'a', 't' };
            for (int i = 0; i < 8; i++) h[8 + i] = (uint8_t)(size >> (56 - 8 * i));
            if (pwrite(r->fd, h, sizeof h, (off_t)r->hole) != (ssize_t)sizeof h) printf("join: record: left fragmented\n");
            (void)fdatasync(r->fd);
        }
        free(b.p);
    }
    (void)close(r->fd);
    r->fd = -1;
    if (r->tele) (void)fclose(r->tele), r->tele = NULL;
    printf("join: record: closed %s, %zu pictures, %u.%u s\n", r->name, r->n_samples,
           (unsigned)(r->decode_time / TIMESCALE), (unsigned)(r->decode_time % TIMESCALE / (TIMESCALE / 10u)));
    if (!r->n_chunks) { /* not one picture in it */
        char side[sizeof r->name + 24];
        snprintf(side, sizeof side, "%s.telemetry.jsonl", r->name);
        (void)unlink(side);
        (void)unlink(r->name);
    }
}

/* The picture's NAL units with lengths, without the parameter sets, which are in the index */
static uint32_t add_nals(buf *b, const uint8_t *p, size_t len)
{
    const size_t from = b->len;
    size_t at = 0, n;
    const uint8_t *nal;
    while ((n = next_nal(p, len, &at, &nal)) != 0) {
        const int type = nal[0] >> 1 & 0x3f;
        if (type >= 32 && type <= 34) continue;
        u32(b, (uint32_t)n);
        put(b, nal, n);
    }
    return (uint32_t)(b->len - from);
}

/* The picture before this one lasted until now */
static void last_lasted(fpvos_srec *r, uint64_t ticks)
{
    if (!r->n_samples || r->frag_first == r->n_samples) return; /* on the card already */
    sample *s = &r->samples[r->n_samples - 1u];
    const uint64_t d = ticks - r->last_ticks;
    if (ticks <= r->last_ticks || d > 2u * TIMESCALE) return; /* a clock that jumped: keep the guess */
    r->decode_time += d - s->dur;
    r->frag_ticks += d - s->dur;
    s->dur = (uint32_t)d;
}

/* -1: the recording cannot go on */
static int picture(fpvos_srec *r, const au *a)
{
    const uint64_t ticks = a->time_us * 9u / 100u;
    params set;
    const int whole = a->key && take_params(a->data, a->len, &set);
    if (whole && (r->fd < 0 || memcmp(&set, &r->set, sizeof set) || r->pos >= r->max_bytes)) {
        file_close(r);
        r->set = set;
        if (parse_sps(set.nal[1], set.len[1], &r->info) != 0) return 0; /* the next keyframe may do */
        if (file_open(r) != 0) return -1;
    }
    if (r->fd < 0) return 0;
    last_lasted(r, ticks);
    if (r->frag_ticks >= FRAG_TICKS || r->frag.len >= FRAG_BYTES) {
        if (fragment(r) != 0 || !room(r)) return -1;
    }
    if (r->n_samples == r->cap_samples) {
        const size_t cap = r->cap_samples ? r->cap_samples * 2u : 8192u;
        sample *s = realloc(r->samples, cap * sizeof *s);
        if (!s) return -1;
        r->samples = s, r->cap_samples = cap;
    }
    const uint32_t size = add_nals(&r->frag, a->data, a->len);
    if (!size) return 0;
    if (r->snapshot_due || r->decode_time - r->snapshot_at >= SNAPSHOT) snapshot(r);
    const uint32_t guess = r->n_samples ? r->samples[r->n_samples - 1u].dur : NOMINAL;
    r->samples[r->n_samples++] = (sample){ size, guess, (uint8_t)(a->key != 0) };
    r->decode_time += guess;
    r->frag_ticks += guess;
    r->last_ticks = ticks;
    return r->frag.bad ? -1 : 0;
}

/* -1: the recording cannot go on */
static int item(fpvos_srec *r, const au *a)
{
    if (a->kind == SCREEN) screen_changed(r, a->data);
    else if (a->kind == READINGS) readings_changed(r, a->data);
    else return picture(r, a);
    return 0;
}

/* ---- the thread ---- */

static au *take(fpvos_srec *r)
{
    au *a = r->head;
    if (a) {
        r->head = a->next;
        if (!r->head) r->tail = NULL;
        r->queued -= a->len;
    }
    return a;
}

static void refuse(fpvos_srec *r, const char *why)
{
    printf("join: record: stopped: %s\n", why);
    /* fpvOS has these two words for it (dvr/writer.cpp) */
    __atomic_store_n(&r->failure, strstr(why, "full") ? "CARD FULL" : "CARD ERROR", __ATOMIC_RELEASE);
    (void)unlink(r->request);
    __atomic_store_n(&r->on, 0, __ATOMIC_RELEASE);
    file_close(r);
}

static void *writer(void *arg)
{
    fpvos_srec *r = arg;
    uint64_t looked = 0, got = 0;
    pthread_setname_np(pthread_self(), "fpvos_record");
    for (;;) {
        pthread_mutex_lock(&r->mu);
        if (!r->head && !r->quit) {
            struct timespec t;
            clock_gettime(CLOCK_REALTIME, &t);
            t.tv_nsec += POLL_US * 1000l;
            if (t.tv_nsec >= 1000000000l) t.tv_sec++, t.tv_nsec -= 1000000000l;
            (void)pthread_cond_timedwait(&r->cv, &r->mu, &t);
        }
        au *a = take(r);
        const int quit = r->quit;
        const uint32_t dropped = r->dropped;
        r->dropped = 0;
        pthread_mutex_unlock(&r->mu);

        const uint64_t now = now_us();
        if (dropped) printf("join: record: the card is too slow, %u pictures left out\n", dropped);
        if (!quit && now - looked >= POLL_US) {
            looked = now;
            const int want = access(r->request, F_OK) == 0, on = __atomic_load_n(&r->on, __ATOMIC_ACQUIRE);
            if (want && !on) {
                if (!card_there(r->mount)) refuse(r, "no SD card");
                else if (make_dirs(r->dir), !room(r)) refuse(r, "the SD card is full");
                else got = now, __atomic_store_n(&r->on, 1, __ATOMIC_RELEASE);
            } else if (!want && on) {
                __atomic_store_n(&r->on, 0, __ATOMIC_RELEASE);
                for (;;) { /* what came before the stop */
                    if (a) { (void)item(r, a); free(a); }
                    pthread_mutex_lock(&r->mu);
                    a = take(r);
                    pthread_mutex_unlock(&r->mu);
                    if (!a) break;
                }
                file_close(r);
            }
        }
        if (a) {
            if (a->kind == PICTURE) got = now;
            if (__atomic_load_n(&r->on, __ATOMIC_ACQUIRE) && item(r, a) != 0)
                refuse(r, "cannot write to the SD card");
            free(a);
        } else if (quit) {
            break;
        } else if (r->fd >= 0 && now - got >= IDLE_US && fragment(r) != 0) {
            refuse(r, "cannot write to the SD card");
        }
        __atomic_store_n(&r->waiting, __atomic_load_n(&r->on, __ATOMIC_ACQUIRE) && (r->fd < 0 || r->pos >= r->max_bytes),
                         __ATOMIC_RELEASE);
    }
    file_close(r);
    return NULL;
}

fpvos_srec *fpvos_srec_new(const char *request, const char *dir, const char *mount, uint64_t max_bytes)
{
    fpvos_srec *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    snprintf(r->request, sizeof r->request, "%s", request);
    snprintf(r->dir, sizeof r->dir, "%s", dir);
    snprintf(r->mount, sizeof r->mount, "%s", mount ? mount : "");
    r->max_bytes = max_bytes;
    r->fd = -1;
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->cv, NULL);
    if (pthread_create(&r->thread, NULL, writer, r) != 0) {
        pthread_mutex_destroy(&r->mu);
        pthread_cond_destroy(&r->cv);
        free(r);
        return NULL;
    }
    return r;
}

static void queue(fpvos_srec *r, int kind, const void *data, size_t len, int keyframe, uint64_t time_us)
{
    if (!r || !len || !__atomic_load_n(&r->on, __ATOMIC_ACQUIRE)) return;
    au *a = malloc(sizeof *a + len);
    pthread_mutex_lock(&r->mu);
    if (!a || r->queued + len > QUEUE_BYTES) {
        if (kind == PICTURE) r->dropped++;
        free(a);
    } else {
        a->next = NULL;
        a->time_us = time_us;
        a->len = len;
        a->kind = kind;
        a->key = keyframe;
        memcpy(a->data, data, len);
        if (r->tail) r->tail->next = a;
        else r->head = a;
        r->tail = a;
        r->queued += len;
        pthread_cond_signal(&r->cv);
    }
    pthread_mutex_unlock(&r->mu);
}

void fpvos_srec_au(fpvos_srec *r, const uint8_t *annexb, size_t len, int keyframe, uint64_t time_us)
{
    queue(r, PICTURE, annexb, len, keyframe, time_us);
}

void fpvos_srec_osd(fpvos_srec *r, const ar8030_osd_screen *s)
{
    uint16_t grid[CELLS]; /* the font's glyph: the character, and its page */
    for (int y = 0; y < AR8030_OSD_ROWS; y++)
        for (int x = 0; x < AR8030_OSD_COLS; x++)
            grid[y * AR8030_OSD_COLS + x] = (uint16_t)(s->cell[y][x] | (s->attr[y][x] & 3u) << 8);
    queue(r, SCREEN, grid, sizeof grid, 0, 0);
}

void fpvos_srec_readings(fpvos_srec *r, const fpvos_hud_data *d, const fpvos_srec_more *more)
{
    const readings now = { *d, *more };
    queue(r, READINGS, &now, sizeof now, 0, 0);
}

int fpvos_srec_wants_key(fpvos_srec *r) { return r && __atomic_load_n(&r->waiting, __ATOMIC_ACQUIRE); }

const char *fpvos_srec_take_failure(fpvos_srec *r) { return r ? __atomic_exchange_n(&r->failure, NULL, __ATOMIC_ACQ_REL) : NULL; }

int fpvos_srec_active(fpvos_srec *r) { return r && __atomic_load_n(&r->on, __ATOMIC_ACQUIRE); }

void fpvos_srec_free(fpvos_srec *r)
{
    if (!r) return;
    pthread_mutex_lock(&r->mu);
    r->quit = 1;
    pthread_cond_signal(&r->cv);
    pthread_mutex_unlock(&r->mu);
    pthread_join(r->thread, NULL);
    for (au *a; (a = take(r)) != NULL; ) free(a);
    pthread_mutex_destroy(&r->mu);
    pthread_cond_destroy(&r->cv);
    free(r->frag.p);
    free(r->samples);
    free(r->chunks);
    free(r);
}
