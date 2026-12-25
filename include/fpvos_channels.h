/*
 * fpvos_channels.h — the channels the list offers, and the file that keeps the last one.
 *
 * We transmit, so only fpvOS channels that lie wholly within 5725..5875 MHz: the transmit path was set up and measured in
 * that range. The bench command takes all 42.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FPVOS_CHANNELS_H
#define FPVOS_CHANNELS_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tg_fpvos_contract.h"

/* index: the radio firmware's table, what --channel= and the settings file hold. number: what the air unit and fpvDROID call
 * it (12 channels in order of frequency, docs/n3-debug.md), and what the goggles show. */
static const struct { int index, mhz, number; } FPVOS_CH[] = { { 23, 5740, 8 }, { 24, 5770, 9 }, { 25, 5805, 10 }, { 15, 5839, 11 } };
#define FPVOS_NCH ((int)(sizeof FPVOS_CH / sizeof *FPVOS_CH))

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

/* Keep it as the last channel */
static inline void fpvos_ch_save(const char *data_dir, int index) {
    char path[320];
    snprintf(path, sizeof path, "%s/" TG_FPVOS_CONF_FILE, data_dir);
    FILE *f = fopen(path, "we");
    if (!f) return;
    (void)fprintf(f, "channel=%d\n", index);
    (void)fclose(f);
}

/* The last channel; the default when there is none, or one the list does not have. */
static inline int fpvos_ch_load(const char *data_dir) {
    char path[320], line[64];
    int ch = TG_FPVOS_OPEN8030_DEFAULT_CHANNEL;
    snprintf(path, sizeof path, "%s/" TG_FPVOS_CONF_FILE, data_dir);
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, "channel=", 8) && fpvos_ch_row(atoi(line + 8)) >= 0) ch = atoi(line + 8);
    if (f) fclose(f);
    return ch;
}

#endif /* FPVOS_CHANNELS_H */
