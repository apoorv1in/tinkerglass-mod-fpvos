/*
 * fpvos_channels.h — the channels the list offers, and the file that keeps the last one.
 *
 * A channel the user picks is stayed on. AUTO moves to a quieter one when the link begins, AUTO HOP leaves the choice to the air unit
 * (fpvos_hop.h). Both move the running link; the air unit forgets them when it restarts, so it is told anew with every link.
 *
 * We transmit, so only fpvOS channels that lie wholly within 5725..5875 MHz: the transmit path was set up and measured in
 * that range. The bench command takes all 42.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FPVOS_CHANNELS_H
#define FPVOS_CHANNELS_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tg_fpvos_contract.h"

/* index: the radio firmware's table, what --channel= and the settings file hold. number: what the air unit and fpvDROID call
 * it (12 channels in order of frequency, docs/n3-debug.md), and what the goggles show. */
static const struct { int index, mhz, number; } FPVOS_CH[] = { { 23, 5740, 8 }, { 24, 5770, 9 }, { 25, 5805, 10 }, { 15, 5839, 11 } };
#define FPVOS_NCH ((int)(sizeof FPVOS_CH / sizeof *FPVOS_CH))

/* What is chosen besides the last channel */
#define FPVOS_CH_FIXED 1
#define FPVOS_CH_AUTO  0
#define FPVOS_CH_HOP   (-2)

static inline int fpvos_ch_row(int index) {
    for (int i = 0; i < FPVOS_NCH; i++) if (FPVOS_CH[i].index == index) return i;
    return -1;
}

/* The number to show; a channel the list does not have keeps its index */
static inline int fpvos_ch_number(int index) {
    const int row = fpvos_ch_row(index);
    return row < 0 ? index : FPVOS_CH[row].number;
}

/* The channel the search tries after this one: every one of the list in turn */
static inline int fpvos_ch_next(int index) { return FPVOS_CH[(fpvos_ch_row(index) + 1) % FPVOS_NCH].index; }

static inline int fpvos_ch_mhz(int index) {
    const int row = fpvos_ch_row(index);
    return row < 0 ? 0 : FPVOS_CH[row].mhz;
}

/* The last channel; the default when there is none, or one the list does not have. `*chosen`: FPVOS_CH_*. */
static inline int fpvos_ch_read(const char *data_dir, int *chosen) {
    char path[320], line[64];
    int ch = TG_FPVOS_OPEN8030_DEFAULT_CHANNEL, mode = FPVOS_CH_FIXED;
    snprintf(path, sizeof path, "%s/" TG_FPVOS_CONF_FILE, data_dir);
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) {
        if (!strncmp(line, "channel=", 8) && fpvos_ch_row(atoi(line + 8)) >= 0) ch = atoi(line + 8);
        if (!strncmp(line, "choose=auto", 11)) mode = FPVOS_CH_AUTO;
        if (!strncmp(line, "choose=hop", 10)) mode = FPVOS_CH_HOP;
    }
    if (f) fclose(f);
    if (chosen) *chosen = mode;
    return ch;
}
static inline int fpvos_ch_load(const char *data_dir) { return fpvos_ch_read(data_dir, NULL); }
static inline int fpvos_ch_chosen(const char *data_dir) {
    int mode = FPVOS_CH_FIXED;
    (void)fpvos_ch_read(data_dir, &mode);
    return mode;
}

static inline void fpvos_ch_write(const char *data_dir, int index, int chosen) {
    char path[320];
    snprintf(path, sizeof path, "%s/" TG_FPVOS_CONF_FILE, data_dir);
    FILE *f = fopen(path, "we");
    if (!f) return;
    (void)fprintf(f, "channel=%d\n", index);
    if (chosen != FPVOS_CH_FIXED) (void)fprintf(f, "choose=%s\n", chosen == FPVOS_CH_HOP ? "hop" : "auto");
    (void)fclose(f);
}
/* Keep it as the last channel */
static inline void fpvos_ch_save(const char *data_dir, int index) { fpvos_ch_write(data_dir, index, fpvos_ch_chosen(data_dir)); }
static inline void fpvos_ch_choose(const char *data_dir, int chosen) { fpvos_ch_write(data_dir, fpvos_ch_load(data_dir), chosen); }

