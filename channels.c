/*
 * channels.c — the channel list: what the menu and the FPVOS row in Select Aircraft open.
 *
 * A channel starts a session on it (fpvos_view session), in place of the one that runs. `channels --last` starts the
 * last channel without the list, `channels --pair` pairs: a row of its own on the mod's page. An air unit is heard only on
 * its own channel: a session stays on the last one, and Find Air Unit in the HUD's menu tries the others. Goggles that do not transmit (TG_S2DSP_TX_LIVE 0)
 * cannot pair: there the pair row only says so.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fpvos_channels.h"
#include "fpvos_session.h"
#include "preload/fpvos_paths.h"
#include "tg_contract.h"
#include "tg_fpvos_contract.h"
#include "tg_status.h"
#include "tg_ui.h"
#include "tgc.h"

#define STOP_WAIT_S 60
#define NOTE_WAIT_S 5

enum { DO_NOTHING = 0, DO_WATCH, DO_PAIR, DO_MOVE, DO_MODE };

static char g_data[256], g_lock[320], g_leave[320], g_status[320];

static int runs(void) { return fpvos_lock_held(g_lock); }

/* What Home says too, in one line. A failure stays there until the next session. */
static const char *status_text(int on) {
    static char text[2 * TG_STATUS_TEXT + 8];
    static struct stat last;
    static tg_status s;
    if (tg_status_load(g_status, &last, &s) < 0 || !tg_status_writer_alive(&s)) return on ? "Starting" : "Off";
    if (s.tone != TG_TONE_RED) return s.detail;
    snprintf(text, sizeof text, "%s  ·  %s", s.value, s.detail);
    return text;
}

/* Pick something: DO_*, and the channel (DO_MODE: FPVOS_CH_AUTO or FPVOS_CH_HOP) in *ch. The status, the readings and "on air" are as in the Analog mod's list. */
static int list(tg_ui *ui, int *ch) {
    int sel = 1 + fpvos_ch_row(*ch);
    for (;;) {
        const int on = runs();
        if (on) *ch = fpvos_ch_load(g_data);    /* the session may have found the air unit on another */
        char label[FPVOS_NCH][32], now[16];
        char mlabel[FPVOS_NCH][40];
        int move[2 * FPVOS_NCH + 6];                /* by row: the channel to move the air unit to, 0: none */
        tg_ui_item it[2 * FPVOS_NCH + 6];
        const int chosen = fpvos_ch_chosen(g_data);
        int auto_row = -1;                          /* AUTO's row; AUTO HOP's is the next */
        int n = 0;
        memset(it, 0, sizeof it);
        memset(move, 0, sizeof move);
        it[n++] = (tg_ui_item){ .label = "Channel of the air unit", .kind = TG_ITEM_HEADER };
        for (int i = 0; i < FPVOS_NCH; i++) {
            snprintf(label[i], sizeof label[i], "CH %d   %d MHz", FPVOS_CH[i].number, FPVOS_CH[i].mhz);
            const int last = FPVOS_CH[i].index == *ch;
            it[n++] = (tg_ui_item){ .label = label[i], .kind = TG_ITEM_ACTION,
                                    .tag = !last ? NULL : on ? "on air" : "last" };
        }
        if (TG_S2DSP_TX_LIVE) {                 /* both tell the air unit */
            it[n++] = (tg_ui_item){ .label = "Or have it chosen", .kind = TG_ITEM_HEADER };
            auto_row = n;
            it[n++] = (tg_ui_item){ .label = "AUTO   a quiet channel", .kind = TG_ITEM_ACTION, .tag = chosen == FPVOS_CH_AUTO ? "on" : NULL };
            it[n++] = (tg_ui_item){ .label = "AUTO HOP   the air unit hops", .kind = TG_ITEM_ACTION, .tag = chosen == FPVOS_CH_HOP ? "on" : NULL };
        }
        if (on && TG_S2DSP_TX_LIVE) {           /* telling the air unit takes a link, and transmit */
            it[n++] = (tg_ui_item){ .label = "Move the air unit and follow it", .kind = TG_ITEM_HEADER };
            for (int i = 0; i < FPVOS_NCH; i++) {
                if (FPVOS_CH[i].index == *ch) continue;
                snprintf(mlabel[i], sizeof mlabel[i], "Move to CH %d   %d MHz", FPVOS_CH[i].number, FPVOS_CH[i].mhz);
                move[n] = FPVOS_CH[i].index;
                it[n++] = (tg_ui_item){ .label = mlabel[i], .kind = TG_ITEM_ACTION };
            }
        }
        if (sel >= n) sel = 1;

        snprintf(now, sizeof now, "CH %d", fpvos_ch_number(*ch));
        const uint32_t dot = on ? TG_UI_DOT_GREEN : TG_UI_DOT_GREY;
        const tg_ui_tab tab = { .label = "Channels", .icon = TG_ICON_PICTURE, .dot = on ? TG_UI_DOT_GREEN : 0 };
        const tg_ui_line live[2] = { { .label = "Mode", .value = on ? "fpvOS" : "O4", .dot = dot },
                                     { .label = "Channel", .value = now, .dot = dot } };
        const tg_ui_screen s = { .tabs = &tab, .ntabs = 1, .focus = 1,
                                 .head = { .title = "fpvOS channels", .status = status_text(on) },
                                 .live = live, .nlive = 2, .items = it, .n = n, .sel = sel, .hint = "BACK  close" };
        (void)tg_ui_load_palette(ui);
        tg_ui_pane(ui, &s);
        tg_ui_present(ui);
        const int k = tg_ui_key(ui, 1000);
        if (k == TG_UI_BACK || k == TG_UI_EXIT) return DO_NOTHING;
        if (k == TG_UI_UP) sel = tg_ui_move(it, n, sel, -1);
        if (k == TG_UI_DOWN) sel = tg_ui_move(it, n, sel, 1);
        if (k != TG_UI_OK) continue;
        if (sel >= 1 && sel <= FPVOS_NCH) {
            *ch = FPVOS_CH[sel - 1].index;
            return DO_WATCH;
        }
        if (auto_row >= 0 && (sel == auto_row || sel == auto_row + 1)) {
            *ch = sel == auto_row ? FPVOS_CH_AUTO : FPVOS_CH_HOP;
            return DO_MODE;
        }
        if (sel > 0 && sel < n && move[sel]) {
            *ch = move[sel];
            return DO_MOVE;
        }
    }
}

