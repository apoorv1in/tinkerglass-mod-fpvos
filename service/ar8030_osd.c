/*
 * ar8030_osd.c — fpvOS FE A5 telemetry/OSD parser and CRC-32C air command builder.
 *
 * Derived from apoorv1in/fpvDROID native/ar8030/osd.h & native/fpvos/reply_make.h
 * (GPL-2.0-or-later).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "ar8030_osd.h"

#include <string.h>

static uint8_t crc8_dvb_s2(uint8_t crc, uint8_t v) {
    crc ^= v;
    for (int i = 0; i < 8; i++) {
        unsigned v2 = (unsigned)crc << 1;
        crc = (uint8_t)((crc & 0x80u) ? (v2 ^ 0xd5u) : v2);
    }
    return crc;
}

static int apply_osd_frame(ar8030_osd_parser *p, const uint8_t *payload, size_t size) {
    if (size < 3u || payload[0] != 0x35u) return 0;
    memset(p->screen.cell, 0, sizeof p->screen.cell);
    memset(p->screen.attr, 0, sizeof p->screen.attr);
    for (size_t i = 3u; i + 4u <= size;) {
        size_t total = payload[i];
        size_t row = payload[i + 1u];
        size_t col = payload[i + 2u];
        if (total < 4u || i + total > size) break;
        for (size_t k = 0u; k + 4u < total; k++) {
            if (row < (size_t)AR8030_OSD_ROWS && col + k < (size_t)AR8030_OSD_COLS) {
                p->screen.cell[row][col + k] = payload[i + 4u + k];
                p->screen.attr[row][col + k] = payload[i + 3u];
            }
        }
        i += total;
    }
    p->screen.count++;
    return 1;
}

static int msp_restart(ar8030_osd_parser *p, uint8_t v) {
    p->msp_len = 0u;
    if (v == '$') p->msp_buf[p->msp_len++] = v;
    return 0;
}

static int msp_feed_byte(ar8030_osd_parser *p, uint8_t v) {
    if (p->msp_len >= sizeof p->msp_buf) return msp_restart(p, v);
    p->msp_buf[p->msp_len++] = v;
    size_t n = p->msp_len;

    if ((n == 1u && v != '$') ||
        (n == 2u && v != 'X') ||
        (n == 3u && v != '>' && v != '<')) {
        return msp_restart(p, v);
    }
    if (n < 8u) return 0;

    size_t size = (size_t)p->msp_buf[6] | ((size_t)p->msp_buf[7] << 8);
    if (size > AR8030_MSP_MAX_SIZE) return msp_restart(p, v);
    if (n < 9u + size) return 0;

    uint8_t crc = 0u;
    for (size_t i = 3u; i + 1u < n; i++) crc = crc8_dvb_s2(crc, p->msp_buf[i]);
    uint16_t func = (uint16_t)((uint16_t)p->msp_buf[4] | ((uint16_t)p->msp_buf[5] << 8));
    int ok = (crc == p->msp_buf[n - 1u]) && (func == 182u) &&
             apply_osd_frame(p, p->msp_buf + 8u, size);
    p->msp_len = 0u;
    return ok;
}

/* one "key=value" line's value, if the line is this key's */
static const char *value_of(const char *s, const char *eol, const char *key) {
    const size_t n = strlen(key);
    return (size_t)(eol - s) > n && !memcmp(s, key, n) && s[n] == '=' ? s + n + 1u : NULL;
}

/* printable text of a value, of the allowed characters if given */
static void copy_value(char *out, size_t cap, const char *v, const char *eol, const char *allowed) {
    size_t n = strlen(out);
    for (; v < eol && n + 1u < cap; v++)
        if (*v >= 32 && *v < 127 && (!allowed || strchr(allowed, *v))) out[n++] = *v;
    out[n] = 0;
}

/* modes= and 4x3= both list modes */
static void add_modes(ar8030_air_report *a, const char *v, const char *eol) {
    const size_t n = strlen(a->modes);
    if (n && n + 1u < sizeof a->modes) {
        a->modes[n] = ',';
        a->modes[n + 1u] = 0;
    }
    copy_value(a->modes, sizeof a->modes, v, eol, "0123456789x@,");
}

static uint16_t camera_of(const char *v, const char *eol) {
    static const struct {
        const char *name;
        uint16_t bits;
    } names[] = {
        { "rotate", AR8030_CAM_ROTATE }, { "scene", AR8030_CAM_SCENE }, { "ev", AR8030_CAM_EV },
        { "wb", AR8030_CAM_WB | AR8030_CAM_WB_KELVIN }, { "wb_lock", AR8030_CAM_WB | AR8030_CAM_WB_LOCK }, { "sat", AR8030_CAM_SAT },
        { "contrast", AR8030_CAM_CONTRAST }, { "sharpness", AR8030_CAM_SHARPNESS }, { "3dnr", AR8030_CAM_3DNR }, { "focus", AR8030_CAM_FOCUS },
    };
    uint16_t bits = 0u;
    while (v < eol) {
        const char *end = memchr(v, ',', (size_t)(eol - v));
        if (!end) end = eol;
        for (size_t i = 0u; i < sizeof names / sizeof names[0]; i++)
            if (strlen(names[i].name) == (size_t)(end - v) && !memcmp(v, names[i].name, (size_t)(end - v))) bits |= names[i].bits;
        v = end + 1;
    }
    return bits;
}