/* AUTO: how loud each channel was before the link, dB: on average, and in its quieter moments. */
typedef struct { int known; float mean[FPVOS_NCH], low[FPVOS_NCH]; } fpvos_ch_levels;
#define FPVOS_CH_QUIETER 6.0f /* dB: for less it does not move */

#define FPVOS_CH_CLEAN 25     /* dB: the signal this much over the noise on the channel in use: it stays, whatever the levels say */
#define FPVOS_CH_LOOK_S 10    /* for so long it waits for that: the modem knows it only from links of 10 MHz and more */

/* The quietest one if it is that much quieter than `now`, else `now`. By the levels alone: the air unit was mostly sending on `now` already, and its
 * pauses do not show in them (2026-12-28: 105 dB, 99 in the quietest moments, 62 on the others), so ask only if the link does not tell better. */
static inline int fpvos_ch_quietest(const fpvos_ch_levels *l, int now) {
    const int is = fpvos_ch_row(now);
    int to = -1;
    if (!l->known || is < 0) return now;
    for (int i = 0; i < FPVOS_NCH; i++) if (i != is && (to < 0 || l->mean[i] < l->mean[to])) to = i;
    return l->low[is] - l->mean[to] >= FPVOS_CH_QUIETER ? FPVOS_CH[to].index : now;
}

/* What the air unit is told, step by step, once a second while it is linked: which channels it may use, then where to go. A second
 * apart, as it takes some 0.5 s over each. */
enum { FPVOS_PLACE_NOTHING, FPVOS_PLACE_LIST, FPVOS_PLACE_GO, FPVOS_PLACE_THERE, FPVOS_PLACE_NOT };
#define FPVOS_PLACE_WAIT_S 6
#define FPVOS_PLACE_TRIES  3
typedef struct {
    int      begun, chosen, step, waited, failed, looked;
    uint32_t links;
    int      to;                /* a channel's index */
    int      khz[FPVOS_NCH], n; /* the list */
} fpvos_place;

/* `links`: counts the times it took us; `now`: the channel the link is on; `clean`: how far its signal is over the noise in its pauses, dB, 0: not known */
static inline int fpvos_place_step(fpvos_place *p, int chosen, uint32_t links, int now, const fpvos_ch_levels *l, int clean) {
    if (!p->begun || chosen != p->chosen) {
        p->failed = p->looked = 0;
        p->step = 1;
    } else if (links != p->links) { /* a new link: it may have forgotten, or not have got there */
        if (p->step == 3 && now != p->to) p->failed++;
        p->step = p->failed < FPVOS_PLACE_TRIES ? 1 : 0;
        if (!p->step) {
            p->links = links;
            return FPVOS_PLACE_NOT;
        }
    }
    p->begun = 1;
    p->chosen = chosen;
    p->links = links;
    switch (p->step) {
    case 1:
        p->to = chosen > 0 ? chosen : chosen == FPVOS_CH_AUTO ? fpvos_ch_quietest(l, now) : now;
        if (chosen == FPVOS_CH_AUTO && p->to != now) {
            if (!clean && p->looked++ < FPVOS_CH_LOOK_S) return FPVOS_PLACE_NOTHING;
            if (clean >= FPVOS_CH_CLEAN) p->to = now;
        }
        p->n = 0;
        for (int i = 0; i < FPVOS_NCH; i++) if (chosen <= 0 || FPVOS_CH[i].index == chosen) p->khz[p->n++] = FPVOS_CH[i].mhz * 1000;
        p->step = 2;
        return FPVOS_PLACE_LIST;
    case 2:
        if (chosen == FPVOS_CH_HOP) p->to = now;
        p->step = 3;
        p->waited = 0;
        return FPVOS_PLACE_GO;
    case 3:
        if (chosen == FPVOS_CH_HOP || now == p->to) {
            p->step = p->failed = 0;
            return FPVOS_PLACE_THERE;
        }
        if (++p->waited < FPVOS_PLACE_WAIT_S) return FPVOS_PLACE_NOTHING;
        p->step = ++p->failed < FPVOS_PLACE_TRIES ? 1 : 0;
        return p->step ? FPVOS_PLACE_NOTHING : FPVOS_PLACE_NOT;
    default:
        return FPVOS_PLACE_NOTHING;
    }
}

#endif /* FPVOS_CHANNELS_H */