/* Pairing is answering the air unit: without transmit, only say so. The row is in mod.json, the same for all goggles. */
static void refuse_pairing(tg_ui *ui) {
    (void)tg_ui_load_palette(ui);
    tg_ui_message(ui, "Pairing is not available", "fpvOS does not transmit on these goggles yet");
    tg_ui_present(ui);
    for (int i = 0; i < NOTE_WAIT_S * 10; i++) {
        const int k = tg_ui_key(ui, 100);
        if (k == TG_UI_BACK || k == TG_UI_EXIT) return;
    }
}

/* End the running session: 0 once it has given the radio back. */
static int stop_session(tg_ui *ui) {
    if (!runs()) return 0;
    if (tgc_write_str(g_leave, "1\n") != 0) return -1;
    if (ui) {
        tg_ui_message(ui, "Stopping fpvOS", "The radio goes back to O4");
        tg_ui_present(ui);
    }
    for (int i = 0; i < STOP_WAIT_S * 10; i++) {
        if (!runs()) return 0;
        if (ui) { if (tg_ui_key(ui, 100) == TG_UI_EXIT) return -1; }
        else usleep(100000);
    }
    return -1;
}

int main(int argc, char **argv) {
    const char *data = getenv("TG_DATA_DIR"), *run = getenv("TG_RUN_DIR");
    snprintf(g_data, sizeof g_data, "%s", data && *data ? data : TG_PATH_DATA "/fpvos");
    if (!run || !*run) run = TG_PATH_RUN "/fpvos";
    snprintf(g_lock, sizeof g_lock, "%s/" TG_FPVOS_LOCK_FILE, run);
    snprintf(g_leave, sizeof g_leave, "%s/" TG_FPVOS_LEAVE_FILE, run);
    snprintf(g_status, sizeof g_status, "%s/" TG_HOME_STATUS, run);

    int ch = fpvos_ch_load(g_data), what = DO_WATCH;
    if (argc > 1 && !strcmp(argv[1], "--last")) {
        if (runs()) return 0;
    } else {
        const int pair = argc > 1 && !strcmp(argv[1], "--pair");
        tg_ui *ui = tg_ui_open_popup("fpvos_channels");
        if (!ui) return 1;
        tg_ui_key_sounds(ui);
        if (pair && !TG_S2DSP_TX_LIVE) refuse_pairing(ui), what = DO_NOTHING; /* the channel and a session stay as they are */
        else if (pair) what = DO_PAIR; /* the session pairs on the pairing channel, then moves the air unit to this one */
        else what = list(ui, &ch);
        if (what != DO_NOTHING && what != DO_MOVE && stop_session(ui) != 0) what = DO_NOTHING;
        tg_ui_close(ui);
        if (what == DO_NOTHING) return 0;
        char path[320], text[32];
        if (what == DO_MOVE) {                  /* the running session does it, and keeps the channel if it did */
            snprintf(path, sizeof path, "%s/" TG_FPVOS_MOVE_FILE, run);
            snprintf(text, sizeof text, "%d\n", ch);
            return tgc_write_str(path, text) != 0;
        }
        snprintf(path, sizeof path, "%s/" TG_FPVOS_CONF_FILE, g_data);
        if (what == DO_MODE) fpvos_ch_choose(g_data, ch); /* the last channel stays */
        else {                                  /* a channel that was picked is stayed on */
            snprintf(text, sizeof text, "channel=%d\n", ch);
            if (tgc_write_str(path, text) != 0) return 1;
        }
    }
    char mod[256], bin[300];
    snprintf(mod, sizeof mod, "%s/mods/fpvos", fpvos_current_dir());
    execl(fpvos_view_bin(bin, sizeof bin, mod), "fpvos_view", "session", what == DO_PAIR ? "--pair" : (char *)NULL, (char *)NULL);
    return 127;
}