/* The info message is "key=value" lines. Each says everything anew. */
static void take_info(ar8030_osd_parser *p) {
    static const struct {
        const char *key;
        uint8_t flag;
    } flags[] = {
        { "864p144", AR8030_AIR_864P144 }, { "1080p120", AR8030_AIR_1080P120 }, { "720p90", AR8030_AIR_720P90 }, { "50fps", AR8030_AIR_50FPS },
        { "pwr400", AR8030_AIR_PWR400 },   { "maxexp", AR8030_AIR_MAXEXP },     { "antiflicker", AR8030_AIR_ANTIFLICKER },
    };
    ar8030_air_report *a = &p->air;
    const char *s = p->info, *end = s + p->info_len, *v;
    int listed = 0;
    a->have_info = 1;
    a->flags = a->strips = 0u;
    a->camera = 0u;
    a->model[0] = a->os[0] = a->version[0] = a->radio_fw[0] = a->sensor[0] = a->modes[0] = a->fov[0] = 0;
    while (s < end) {
        const char *eol = memchr(s, '\n', (size_t)(end - s));
        if (!eol) eol = end;
        if ((v = value_of(s, eol, "modes")) || (v = value_of(s, eol, "4x3"))) add_modes(a, v, eol);
        else if ((v = value_of(s, eol, "model"))) copy_value(a->model, sizeof a->model, v, eol, NULL);
        else if ((v = value_of(s, eol, "os"))) copy_value(a->os, sizeof a->os, v, eol, NULL);
        else if ((v = value_of(s, eol, "ver"))) copy_value(a->version, sizeof a->version, v, eol, NULL);
        else if ((v = value_of(s, eol, "radiofw"))) copy_value(a->radio_fw, sizeof a->radio_fw, v, eol, NULL);
        else if ((v = value_of(s, eol, "sensor"))) copy_value(a->sensor, sizeof a->sensor, v, eol, NULL);
        else if ((v = value_of(s, eol, "fov"))) copy_value(a->fov, sizeof a->fov, v, eol, NULL);
        else if ((v = value_of(s, eol, "board"))) a->board = v < eol && eol - v >= 3 ? (uint16_t)((v[0] - '0') * 100 + (v[1] - '0') * 10 + (v[2] - '0')) : 0u;
        else if ((v = value_of(s, eol, "strips"))) { /* "N/M" */
            const char *m = memchr(v, '/', (size_t)(eol - v));
            if (m && m + 1 < eol && m[1] >= '0' && m[1] <= '9') a->strips = (uint8_t)(m[1] - '0');
        } else if ((v = value_of(s, eol, "cam_ctrl")) || (v = value_of(s, eol, "cam"))) {
            a->camera = camera_of(v, eol);
            listed = 1;
        } else {
            for (size_t i = 0u; i < sizeof flags / sizeof flags[0]; i++)
                if ((v = value_of(s, eol, flags[i].key)) && v < eol && *v == '1') a->flags |= flags[i].flag;
        }
        s = eol + 1;
    }
    /* A P1 Air that lists none applies none */
    if (!listed && !strstr(a->model, "P1 Air")) a->camera = AR8030_CAM_UNLISTED;
}

/* The settings report: a body of 49 bytes, then {length, tag, value} */
static void take_settings(ar8030_air_report *a, const uint8_t *pl, size_t len) {
    const uint8_t *b = pl + 1;
    a->have_settings = 1;
    a->ev_x10 = (int8_t)b[9];
    a->scene = b[10];
    a->saturation = b[11];
    a->sharpness = b[12];
    a->awb = (int16_t)((uint16_t)b[13] | (uint16_t)b[14] << 8);
    a->angle = b[15];
    a->width = (uint16_t)((uint16_t)b[17] | (uint16_t)b[18] << 8);
    a->height = (uint16_t)((uint16_t)b[19] | (uint16_t)b[20] << 8);
    a->fps = b[21];
    a->focus = b[22];
    a->dnr = b[35];
    a->contrast = (uint8_t)(b[47] >> 4);
    for (size_t i = 50u; i + 2u < len; i += pl[i]) {
        if (pl[i] < 3u || i + pl[i] > len) break;
        if (pl[i + 1u] == 0x11u && pl[i + 2u] == 7u) a->board = 472u;
    }
}

/* up to n bytes of the info message that is on its way */
static size_t info_add(ar8030_osd_parser *p, const uint8_t *d, size_t n) {
    if (n > p->info_want) n = p->info_want;
    memcpy(p->info + p->info_len, d, n);
    p->info_len += n;
    p->info_want -= n;
    if (!p->info_want) take_info(p);
    return n;
}

