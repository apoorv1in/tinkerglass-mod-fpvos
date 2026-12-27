/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * The camera stream recorder: the air unit's H.265 pictures, as received, into DJI_nnnn.MP4 on the SD card. Nothing is
 * decoded or encoded for it, and no HUD or OSD is in the file.
 *
 * A thread of its own writes, so a slow card never holds up the video. It records while the request file exists, and
 * removes that file when it cannot (no card, card full, a write error).
 *
 * The file is written a second at a time in fragments, which play even if the power goes. A stop makes it an ordinary
 * MP4: one index at the end, and everything before it turned into one data box.
 *
 * Beside each file, DJI_nnnn.MP4.telemetry.jsonl: the OSD, the HUD and the readings against the video's time, in fpvOS's
 * format (kestrel-gnd docs/ascent-recordings.md; walksnail-osd-tool reads it). A header line, then "snapshot" records
 * (all of it, at least every two seconds) and "update" records (what changed). "hud_v1" is what fpvOS's HUD would show,
 * in the layout of fpvOS's own recordings: 5 flags a panel and 4 alerts (later kestrel-gnd sources write 6 and 7).
 */
#ifndef FPVOS_STREAMREC_H
#define FPVOS_STREAMREC_H

#include <stddef.h>
#include <stdint.h>

#include "ar8030_osd.h"
#include "fpvos_hud.h"

typedef struct fpvos_srec fpvos_srec;

/* request: the file whose presence asks for a recording. dir: where the recordings go. mount: the card's mount point,
 * which has to be mounted (NULL: not looked at). max_bytes: a longer recording goes on in the next file.
 * NULL if there is no memory or thread for it. */
fpvos_srec *fpvos_srec_new(const char *request, const char *dir, const char *mount, uint64_t max_bytes);

/* One picture, Annex B, taken at time_us by any steady clock. Copied; does not wait for the card. */
void fpvos_srec_au(fpvos_srec *r, const uint8_t *annexb, size_t len, int keyframe, uint64_t time_us);

/* The flight controller's screen, when one arrives */
void fpvos_srec_osd(fpvos_srec *r, const ar8030_osd_screen *s);

/* What the recorded readings need beyond the HUD's */
typedef struct {
    int linked;
    int osd_fresh;     /* a screen came in the last few seconds */
    int mcs;           /* the video's, as the menu numbers it; -99: not known */
    int video_width;   /* 0: not known */
    int sats;          /* -1: the flight controller says nothing of its GPS */
} fpvos_srec_more;

/* The HUD's readings now, about once a second */
void fpvos_srec_readings(fpvos_srec *r, const fpvos_hud_data *d, const fpvos_srec_more *more);

/* A recording is asked for, and it cannot start (or go on in a new file) before a keyframe */
int fpvos_srec_wants_key(fpvos_srec *r);

/* Why a recording was refused or stopped, in the HUD's words, once: NULL if it was not */
const char *fpvos_srec_take_failure(fpvos_srec *r);

/* A recording is asked for and not refused */
int fpvos_srec_active(fpvos_srec *r);

/* Finishes the file and frees r. NULL is allowed. */
void fpvos_srec_free(fpvos_srec *r);

#endif