void ar8030_osd_init(ar8030_osd_parser *p) {
    if (!p) return;
    memset(p, 0, sizeof *p);
    p->air.temp_c = AR8030_NO_TEMP;
    p->air.low_power = p->air.encoder = p->air.paused = -1;
    p->air.low_setting = -1;
}

int ar8030_osd_push(ar8030_osd_parser *p, const uint8_t *d, size_t n) {
    if (!p || !d) return 0;
    int fresh = 0;
    size_t i = 0u;
    if (p->info_want) { /* the rest of an info message comes first, unless it never came */
        if (n >= 2u && d[0] == 0xfeu && d[1] == 0xa5u) p->info_want = 0u;
        else i = info_add(p, d, n);
    }
    while (i + 11u <= n) {
        if (d[i] != 0xfeu || d[i + 1u] != 0xa5u) {
            i++;
            continue;
        }
        size_t len = (size_t)((uint32_t)d[i + 4u] | ((uint32_t)d[i + 5u] << 8)) >> 4;
        uint8_t type = d[i + 6u];
        if (type == 5u && len >= 34u && i + 21u <= n) {
            int t = (int)(int8_t)d[i + 7u];
            p->air.temp_c = (t == 0 || t == 127) ? AR8030_NO_TEMP : t;
            p->air.power = (uint16_t)((uint16_t)d[i + 15u] | ((uint16_t)d[i + 16u] << 8));
            if (len >= 31u && i + 37u <= n && d[i + 36u] != 0u) {
                float cur = (float)d[i + 36u] / 4.0f;
                p->air.dbm = (p->air.dbm != 0.0f) ? (p->air.dbm + (cur - p->air.dbm) / 4.0f) : cur;
            }
            p->air.low_power = (len >= 30u && i + 36u <= n) ? (int8_t)(d[i + 35u] & 1u) : (int8_t)-1;
            const int state = len >= 30u && i + 36u <= n;
            p->air.encoder = state ? (int8_t)(d[i + 35u] >> 1 & 1u) : (int8_t)-1;
            p->air.paused = state ? (int8_t)(d[i + 35u] >> 2 & 1u) : (int8_t)-1;
            if (len >= 39u && i + 45u <= n) {
                p->air.no_picture = d[i + 43u];
                p->air.not_sent = d[i + 44u] & 15u;
            }
            p->air.count++;
            i += 7u + len;
        } else if (type == 4u && len >= 16u && i + 22u <= n) {
            p->air.low_setting = (int8_t)(d[i + 21u] & 1u);
            p->air.features = d[i + 7u] == 'K' && d[i + 8u] == 'A' ? d[i + 10u] : 0u;
            i += 7u + len;
        } else if (type == 3u && len >= 50u && i + 6u + len <= n) {
            take_settings(&p->air, d + i + 6u, len);
            i += 6u + len;
        } else if (type == 0x50u && len <= sizeof p->info) {
            p->info_len = 0u;
            p->info_want = len;
            i += 7u;
            i += info_add(p, d + i, n - i);
        } else if (type == 2u && i + 7u + len <= n) {
            for (size_t k = 0u; k < len; k++) fresh |= msp_feed_byte(p, d[i + 7u + k]);
            i += 7u + len;
        } else {
            i += 2u;
        }
    }
    return fresh;
}

uint32_t ar8030_crc32c_raw(const uint8_t *data, size_t len) {
    uint32_t c = 0u;
    for (size_t i = 0u; i < len; i++) {
        c ^= data[i];
        for (int b = 0; b < 8; b++) {
            c = (c & 1u) ? ((c >> 1) ^ 0x82f63b78u) : (c >> 1);
        }
    }
    return c;
}

int ar8030_build_air_cmd(uint8_t seq, uint8_t command,
                         const uint8_t *payload, size_t payload_len,
                         uint8_t *out, size_t out_cap) {
    if (!out || (payload_len > 0u && !payload) || payload_len > 88u) return -1;
    size_t body_len = 7u + payload_len + 1u; /* FE A5 chk seq len_lo len_hi cmd [payload] 0 */
    size_t total = body_len + 4u;            /* + CRC-32C */
    if (out_cap < total) return -2;

    uint32_t n_field = (uint32_t)(payload_len + 1u) << 4;
    out[0] = 0xfeu;
    out[1] = 0xa5u;
    out[2] = (uint8_t)((seq + (n_field & 0xffu) + ((n_field >> 8) & 0xffu)) & 0xffu);
    out[3] = seq;
    out[4] = (uint8_t)(n_field & 0xffu);
    out[5] = (uint8_t)((n_field >> 8) & 0xffu);
    out[6] = command;
    if (payload_len > 0u) memcpy(out + 7u, payload, payload_len);
    out[7u + payload_len] = 0u;

    uint32_t crc = ar8030_crc32c_raw(out, body_len);
    out[body_len + 0u] = (uint8_t)(crc & 0xffu);
    out[body_len + 1u] = (uint8_t)((crc >> 8) & 0xffu);
    out[body_len + 2u] = (uint8_t)((crc >> 16) & 0xffu);
    out[body_len + 3u] = (uint8_t)((crc >> 24) & 0xffu);
    return (int)total;
}
