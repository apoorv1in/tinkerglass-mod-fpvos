/*
 * fpvos_join.c — fpvos_view join: link to an air unit, one reply per TDD cycle over Sparrow2 TX.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define _DEFAULT_SOURCE
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <time.h>
#include <unistd.h>

#include "fpvos_cp_mrc.h"
#include "fpvos_tx_sched.h"
#include "ar8030_burst.h"
#include "ar8030_tx.h"
#include "fpvos_ground.h"
#include "fpvos_beep.h"
#include "fpvos_hud.h"
#include "fpvos_latency.h"
#include "fpvos_link.h"
#include "fpvos_sps.h"
#include "fpvos_stats.h"
#include "fpvos_menu.h"
#include "fpvos_motion.h"
#include "fpvos_region.h"
#include "fpvos_picture.h"
#include "fpvos_air.h"
#include "fpvos_apply.h"
#include "fpvos_channels.h"
#include "fpvos_hop.h"
#include "fpvos_l1c_lite.h"
#include "fpvos_reply_loop.h"
#include "fpvos_rate.h"
#include "fpvos_reply.h"
#include "fpvos_osd_link.h"
#include "fpvos_fall.h"
#include "fpvos_peek.h"
#include "fpvos_rx.h"
#include "fpvos_join_defaults.h"
#include "fpvos_rx_gain.h"
#include "fpvos_session.h"
#include "fpvos_strips_gate.h"
#include "fpvos_streamrec.h"
#include "fpvos_view_internal.h"
#include "fpvos_wide.h"
#include "fpvos_width.h"
#include "fpvos_bind.h"
#include "open8030_dev.h"
#include "open8030_mac.h"
#include "s2_loader.h"
#include "tg_contract.h"
#include "tg_fpvos_contract.h"
#include "video_out.h"
#include "fpvos_cpu_account.h"
#include "fpvos_panel_clock.h"

/* ===================================================================================== *
 * join — continuous uplink: one reply per TDD cycle, fired
 * autonomously by the L1C scheduler (include/fpvos_tx_sched.h); the host only refills the
 * two TX slots over CMD_STREAM_DUPLEX while FIQ1 RX streams into fpvos_rx -> video_out.
 * ===================================================================================== */

#define JOIN_TICKS_PER_US   122.88
#define JOIN_CARRIER_HZ     (-493312.5) /* as the receiver recorded with our air unit */
#define JOIN_WRAP           ((int64_t)AR8030_BB28_PERIOD_TICKS)
#define JOIN_ORDERS         4u
#define JOIN_RXQ_SLOTS      256u /* while locking: holds a whole lock block */
#define JOIN_RXQ_LIVE       64u  /* while replying: bounds the decoder's lag, rides out short load peaks */
#define JOIN_RXQ_RESUME     8u   /* ... after an overflow, refill from here: long unbroken runs, whole bursts */
#define JOIN_AUQ            6u   /* pictures waiting for the hardware decoder (0.1 s) */
#define JOIN_AUQ_ENTRIES    (JOIN_AUQ * FPVOS_STRIPS_MAX) /* each strip of a picture is one */
#define JOIN_STRIPS_EVERY_US 2000000u /* the air unit is told its number of strips at most this often */
#define JOIN_STRIPS_TRIAL_US 10000000u /* a decoder that takes the goggles down does so sooner */
#define JOIN_RX_WORKERS     3    /* one core is not enough: MCS 6 takes about 2.2 ms per 1 ms slot */
#define JOIN_RX_NICE        (-15) /* before the stock services, after the USB thread (-10) */
#define JOIN_KEY_EVERY_US   500000u  /* ... at most this often. A keyframe takes only ~2 KB */
#define JOIN_NO_VIDEO_US    2000000u /* linked, and no new picture for so long: the status says so */
#define JOIN_KEY_WAIT_US    1500000u /* pictures held back for one at most this long */
#define JOIN_VIDEO_EVERY_US 1000000u /* linked for so long without video: tell the air unit again to send it */
#define JOIN_KEY_MIN_BYTES  1000u    /* video in that time that says the rate is one we can decode */
#define JOIN_LOST_US        5000000u /* live TX, or a session, stops after this long without an on-rhythm burst */
#define JOIN_LOCK_FRAMES    200u
#define JOIN_SEEK_FRAMES    100u    /* the modem needs some 20 */
#define JOIN_SEEK_TRIES     10
#define JOIN_SEEK_AGAIN     3
#define JOIN_LOCK_TRIES     25      /* 5 s */
#define JOIN_LOCK_TRIES_SESSION 150 /* 30 s, then the radio is loaded anew: some starts hear nothing */
#define JOIN_THEN_S         5       /* linked this long after pairing before the air unit is moved */
#define JOIN_SEARCH_TRIES   4       /* Find Air Unit: about a second on each channel of the list */
#define JOIN_LEVEL_US       5000000u /* the status is on flash: new signal bars at most this often */
#define JOIN_HUD_FRAME_US    100000u /* the HUD is drawn at most this often */
#define JOIN_HUD_SLOW_US     200000u /* and, where drawing is slow, no further apart than this to keep to 40% of a core */
#define JOIN_APPLY_MAX_US   15000000u /* for a new resolution the air unit's camera starts anew, and may be asked thrice */
#define JOIN_NO_PICTURE_US  1500000u /* without video for this long the idle screen is back */
#define JOIN_FADE_US         450000u /* from the idle screen into the first picture */
#define JOIN_HUD_VALUES_US   250000u /* and its numbers are taken this often */
#define JOIN_BAR_US          4000000u /* DJI's UI stays in view this long after down, if it does not say it is in use */
#define JOIN_EPOCH_FRAMES   S2_DUPLEX_MAX_FRAMES
#define JOIN_ANCHOR_LEAD_US 30000.0
#define JOIN_SAY_US         10000u  /* an order that is not taken by then is sent again */
#define JOIN_PRESS          "Press the air unit's pairing button"
#define JOIN_LOGIN_US       2000000u /* a login that takes longer: all orders anew */
#define JOIN_HB_US          40000u

/* What the modem is told next: stop, the bursts, what a number's bits do, the message, go; then only news */
enum { SAY_STOP, SAY_BURST, SAY_BIT, SAY_ALWAYS, SAY_GO, SAY_NEWS, SAY_ALWAYS_GOES_ON };

typedef struct {
    /* RX decode */
    fpvos_rx        *rx;
    fpvos_rx        *rx_bind;       /* lock phase only: 2.5 MHz bind-mode probe on the same slots */
    fpvos_video_out *vout;
    fpvos_osd_link   osd;
    /* Pictures go to the hardware decoder from their own thread: it blocks for as long as the decoder is
     * busy, about 50 ms for each damaged picture. A dropped picture damages those after it, so one drop can
     * go on for many seconds: when the queue is full it is emptied, and pictures go on with a new keyframe. */
    struct { uint8_t *data; size_t len, cap; uint64_t pts; uint8_t strip, overlap; } auq[JOIN_AUQ_ENTRIES]; /* strip: 1.., 0: whole */
    uint32_t         auq_head, auq_tail, au_drops, au_errs;
    int              au_done;
    int              au_anew;       /* au_mu: a new link: its first picture starts that wait */
    uint64_t         au_wait_key;   /* waiting for that keyframe since (0: not waiting) */
    fpvos_latency    lat;           /* under au_mu */
    uint32_t         auq_most;      /* under au_mu: pictures waiting for the decoder at most, since the last status line */
    uint32_t         rxq_most;      /* under q_mu: the same of slots (1 ms each) waiting for the receiver */
    int              fc_armed;     /* 1 armed, 0 not, -1 the flight controller does not say */
    int free_panel;                 /* --free-panel: with --video, do not lock the panel to the camera */
    ar8030_picture_mode video_set;  /* a session: the resolution setting it started with */
    int picture;     /* the Picture Size the video was opened with, percent */
    int source_said; /* DVR Source as last told to the recorder, plus 1; 0: not told */
    int then_ch, then_wait;         /* pairing: the channel to move to once linked (-1: none), and seconds linked */
    int move_ch, move_wait;         /* a move of the air unit that was asked for: to which channel (0: none), and seconds it has waited */
    int ch_mode, saved_ch;          /* FPVOS_CH_*; the channel last kept */
    int              hop_search;    /* the modem was started to look for a lost air unit on the other channels */
    fpvos_place      place;         /* getting the air unit to what is chosen */
    fpvos_ch_levels  levels;        /* AUTO: how loud the channels were */
    uint8_t          on_air;        /* the channel the modem says it is on, 0: it has not hopped */
    uint32_t         hops;          /* changes, as the modem counts them */
    const char *data_dir;           /* --assets=: the last channel is kept there */
    ar8030_picture_mode mode;       /* --video: the one to ask for; width 0: take what comes, as 1920x1080 */
    ar8030_picture_mode mode_seen;  /* under au_mu: of the last picture */
    int              gain_req;   /* under a_mu: send gain_down */
    fpvos_rx_order   orders[JOIN_ORDERS], order_out; /* under a_mu: what the DSP is to be told */
    unsigned         order_head, order_tail;
    int              use_bins;
    uint32_t         gain_ant, gain_down, gain_bench, gain_tlm[4], gain_changes, comb_tlm, comb_tlm2, comb_excl;
    int              comb_ants;  /* 1 (--no-both), 2, or 4 (--quad) */
    pthread_mutex_t  au_mu;
    pthread_cond_t   au_cv;
    pthread_mutex_t  rx_mu;         /* guards rx (push_slot vs rhythm/stat reads) */
    uint8_t         *rxq;
    uint32_t         rxq_head, rxq_tail, rxq_ovf;
    pthread_mutex_t  q_mu;
    pthread_cond_t   q_cv;
    int              rx_done;
    uint64_t         last_video_us; /* __atomic */
    uint32_t         video_aus, beacons, mac_pkts;
    volatile uint32_t ap_peer;       /* first allowed peer id in the last idle beacon (0 = none seen) */

    /* what to say and how; the modem makes the replies */
    fpvos_link       link;               /* s_mu */
    int              refused;            /* said that the air unit serves another ground */
    int              pairing;            /* --bind */
    int              no_buzzer;          /* the preload did not find DJI's */
    int              free_mb;            /* room on the recordings' card, -1: not known */
    int              searching;          /* Find Air Unit was chosen and has not ended */
    char             pair_path[512];
    double           carrier_hz;         /* the uplink's centre from the radio's */
    float            tx_rms;
    uint32_t         key_runs;           /* keyframe requests made */
    fpvos_key        key;                /* a picture was damaged or lost, and no keyframe has come since; s_mu */
    fpvos_rate       rate;               /* automatic, or --mcs=; stepped by the control thread, max and on never change */
    pthread_mutex_t  s_mu;

    /* duplex refill state (USB thread only, except anchor_req) */
    s2_sched_tlm     tlm;
    int              tlm_valid;
    int              seek;            /* the modem finds the bursts */
    uint32_t         track;           /* S2_FIQ_TRACK_*: bursts the bridge has followed, and whether it times the replies */
    uint32_t         next_seq;
    uint32_t         slot_addr[2];
    int              slot_for;      /* the air unit whose burst is in the slots, -1: none */
    int              air_id;        /* 1 + the air unit's fpvos_reply_identity(), 0: not known. __atomic */
    int              burst_for;     /* the one whose symbol 0 is in the image for wide links, as above; atomic */
    uint32_t         burst_row[AR8030_BURST_TONES];
    uint8_t         *burst;         /* FPVOS_SLOT_MSG_AT bytes: the samples and the carrier's turns */
    /* orders to the modem's reply loop, one at a time; what comes next: SAY_* */
    uint32_t         say_step, say_at, say_no, say_done, say_again, say_kind, say_count;
    uint32_t         say_msg[FPVOS_LOOP_WORDS + 1u], say_one[FPVOS_LOOP_WORDS]; /* one: what an odd number turns over */
    uint64_t         say_us, say_t0;
    int              say_login;     /* what the modem goes on saying */
    /* The modem chooses the rate (fpvos_reply_loop.h). `rate` has who decides, and what the modem last said of it */
    uint32_t         say_rates;     /* so many of its patterns for a rate have been sent */
    uint32_t         say_pwrs;      /* and for the air unit's power */
    int              policy_want, say_policy; /* FPVOS_POLICY() without `linked`, s_mu; the whole one it has, -1: none */
    uint32_t         rate_report;   /* FPVOS_RATE_REPORT, atomic */
    int              max_mcs, profile; /* the HUD menu's "Max MCS" (0: no limit) and "Link Profile" */
    /* ... and the width. `widths` has how wide it may get */
    uint32_t         say_asks;      /* so many of the packets that ask for a width have been sent */
    int              widths_want, say_widths; /* FPVOS_WIDTHS(), s_mu; the one it has, -1: none */
    /* ... and how strong the air unit sends */
    int              air_most, say_most;   /* the highest level it may be asked for, dBm, s_mu; the one the modem has, -1: none */
    int              air_fixed, say_fixed; /* --air-power=DBM (bench): that level and no other; 0: as it suits; the one the modem has */
    uint32_t         air_said, say_said;   /* a report's count << 8 | the level in it, 1/4 dBm, s_mu; the one the modem has */
    uint32_t         pwr_report, pwr_was;  /* FPVOS_PWR_REPORT, atomic; at the last look */
    uint64_t         pwr_halves, pwr_passes; /* the receiver's counters then */
    uint32_t         width_report, width_was; /* FPVOS_WIDTH_REPORT, atomic; at the last look */
    uint32_t         keys_report, keys_was; /* FPVOS_KEYS_REPORT, atomic; at the last look */
    uint32_t         correct[2];    /* S2_FIQ_CORRECT_OFF, for the log */
    uint32_t         hurt[2];       /* S2_FIQ_HURT_OFF */
    int              say_key;       /* the modem's count of keyframes for which it has a packet to ask with, -1: none; s_mu */
    uint64_t         width_since, width_halves, width_passes; /* when it last wanted another one, and the receiver's counters then */
    int              width_narrow;  /* it is at 5 MHz and wants no other: the image can be written to; atomic */
    uint32_t         shifts;        /* so many widths' reply times it has: FPVOS_BURST_ORDER_SHIFT; atomic */
    fpvos_rate       probe_rate;    /* bench: the rate that comes while the probe asks by itself */
    uint64_t         probe_top;     /* ... since when the highest rate we can read is wanted and comes */
    uint8_t          falls;         /* times it did, as it reports them; __atomic */
    uint8_t          packet;        /* the next reply's number, as the modem reports it */
    uint64_t         last_pkt_us;
    pthread_mutex_t  a_mu;
    int              anchor_req;
    uint32_t         anchor_tx, anchor_frac;

    double           ul_us;         /* DL burst onset -> on-air reply burst start */
    int64_t          rxq_ns[JOIN_RXQ_SLOTS]; /* arrival time of each queued slot */
    int              rxq_live, rxq_skip;
    double           ul_meas_us;    /* ... as scheduled at the last rhythm check (0: not checked yet) */
    int              live_tx;       /* RF on: stop when the air unit is no longer decoded */
    const char      *dump_path;     /* FPVOS_JOIN_DUMP: raw FIQ slots of undecodable bursts */
    FILE            *dump_f;
    uint32_t         dump_left, dump_cnt;
    const char      *ring_path;     /* FPVOS_JOIN_RING: keep the last ring_n raw FIQ slots in RAM */
    uint8_t         *iqring;
    uint32_t         ring_n, ring_head, ring_on;
    int              ring_bad;      /* FPVOS_JOIN_RING_BAD=N: record only once N % of a second's blocks fail */
    int              ring_waits, ring_runs; /* for that; since they did (the first ring_n slots are kept) */
    int              probe_mcs;     /* FPVOS_JOIN_PROBE=MCS (bench): ask for a rate we cannot read, record samples, go back */
    int              probe;         /* PROBE_* */
    int              wide_req;      /* under a_mu: 2 = tell the bridge to take 22.4 MS/s, 3 = 44.8, 1 = back */
    int              width;         /* the DSP's other program is there: for links of up to so many MHz; 0: 5 MHz as ever */
    fpvos_width      widths;        /* --width=auto:MHZ, or --width=5, 10, 20 or 40 for that one and no other */
    fpvos_air        air;           /* its power, as the settings want it, and what the goggles say of it */
    uint32_t         aus_seen;      /* pictures at the last change, and when that was */
    uint64_t         aus_us;
    int              width_seek;    /* the modem finds the air unit by itself: 1 from the start, 2 since we asked */
    uint32_t         burst_head[16]; /* of the last slot from a wide link, and when it came; __atomic */
    uint32_t         burst_bend;     /* FPVOS_BURST_BEND of it */
    uint64_t         burst_us;
    struct {                    /* a session's samples (fpvos_peek.h) on their way to a file; head, tail, full: __atomic */
        uint8_t *slots;
        uint32_t head, tail, full, n[2]; /* the air unit is at full power; how many are written: low, full */
        uint32_t jumps;                  /* bursts that got louder within */
        FILE    *f, *jf;
    } peek;
    struct {                    /* bursts of a wide link that stay away: USB thread; `over`, `told`: __atomic */
        uint32_t n, at, mhz, finds, low, high, gain[2], over, told;
        int32_t  step;          /* the carrier before it */
        uint64_t since, us;
        uint32_t after[16], gain_after[2];
    } gap;
    fpvos_falls      falls_kept;    /* half bursts around some that failed (fpvos_fall.h): USB thread, the main one while `falls_due` is set */
    int              falls_due;     /* __atomic */
    double           probe_late;    /* by how much the replies are moved for that, us */
    int              probe_width;   /* FPVOS_JOIN_PROBE_WIDTH=10, 20 or 40 (bench): the same at so many MHz; 0: 5 MHz as ever */
    uint64_t         probe_t0, probe_back, probe_ask, probe_all, probe_bad; /* start, last request; blocks at the highest rate so far, failed */
    uint64_t         heard_n;       /* on-rhythm burst count at the last change, and when that was */
    uint64_t         heard_us;
    int              free_run;      /* DRYRUN only: no air unit, synthetic nominal-cycle anchor */
    uint32_t         secs;          /* --seconds: stop the run (via g_stop) after this long */
    /* pictures in strips */
    int              strips;        /* chosen for this session, 1: whole pictures */
    int              strips_use;    /* __atomic: how many are taken, 1: none */
    int              strips_blocked;/* the last try took the program with it: not this time */
    int              strips_marked; /* the file that says a try is on */
    uint64_t         strips_marked_us; /* since when */
    fpvos_strips_gate gate;         /* the decode thread's; kind also read __atomic */
    int              gate_anew;     /* __atomic: the strips stopped coming: start anew */
    uint32_t         lead_sent;     /* the camera lock request sent last (fpvos_video_lead) */
    int              lead_holding;  /* the air unit was asked to hold its camera */
    int              strips_seen;   /* __atomic: how the air unit's pictures come now, 0: none yet */
    uint64_t         strips_asked_us, strip_pts;
    uint16_t         strip_picture;
    int              session;       /* --session: run by fpvos_session.c, which wants to know why it ended */
    int              end;           /* FPVOS_END_* */
    volatile int     halt;          /* ends the streams: g_stop, or the link alone starts anew */
    int              relink;        /* RELINK_*: why it does */
    fpvos_bind       bind;          /* under menu_mu: Bind in the HUD's menu */
    fpvos_srec      *srec;          /* a session's camera stream recorder */
    int              camera_start;  /* the DVR source was the camera stream when this run started */
    int              armed_last;    /* armed, when last linked; menu_mu */
    uint64_t         armed_us;      /* when it was last armed and linked; menu_mu */
    int              decoder_dead;  /* __atomic: the decoder did not start */
    int              again;         /* __atomic, set under au_mu: the video starts anew (join_video_again): nothing is fed. 2: the decode thread's turn */
    int              again_end;     /* FPVOS_END_*: how the program ends if that cannot be done within it */
    uint64_t         again_us;      /* __atomic: when it was last asked for */
    uint32_t         again_from;    /* __atomic: pictures decoded until then: more, and the new video is there */
    fpvos_apply_faults video_faults;
    int              au_run;        /* the decode thread is there */
    int              mode_anew;     /* the control thread's: c->mode is another: ask for it from the beginning */
    int              no_mode;       /* the air unit does not have video_set: its own is taken */
    int              au_idle;       /* under au_mu: the decode thread feeds nothing more */
    int              size_changed;  /* __atomic: the pictures are of another size than the decoders */
    int              sized_for;     /* the number of strips these are for */
    int              au_w, au_h;    /* the size the whole-picture decoder was set up for; the receive thread's */
    int              strip_w[FPVOS_STRIPS_MAX], strip_h[FPVOS_STRIPS_MAX]; /* and each strip's */
    uint64_t         srec_asked_us; /* when it last asked for a keyframe */
    uint64_t         srec_osd_us;   /* atomic: when the air unit's last OSD screen came */
    uint8_t          channel;
    pthread_mutex_t  menu_mu;       /* the HUD's menu */
    fpvos_menu       menu;
    fpvos_menu_act   menu_act;      /* taken from it, not yet done */
    int              menu_have, menu_linked;
    ar8030_air_report menu_air;     /* under menu_mu: as of the last second */
    fpvos_stats_frame stats_link;   /* under menu_mu: the link's figures, for the Stats screen's pictures */
    uint32_t          damaged;      /* __atomic: pictures damaged or missing */
    fpvos_hud_data   hud_data;      /* under menu_mu: what the HUD shows, as of the last second */
    ar8030_osd_screen osd_screen;   /* under menu_mu: the flight controller's OSD, for the HUD */
    uint32_t          osd_seq;      /* screens received */
    fpvos_hud       *hud;
    int              hud_done;      /* __atomic */
    int              hud_on;        /* __atomic; our HUD is up: DJI's screen stays hidden */
    pthread_mutex_t  motion_mu;
    fpvos_motion_in  motion_in;     /* under motion_mu: what the Dynamic HUD moves by */
    int              motion_on;     /* __atomic: Dynamic HUD is set */
    int              motion_cam;    /* __atomic: the air unit has a camera IMU to read; 2: its camera is turned 180 */
    int              level;         /* signal bars in the status, and since when */
    uint64_t         level_us;
} join_ctx;

static uint64_t join_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)(ts.tv_nsec / 1000);
}

/* ---- the link starts anew by itself: the video, the HUD, the menu and the recorder stay as they are ---- */

enum { RELINK_NONE, RELINK_BIND, RELINK_BACK, RELINK_LOST, RELINK_UNHEARD, RELINK_WIDTH, RELINK_MODE };

static void join_relink(join_ctx *c, int why) {
    if (!c->relink) c->relink = why; /* the first reason counts: Bind is not lost to a link that ends in the same moment */
    c->halt = 1;
}

/* The pairing window: it closes by itself */
static void join_bind_tick(join_ctx *c) {
    pthread_mutex_lock(&c->menu_mu);
    const int over = fpvos_bind_step(&c->bind, join_now_us());
    pthread_mutex_unlock(&c->menu_mu);
    if (!over) return;
    printf("join: bind: no air unit found\n");
    join_relink(c, RELINK_BACK);
}

/* ---- optional stream profiling (FPVOS_JOIN_PROF=1) ---- */
static int      g_jp_on;
static uint64_t g_jp_last_frame;
static uint32_t g_jp_last_seq, g_jp_frames, g_jp_skipped;
static uint32_t g_jp_gap_hist[8]; /* host gaps between FIQ callbacks: <1.5,<3,<5,<10,<20,<50,<100,>=100 ms */

static void jp_frame(const uint8_t *slot) {
    if (!g_jp_on) return;
    uint32_t seq;
    memcpy(&seq, slot, 4);
    if (g_jp_frames && (int32_t)(seq - g_jp_last_seq) > 1) g_jp_skipped += seq - g_jp_last_seq - 1u;
    g_jp_last_seq = seq;
    g_jp_frames++;
}

static void jp_gap(void) {
    if (!g_jp_on) return;
    uint64_t now = join_now_us();
    if (g_jp_last_frame) {
        uint64_t g = now - g_jp_last_frame;
        int b = g < 1500 ? 0 : g < 3000 ? 1 : g < 5000 ? 2 : g < 10000 ? 3 : g < 20000 ? 4 : g < 50000 ? 5 : g < 100000 ? 6 : 7;
        g_jp_gap_hist[b]++;
    }
    g_jp_last_frame = now;
}

static void jp_report(void) {
    if (!g_jp_on) return;
    printf("prof frames=%u skipped(L1C seq gaps)=%u\n", g_jp_frames, g_jp_skipped);
    printf("prof fiq cb gaps <1.5/<3/<5/<10/<20/<50/<100/>=100ms: %u %u %u %u %u %u %u %u\n",
           g_jp_gap_hist[0], g_jp_gap_hist[1], g_jp_gap_hist[2], g_jp_gap_hist[3], g_jp_gap_hist[4], g_jp_gap_hist[5],
           g_jp_gap_hist[6], g_jp_gap_hist[7]);
}

/* A keyframe if one is due, at once: every picture until it comes is spoilt */
static void join_key(join_ctx *c, uint64_t now) {
    pthread_mutex_lock(&c->s_mu);
    const int ask = !c->link.login && c->link.have_air && fpvos_key_due(&c->key, now);
    if (ask) {
        c->key_runs++;
        fpvos_link_ask_keyframe(&c->link);
    }
    pthread_mutex_unlock(&c->s_mu);
}

/* The receiver has a damaged picture, or one is missing. After join_on_au() for that picture. */
static void join_on_damage(void *ctx) {
    join_ctx *c = (join_ctx *)ctx;
    const uint64_t now = join_now_us();
    __atomic_add_fetch(&c->damaged, 1u, __ATOMIC_RELAXED);
    pthread_mutex_lock(&c->s_mu);
    fpvos_key_broken(&c->key, now);
    pthread_mutex_unlock(&c->s_mu);
    join_key(c, now);
}

/* Where there is no HUD, DJI's UI draws it. Turned off in the HUD's menu, it gets an empty screen instead. */
static void join_on_osd(const ar8030_osd_screen *s, void *ctx) {
    static const ar8030_osd_screen empty;
    join_ctx *c = (join_ctx *)ctx;
    if (!c->osd_seq) printf("join: osd: the first screen from the air unit\n");
    if (c->srec) __atomic_store_n(&c->srec_osd_us, join_now_us(), __ATOMIC_RELAXED);
    if (__atomic_load_n(&c->hud_on, __ATOMIC_ACQUIRE)) { /* our HUD draws it */
        pthread_mutex_lock(&c->menu_mu);
        c->osd_screen = *s;
        c->osd_seq++;
        pthread_mutex_unlock(&c->menu_mu);
        return;
    }
    c->osd_seq = 1;
    fpvos_osd_link_screen(&c->osd, __atomic_load_n(&c->menu.want[FPVOS_SET_OSD], __ATOMIC_RELAXED) ? s : &empty);
}

/* The camera stream recorder keeps the flight controller's messages themselves, its screen among them */
static void join_on_msp(uint16_t cmd, const uint8_t *payload, size_t len, void *ctx) {
    join_ctx *c = (join_ctx *)ctx;
    fpvos_srec_msp(c->srec, cmd, payload, len);
    if (cmd == 2u || cmd == 102u) { /* MSP_FC_VARIANT, MSP_RAW_IMU */
        pthread_mutex_lock(&c->motion_mu);
        if (cmd == 2u) fpvos_motion_variant(&c->motion_in, payload, len);
        else fpvos_motion_raw_imu(&c->motion_in, payload, len, join_now_us());
        pthread_mutex_unlock(&c->motion_mu);
    }
}

/* The camera IMU's message in a picture, if the air unit sends one and the Dynamic HUD is set */
static void join_motion_picture(join_ctx *c, const uint8_t *annexb, size_t len, uint64_t now) {
    const int cam = __atomic_load_n(&c->motion_cam, __ATOMIC_RELAXED);
    if (!cam || !__atomic_load_n(&c->motion_on, __ATOMIC_RELAXED)) return;
    fpvos_motion_in got;
    memset(&got, 0, sizeof got);
    fpvos_motion_picture(&got, annexb, len, cam == 2, now);
    if (!got.cam_n) return;
    pthread_mutex_lock(&c->motion_mu);
    c->motion_in.cam[0] = got.cam[0], c->motion_in.cam[1] = got.cam[1], c->motion_in.cam_us = now;
    c->motion_in.cam_n++;
    pthread_mutex_unlock(&c->motion_mu);
}

/* The picture to the camera stream recorder, timed by the air unit's clock where it says, and a keyframe asked for
 * while it waits for one to begin with */
static void join_record(join_ctx *c, const uint8_t *annexb, size_t len, int is_keyframe, uint64_t now) {
    const ar8030_air_times *t = fpvos_rx_air_times(c->rx);
    fpvos_srec_au(c->srec, annexb, len, is_keyframe, t ? t->capture_us : now);
    if (!fpvos_srec_wants_key(c->srec) || now - c->srec_asked_us < JOIN_KEY_EVERY_US) return;
    pthread_mutex_lock(&c->s_mu);
    if (!c->link.login && c->link.have_air) {
        c->srec_asked_us = now;
        fpvos_link_ask_keyframe(&c->link);
    }
    pthread_mutex_unlock(&c->s_mu);
}

/* au_mu held. 1: queued, 0: not. -1: the queue was full: all but the one being decoded are gone, until a keyframe. */
static int join_queue(join_ctx *c, const uint8_t *data, size_t len, uint64_t pts, uint64_t now, int keyframe, unsigned strip,
                      unsigned overlap, uint32_t most) {
    int full = 0;
    if (c->auq_head - c->auq_tail >= most) {
        c->au_drops += c->auq_head - c->auq_tail - 1u;
        c->auq_head = c->auq_tail + 1u; /* the decoder has that one */
        c->au_wait_key = now;
        full = 1;
    }
    if (c->au_anew) c->au_anew = 0, c->au_wait_key = now;
    if (keyframe || now - c->au_wait_key > JOIN_KEY_WAIT_US) c->au_wait_key = 0u;
    if (c->au_wait_key || c->auq_head - c->auq_tail >= most) {
        c->au_drops++;
        return full ? -1 : 0;
    }
    const uint32_t i = c->auq_head % JOIN_AUQ_ENTRIES;
    if (len > c->auq[i].cap) {
        uint8_t *p = realloc(c->auq[i].data, len);
        if (p) {
            c->auq[i].data = p;
            c->auq[i].cap = len;
        }
    }
    if (len > c->auq[i].cap) return 0;
    memcpy(c->auq[i].data, data, len);
    c->auq[i].len = len;
    c->auq[i].pts = pts;
    c->auq[i].strip = (uint8_t)strip;
    c->auq[i].overlap = (uint8_t)overlap;
    c->auq_head++;
    if (c->auq_head - c->auq_tail > c->auq_most) c->auq_most = c->auq_head - c->auq_tail;
    pthread_cond_signal(&c->au_cv);
    return 1;
}

/* "A try with strips is on": with the settings, and on the flash before a decoder opens, so it outlasts a panic */
static int join_strips_file(const join_ctx *c, char *path, size_t cap) {
    const int n = snprintf(path, cap, "%s/%s", c->data_dir, TG_FPVOS_STRIPS_TRY_FILE);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* The mark names the number of strips on trial and how often that did not end (fpvos_strips_gate.h). */
static int join_strips_tried(const char *path, int strips) {
    FILE *f = fopen(path, "re");
    if (!f) return 0;
    char text[32];
    const size_t n = fread(text, 1u, sizeof text - 1u, f);
    text[n] = 0;
    (void)fclose(f);
    return fpvos_strips_tries(text, strips);
}

/* A mark holds until another number is chosen, 1 among them. */
static int join_strips_blocked(const char *path, int strips) {
    const int tries = join_strips_tried(path, strips);
    if (strips > 1 && tries) return tries >= FPVOS_STRIPS_TRIES;
    (void)unlink(path);
    return 0;
}

static void join_strips_mark(join_ctx *c, int failed) {
    char path[320];
    c->strips_marked_us = join_now_us();
    c->strips_marked = failed ? 2 : 1; /* 2: it stays */
    if (join_strips_file(c, path, sizeof path) != 0) return;
    const int tries = failed ? FPVOS_STRIPS_TRIES : join_strips_tried(path, c->strips) + 1;
    FILE *f = fopen(path, "we");
    if (!f) return;
    (void)fprintf(f, "%d %d\n", c->strips, tries);
    (void)fflush(f);
    (void)fsync(fileno(f));
    (void)fclose(f);
    const int dir = open(c->data_dir, O_RDONLY | O_CLOEXEC); /* the new name too */
    if (dir >= 0) {
        (void)fsync(dir);
        (void)close(dir);
    }
}

/* A mark was left behind: the log of the run before is kept, which later runs do not write over */
static void join_strips_keep_log(void) {
    char path[320], from[340], to[340];
    if (fpvos_run_file(path, sizeof path, TG_FPVOS_LOG_FILE) != 0) return;
    (void)snprintf(from, sizeof from, "%s.prev", path);
    (void)snprintf(to, sizeof to, "%s.strips", path);
    FILE *in = fopen(from, "re");
    if (!in) return;
    FILE *out = fopen(to, "we");
    if (out) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1u, sizeof buf, in)) > 0u && fwrite(buf, 1u, n, out) == n) { }
        (void)fclose(out);
        printf("join: strips: a try did not end: the log of the run before is kept as %s.strips\n", TG_FPVOS_LOG_FILE);
    }
    (void)fclose(in);
}

static void join_want_key(join_ctx *c, uint64_t now) {
    pthread_mutex_lock(&c->s_mu);
    fpvos_key_broken(&c->key, now);
    pthread_mutex_unlock(&c->s_mu);
    join_key(c, now);
}

/* DVR Source is the camera stream, whose recorder takes one access unit a picture: whole pictures then. The recorder
 * itself is there in every session. menu_mu held. */
static int join_camera_rec(const join_ctx *c) {
    const int32_t chosen = c->menu.want[FPVOS_SET_SOURCE];
    return c->srec && (chosen != FPVOS_MENU_UNSET ? chosen : c->menu.source_default) == 0;
}

/* A keyframe says its size. A decoder keeps the one it was set up for, so another takes a new start. 1: do not feed. */
static int join_size_changed(join_ctx *c, const uint8_t *annexb, size_t len, int key, int *w, int *h) {
    int now_w = 0, now_h = 0;
    if (key && fpvos_hevc_size(annexb, len, &now_w, &now_h)) {
        if (!*w) *w = now_w, *h = now_h;
        else if (now_w != *w || now_h != *h) __atomic_store_n(&c->size_changed, 1, __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&c->size_changed, __ATOMIC_RELAXED);
}

/* ---- RX: USB thread enqueues FIQ1 slots, decode thread feeds fpvos_rx ---- */
static void join_on_au(const uint8_t *annexb, size_t len, int is_keyframe, void *ctx) {
    join_ctx *c = (join_ctx *)ctx;
    uint64_t now = join_now_us();
    __atomic_fetch_add(&c->video_aus, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&c->last_video_us, now, __ATOMIC_RELAXED);
    __atomic_store_n(&c->strips_seen, 1, __ATOMIC_RELAXED);
    if (is_keyframe) {
        pthread_mutex_lock(&c->s_mu);
        const uint32_t asks = c->key.asks;
        const uint64_t us = fpvos_key_whole(&c->key, now);
        pthread_mutex_unlock(&c->s_mu);
        if (us) printf("join: pictures whole again %u ms after a loss, asked %u times\n", (unsigned)(us / 1000u), asks);
    }
    if (c->srec) join_record(c, annexb, len, is_keyframe, now);
    if (!c->vout) return;
    join_motion_picture(c, annexb, len, now);
    if (__atomic_load_n(&c->again, __ATOMIC_ACQUIRE)) return;
    /* strips are chosen: the whole-picture decoder waits for them (fpvos_strips_gate.h). The camera stream recorder
     * needs whole pictures, so with it there are none. */
    int wanted = c->session && c->strips > 1 && !c->strips_blocked;
    if (wanted && c->gate.kind == FPVOS_GATE_NONE) {
        pthread_mutex_lock(&c->menu_mu);
        if (c->camera_start || (c->menu_air.have_info && c->menu_air.strips < 2)) wanted = 0;
        pthread_mutex_unlock(&c->menu_mu);
    }
    const int before = c->gate.kind;
    const int gate = fpvos_gate_whole(&c->gate, wanted, now);
    if (gate == FPVOS_GATE_ANEW) __atomic_store_n(&c->gate_anew, 1, __ATOMIC_RELAXED);
    if (gate != FPVOS_GATE_FEED) return;
    if (before == FPVOS_GATE_NONE) {
        if (wanted) printf("join: strips: none came: whole pictures until the video starts anew\n");
        if (!is_keyframe) join_want_key(c, now);
    }
    const ar8030_picture_mode mode = fpvos_rx_picture_mode(c->rx);
    pthread_mutex_lock(&c->au_mu);
    if (mode.width) c->mode_seen = mode;
    if (c->mode.width && (mode.width != c->mode.width || mode.height != c->mode.height)) { /* the decoder is set up for the other */
        pthread_mutex_unlock(&c->au_mu);
        return;
    }
    if (join_size_changed(c, annexb, len, is_keyframe, &c->au_w, &c->au_h)) {
        pthread_mutex_unlock(&c->au_mu);
        return;
    }
    if (join_queue(c, annexb, len, now, now, is_keyframe, 0u, 0u, JOIN_AUQ) == 1) {
        const ar8030_air_times *t = fpvos_rx_air_times(c->rx);
        if (t) {
            fpvos_lat_arrived(&c->lat, now, t->capture_us, t->sent_us, now);
            fpvos_lat_note(&c->lat, t->capture_us, is_keyframe);
            fpvos_video_captured(c->vout, now, t->capture_us);
        }
    }
    pthread_mutex_unlock(&c->au_mu);
}

/* A strip of a picture, to the decoder that has its own. Taken only while the air unit sends as many as are set up for:
 * else join_strips_tick() is about to tell it. */
static void join_on_strip(const ar8030_strip *s, const uint8_t *annexb, size_t len, void *ctx) {
    join_ctx *c = (join_ctx *)ctx;
    const uint64_t now = join_now_us();
    const int use = __atomic_load_n(&c->strips_use, __ATOMIC_RELAXED);
    int was = __atomic_load_n(&c->strips_seen, __ATOMIC_RELAXED);
    if (s->last) __atomic_store_n(&c->strips_seen, s->index + 1, __ATOMIC_RELAXED);
    if (!c->vout || use < 2 || s->index >= use || __atomic_load_n(&c->again, __ATOMIC_ACQUIRE)) return;
    if (was != use) {
        if (s->last && s->index + 1 == use) join_want_key(c, now); /* the next pictures start the decoders */
        return;
    }
    if (fpvos_gate_strip(&c->gate) != FPVOS_GATE_FEED) return;
    if (c->sized_for != use) { /* another number of strips: each is of another size */
        memset(c->strip_w, 0, sizeof c->strip_w);
        memset(c->strip_h, 0, sizeof c->strip_h);
        c->sized_for = use;
    }
    if (!c->strips_marked) join_strips_mark(c, 0); /* should a decoder take the goggles down, the next start does without */
    const ar8030_picture_mode mode = fpvos_rx_picture_mode(c->rx);
    int queued = 0;
    pthread_mutex_lock(&c->au_mu);
    if (mode.width) c->mode_seen = mode;
    if (c->mode.width && (mode.width != c->mode.width || mode.height != c->mode.height)) {
        pthread_mutex_unlock(&c->au_mu);
        return;
    }
    if (!c->strip_pts || s->picture != c->strip_picture) {
        c->strip_picture = s->picture;
        c->strip_pts = now > c->strip_pts ? now : c->strip_pts + 1u;
    }
    if (join_size_changed(c, annexb, len, s->key, &c->strip_w[s->index], &c->strip_h[s->index])) {
        pthread_mutex_unlock(&c->au_mu);
        return;
    }
    queued = join_queue(c, annexb, len, c->strip_pts, now, s->key, s->index + 1u, s->overlap, JOIN_AUQ * (unsigned)use);
    if (queued == 1 && s->last) {
        const ar8030_air_times *t = fpvos_rx_air_times(c->rx);
        if (t) {
            fpvos_lat_arrived(&c->lat, c->strip_pts, t->capture_us, t->sent_us, now);
            fpvos_lat_whole(&c->lat, now > c->strip_pts ? now - c->strip_pts : 0u);
            fpvos_lat_note(&c->lat, t->capture_us, s->key);
            fpvos_video_captured(c->vout, c->strip_pts, t->capture_us);
        }
    }
    pthread_mutex_unlock(&c->au_mu);
    if (queued == 1 && s->last) {
        __atomic_fetch_add(&c->video_aus, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&c->last_video_us, now, __ATOMIC_RELAXED);
        if (s->key) {
            pthread_mutex_lock(&c->s_mu);
            const uint32_t asks = c->key.asks;
            const uint64_t us = fpvos_key_whole(&c->key, now);
            pthread_mutex_unlock(&c->s_mu);
            if (us) printf("join: pictures whole again %u ms after a loss, asked %u times\n", (unsigned)(us / 1000u), asks);
        }
    }
    /* a decoder is set up at a keyframe, and needs one anew after a drop */
    if (queued < 0 || (s->last && !fpvos_video_strips_joined(c->vout))) join_want_key(c, now);
}

/* The decode thread's part of join_video_again(): nothing is queued, and nothing is being decoded by us any more. If it
 * cannot be done within this program, the session starts the whole of it again. */
static void join_video_apply(join_ctx *c) {
    const ar8030_picture_mode m = c->mode; /* not written while `again` is set */
    int r = fpvos_video_again(c->vout, FPVOS_CODEC_HEVC, m.width ? (int)m.width : 1920, m.width ? (int)m.height : 1080);
    if (r != 0) {
        printf("join: the video cannot start anew by itself: the program does\n");
        c->end = c->again_end;
        g_stop = 1;
        return; /* `again` stays: nothing more is fed */
    }
    fpvos_video_picture_size(__atomic_load_n(&c->picture, __ATOMIC_RELAXED));
    if (!c->free_panel && fpvos_video_follow(c->vout, m.width ? m.fps : 0u) != 0 && m.width)
        printf("join: the panel cannot be locked to %u pictures a second\n", m.fps);
    uint32_t decoded = 0u;
    fpvos_video_stats(c->vout, &decoded, NULL, NULL, NULL);
    __atomic_store_n(&c->again_from, decoded, __ATOMIC_RELAXED);
    __atomic_store_n(&c->decoder_dead, 0, __ATOMIC_RELAXED);
    pthread_mutex_lock(&c->au_mu);
    c->au_anew = 1; /* nothing to a decoder before a keyframe */
    c->au_wait_key = 0u;
    __atomic_store_n(&c->again, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&c->au_mu);
    join_want_key(c, join_now_us());
}

/* The decoder's program ends with the thread that started it (PR_SET_PDEATHSIG), so this one stays until the video is closed. */
static void *join_au_worker(void *arg) {
    join_ctx *c = (join_ctx *)arg;
    pthread_mutex_lock(&c->au_mu);
    for (;;) {
        while (c->auq_head == c->auq_tail && c->again != 2 && !c->au_done) pthread_cond_wait(&c->au_cv, &c->au_mu);
        if (c->au_done) break;
        if (c->again == 2) {
            c->auq_tail = c->auq_head;
            __atomic_store_n(&c->again, 1, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&c->au_mu);
            join_video_apply(c);
            pthread_mutex_lock(&c->au_mu);
            continue;
        }
        uint32_t i = c->auq_tail % JOIN_AUQ_ENTRIES; /* stays ours until auq_tail moves */
        pthread_mutex_unlock(&c->au_mu);
        int r = c->auq[i].strip ? fpvos_video_submit_strip(c->vout, c->auq[i].strip - 1u, c->auq[i].overlap, c->auq[i].data,
                                                           c->auq[i].len, c->auq[i].pts)
                                : fpvos_video_submit_au(c->vout, c->auq[i].data, c->auq[i].len, c->auq[i].pts);
        if (r == -4 && !c->auq[i].strip) __atomic_store_n(&c->decoder_dead, 1, __ATOMIC_RELAXED); /* for good */
        pthread_mutex_lock(&c->au_mu);
        if (r != 0) c->au_errs++;
        c->auq_tail++;
    }
    c->au_idle = 1;
    pthread_cond_broadcast(&c->au_cv);
    while (c->au_done < 2) pthread_cond_wait(&c->au_cv, &c->au_mu);
    pthread_mutex_unlock(&c->au_mu);
    return NULL;
}

static void join_print_latency(const char *what, const fpvos_lat_stats *s, unsigned percent) {
    static const char *const name[FPVOS_LAT_STAGES] = { "air", "radio", "decoder", "panel", "= at least" };
    printf("join: latency %s, ms, median/%u%%/worst:", what, percent);
    for (int k = 0; k < FPVOS_LAT_STAGES; k++)
        printf(" %s %.1f/%.1f/%.1f", name[k], fpvos_lat_ms(s, k, 50u), fpvos_lat_ms(s, k, percent), s->worst[k] / 1e3);
    printf(" (%u pictures)", s->n);
}

/* the Stats screen's history: every picture shown, filled whether the screen is up or not */
static fpvos_stats join_history; /* under join_history_mu */
static pthread_mutex_t join_history_mu = PTHREAD_MUTEX_INITIALIZER;

/* Takes the pictures shown since the last call, into the latency figures and the Stats screen's history. */
static void join_latency_take(join_ctx *c) {
    static uint32_t skipped_seen; /* under join_history_mu */
    uint64_t pts;
    uint32_t dec, panel, skipped = 0u;
    pthread_mutex_lock(&c->menu_mu);
    const fpvos_stats_frame link = c->stats_link;
    pthread_mutex_unlock(&c->menu_mu);
    pthread_mutex_lock(&join_history_mu);
    fpvos_video_stats(c->vout, NULL, NULL, &skipped, NULL);
    uint32_t newly = skipped > skipped_seen ? skipped - skipped_seen : 0u;
    while (fpvos_video_timing(c->vout, &pts, &dec, &panel)) {
        fpvos_lat_one one;
        pthread_mutex_lock(&c->au_mu);
        const int got = fpvos_lat_take(&c->lat, pts, dec, panel, &one);
        const uint32_t lost = c->au_drops + __atomic_load_n(&c->damaged, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&c->au_mu);
        if (!got) continue;
        fpvos_stats_frame f = link;
        f.t_us = pts + dec + panel, f.cap_us = one.capture, f.key = one.keyframe != 0, f.lost = lost;
        for (int k = 0; k < FPVOS_STATS_STAGES; k++) f.stage[k] = (float)one.us[k] / 1000.0f;
        f.skipped = newly > 65535u ? 65535u : (uint16_t)newly;
        skipped_seen = skipped, newly = 0u;
        fpvos_stats_add(&join_history, &f);
    }
    pthread_mutex_unlock(&join_history_mu);
}

static void join_latency_status(join_ctx *c) {
    static fpvos_lat_stats s; /* large; the control thread alone comes here */
    join_latency_take(c);
    pthread_mutex_lock(&c->q_mu);
    const uint32_t slots = c->rxq_most;
    c->rxq_most = 0u;
    pthread_mutex_unlock(&c->q_mu);
    pthread_mutex_lock(&c->au_mu);
    const uint32_t pics = c->auq_most;
    c->auq_most = 0u;
    s = c->lat.last;
    fpvos_lat_clear(&c->lat.last);
    pthread_mutex_unlock(&c->au_mu);
    if (!s.n) return;
    join_print_latency("now", &s, 90u);
    printf(", queued at most: %u ms of radio, %u pictures\n", slots, pics);
    double cam, cam_s, scr, scr_s;
    fpvos_video_rates(c->vout, &cam, &cam_s, &scr, &scr_s);
    if (cam > 0.0 || scr > 0.0) printf("join: rates: camera %.3f Hz over %.0f s, screen %.3f Hz over %.0f s\n", cam, cam_s, scr, scr_s);
}

static void join_on_beacon(int half, const uint8_t *payload, size_t len, void *ctx) {
    (void)half;
    join_ctx *c = (join_ctx *)ctx;
    open8030_ap_ext ext;
    if (!open8030_is_beacon_tail(payload, len)) return; /* also called for base-rate video/MAC blocks */
    c->beacons++;
    if (open8030_parse_ap_ext(payload + 16, len - 16u, 0u, &ext) == 0 && ext.allowed_count) {
        const uint8_t *q = ext.allowed_peers[0]; /* ground station the air unit is paired to */
        c->ap_peer = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | q[3];
    }
}

static void join_pair_save(const join_ctx *c, const fpvos_link *l) {
    char tmp[520];
    snprintf(tmp, sizeof tmp, "%s.new", c->pair_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    int ok = fprintf(f, "ground %02x%02x%02x%02x\n", l->ground[0], l->ground[1], l->ground[2], l->ground[3]) > 0;
    if (l->have_air) ok = fprintf(f, "air %02x%02x%02x%02x\n", l->air[0], l->air[1], l->air[2], l->air[3]) > 0 && ok;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, c->pair_path) != 0) (void)remove(tmp);
}

static int join_ground_own(uint8_t ground[4]) {
    char line[4096];
    FILE *f = fopen(TG_FPVOS_GROUND_SERIAL_FILE, "r");
    const int ok = f && fgets(line, sizeof line, f) && fpvos_ground_from_cmdline(line, TG_FPVOS_GROUND_SERIAL_KEY, ground) == 0;
    if (f) fclose(f);
    return ok ? 0 : -1;
}

/* Our address: the one the air unit knows from the pairing before, else the one of these goggles (fpvos_ground.h), which is
 * also what we pair with. A random one only if they have none. */
static void join_pair_load(join_ctx *c, int bind, uint8_t ground[4], uint8_t air[4], int *have_ground, int *have_air) {
    char line[64], name[8];
    unsigned v[4];
    *have_ground = *have_air = 0;
    FILE *f = fopen(c->pair_path, "r");
    while (f && fgets(line, sizeof line, f)) {
        if (sscanf(line, "%7s %2x%2x%2x%2x", name, &v[0], &v[1], &v[2], &v[3]) != 5) continue;
        uint8_t *to = !strcmp(name, "ground") ? ground : !strcmp(name, "air") ? air : NULL;
        if (!to) continue;
        for (int i = 0; i < 4; i++) to[i] = (uint8_t)v[i];
        *(to == ground ? have_ground : have_air) = 1;
    }
    if (f) fclose(f);
    if (*have_ground && !bind) return;
    if (join_ground_own(ground) == 0) {
        *have_ground = 1;
        *have_air = 0;
        return;
    }
    printf("join: these goggles have no serial to make an address from\n");
    if (*have_ground) return;
    f = fopen("/dev/urandom", "rb");
    *have_ground = f && fread(ground, 1u, 4u, f) == 4u;
    if (f) fclose(f);
    *have_air = 0;
}

/* Whose bursts these are, for both images: rx_mu is held, or nothing runs yet */
static void join_use_air(join_ctx *c, const uint8_t air[4]) {
    const uint8_t id = fpvos_reply_identity(air);
    fpvos_rx_use_air(c->rx, id);
    __atomic_store_n(&c->air_id, 1 + id, __ATOMIC_RELEASE);
}

static void join_on_mac(const open8030_mac_packet *pkt, void *ctx) {
    join_ctx *c = (join_ctx *)ctx;
    c->mac_pkts++;
    pthread_mutex_lock(&c->s_mu);
    const int what = fpvos_link_heard(&c->link, pkt);
    const fpvos_link l = c->link;
    pthread_mutex_unlock(&c->s_mu);
    if (what) {
        printf("join: air unit %02x%02x%02x%02x %s\n", l.air[0], l.air[1], l.air[2], l.air[3],
               what == 1 ? "has no link: logging in" : "took us");
    }
    if (what) join_use_air(c, l.air);
    if (what == 2) {
        join_pair_save(c, &l);
        pthread_mutex_lock(&c->menu_mu);
        fpvos_bind_done(&c->bind, join_now_us());
        pthread_mutex_unlock(&c->menu_mu);
    }
    if (l.foreign && !c->refused) {
        c->refused = 1;
        printf("join: the air unit is paired to another ground than %02x%02x%02x%02x\n",
               l.ground[0], l.ground[1], l.ground[2], l.ground[3]);
    }
}

static void *join_rx_worker(void *arg) {
    join_ctx *c = (join_ctx *)arg;
    (void)setpriority(PRIO_PROCESS, 0, JOIN_RX_NICE);
    for (;;) {
        pthread_mutex_lock(&c->q_mu);
        while (c->rxq_head == c->rxq_tail && !c->rx_done) pthread_cond_wait(&c->q_cv, &c->q_mu);
        if (c->rxq_head == c->rxq_tail && c->rx_done) {
            pthread_mutex_unlock(&c->q_mu);
            break;
        }
        const uint8_t *slot = c->rxq + (size_t)(c->rxq_tail % JOIN_RXQ_SLOTS) * S2_FIQ_SLOT_BYTES;
        int64_t arrival = c->rxq_ns[c->rxq_tail % JOIN_RXQ_SLOTS];
        pthread_mutex_unlock(&c->q_mu);
        pthread_mutex_lock(&c->rx_mu);
        (void)fpvos_rx_push_slot_at(c->rx, slot, arrival);
        static fpvos_rx_order o;
        while (c->order_head - __atomic_load_n(&c->order_tail, __ATOMIC_ACQUIRE) < JOIN_ORDERS && fpvos_rx_next_order(c->rx, &o)) {
            pthread_mutex_lock(&c->a_mu);
            c->orders[c->order_head++ % JOIN_ORDERS] = o;
            pthread_mutex_unlock(&c->a_mu);
        }
        if (c->rx_bind) (void)fpvos_rx_push_slot_at(c->rx_bind, slot, arrival);
        pthread_mutex_unlock(&c->rx_mu);
        pthread_mutex_lock(&c->q_mu);
        c->rxq_tail++;
        pthread_mutex_unlock(&c->q_mu);
    }
    return NULL;
}

static void join_enqueue(join_ctx *c, const uint8_t *slot) {
    pthread_mutex_lock(&c->q_mu);
    uint32_t fill = (uint32_t)(c->rxq_head - c->rxq_tail);
    if (fill >= (c->rxq_live ? JOIN_RXQ_LIVE : JOIN_RXQ_SLOTS)) c->rxq_skip = 1;
    else if (!c->rxq_live || fill <= JOIN_RXQ_RESUME) c->rxq_skip = 0;
    if (c->rxq_skip) {
        c->rxq_ovf++;
    } else {
        s2_fiq_slot_copy(c->rxq + (size_t)(c->rxq_head % JOIN_RXQ_SLOTS) * S2_FIQ_SLOT_BYTES, slot);
        c->rxq_ns[c->rxq_head % JOIN_RXQ_SLOTS] = fpvos_rx_host_ns();
        c->rxq_head++;
        if (fill + 1u > c->rxq_most) c->rxq_most = fill + 1u;
        pthread_cond_signal(&c->q_cv);
    }
    pthread_mutex_unlock(&c->q_mu);
}

/* FPVOS_JOIN_RING=FILE: stop the ring once FILE.stop exists (or at exit) and write it, oldest slot first. */
static void join_ring_flush(join_ctx *c, const char *why) {
    if (!c->iqring || !__atomic_exchange_n(&c->ring_on, 0u, __ATOMIC_ACQ_REL)) return;
    usleep(5000); /* let an in-flight slot copy finish */
    uint32_t head = __atomic_load_n(&c->ring_head, __ATOMIC_ACQUIRE);
    uint32_t n = head < c->ring_n ? head : c->ring_n;
    FILE *f = fopen(c->ring_path, "wb");
    if (f) {
        for (uint32_t i = 0; i < n; i++)
            (void)fwrite(c->iqring + (size_t)((head - n + i) % c->ring_n) * S2_FIQ_SLOT_BYTES, 1,
                         S2_FIQ_SLOT_BYTES, f);
        fclose(f);
    }
    printf("join: ring (%s): wrote %u of %u slots to %s\n", why, n, head, c->ring_path);
    fflush(stdout);
}

/* Have the DSP send samples again, and keep the first ring_n slots of them. */
static void join_ring_begin(join_ctx *c) {
    c->ring_waits = 0;
    c->ring_runs = 1;
    pthread_mutex_lock(&c->rx_mu);
    fpvos_rx_use_bins(c->rx, FPVOS_RX_SAMPLES);
    pthread_mutex_unlock(&c->rx_mu);
    __atomic_store_n(&c->ring_on, 1u, __ATOMIC_RELEASE);
}

/* The ring is full: the DSP goes on as before. */
static void join_ring_end(join_ctx *c) {
    if (c->ring_runs != 1 || __atomic_load_n(&c->ring_head, __ATOMIC_ACQUIRE) < c->ring_n) return;
    c->ring_runs = 2;
    printf("join: recorded %u slots, to be written at the end\n", c->ring_n);
    pthread_mutex_lock(&c->rx_mu);
    fpvos_rx_use_bins(c->rx, c->use_bins);
    pthread_mutex_unlock(&c->rx_mu);
}

enum { PROBE_OFF = 0, PROBE_WAIT, PROBE_UP, PROBE_BACK, PROBE_DONE };
#define PROBE_HOLD_US 2000000u /* at the highest rate we can read before it starts */
#define PROBE_UP_US   700000u  /* how long the other rate is asked for */
#define PROBE_WIDE_US 2000000u /* the same at 10 MHz: without replies in time the air unit gives up after 1 s */
#define PROBE_WIDTH_US 40000u  /* from asking for a width to having it, about */
#define PROBE_LATE_US 150.0    /* at 10 MHz bursts begin so much later in the cycle, and the replies follow them */

/* Every 50 ms once linked. Returns nonzero while the rates' own policy has to keep out of it: the modem's is off then, and the
 * requests are in the messages we give it. */
static int join_probe(join_ctx *c, uint64_t now, const fpvos_rx_stats *st) {
    const int top = fpvos_rate_index(6), stat = k_fpvos_rate[top].stat;
    /* With a width the samples come as they are and the DSP reads no bursts: the modem's policy has nothing to go by, so we ask from the start */
    const int own = c->probe_width != 0;
    if (c->probe == PROBE_WAIT && (own ? c->probe_rate.received != top : c->rate.target != top || c->rate.received != top)) c->probe_top = now;
    if (c->probe == PROBE_WAIT && now - c->probe_top >= PROBE_HOLD_US) {
        c->probe = PROBE_UP;
        c->probe_t0 = now;
        c->probe_ask = 0u;
        printf("join: probe: recording, asking for %d MHz and MCS %d\n", c->probe_width ? c->probe_width : 5, c->probe_mcs);
        join_ring_begin(c);
    }
    if (c->probe == PROBE_DONE || (c->probe == PROBE_WAIT && !own)) return 0;
    if (c->probe != PROBE_WAIT) join_ring_end(c);
    if (c->probe == PROBE_UP && now - c->probe_t0 >= (c->probe_width ? PROBE_WIDE_US : PROBE_UP_US)) {
        c->probe = PROBE_BACK;
        c->probe_back = now;
        c->probe_ask = 0u;
        printf("join: probe: asking for MCS %d again\n", k_fpvos_rate[top].mcs);
    }
    (void)fpvos_rate_step(&c->probe_rate, now, st->coded_blocks, st->coded_bad, 1); /* only for the rate that comes */
    if (c->probe == PROBE_BACK && c->ring_runs == 2 && c->probe_rate.received == top && st->coded_bad[stat] == c->probe_bad &&
        st->coded_blocks[stat] > c->probe_all) {
        c->probe = PROBE_DONE;
        printf("join: probe: MCS %d again %u ms after the first request\n", k_fpvos_rate[top].mcs, (unsigned)((now - c->probe_t0) / 1000u));
        pthread_mutex_lock(&c->s_mu);
        c->link.mcs = FPVOS_LINK_NO_MCS; /* the modem's turn again: a request of ours in the same reply would spoil both */
        c->link.mcs_left = 0u;
        pthread_mutex_unlock(&c->s_mu);
        return 1;
    }
    c->probe_all = st->coded_blocks[stat];
    c->probe_bad = st->coded_bad[stat];
    if (!c->probe_ask || now - c->probe_ask >= FPVOS_RATE_ASK_US) {
        c->probe_ask = now;
        pthread_mutex_lock(&c->s_mu);
        if (c->probe_width) fpvos_link_ask_width(&c->link, c->probe != PROBE_UP ? 2u : c->probe_width == 40 ? 5u : c->probe_width == 20 ? 4u : 3u);
        fpvos_link_ask_rate(&c->link, c->probe == PROBE_UP ? c->probe_mcs : k_fpvos_rate[top].mcs, FPVOS_RATE_RUN);
        pthread_mutex_unlock(&c->s_mu);
    }
    return 1;
}

/* The link's width (--width): fpvos_width.h chooses. The bridge changes over by itself as the air unit does, and back
 * when it loses it, which the slots tell. */
#define WIDTH_GONE_US  250000u

/* The modem has to find its own way back from a wide link. It could not search from the start if the air unit was new. */
static int join_width_seek(join_ctx *c) {
    if (c->width_seek == 1) return 1;
    pthread_mutex_lock(&c->rx_mu);
    c->width_seek = fpvos_rx_searches(c->rx) ? 1 : fpvos_rx_use_search(c->rx, 1) ? 2 : 0;
    if (c->width_seek == 2) fpvos_rx_use_bins(c->rx, FPVOS_RX_WORDS);
    pthread_mutex_unlock(&c->rx_mu);
    if (c->width_seek == 2) printf("join: width: the modem searches by itself from now on\n");
    return c->width_seek == 1;
}

/* The width the air unit's bursts come with now. The modem chooses it on the radio chip: `widths` here only says how
 * wide it may get. */
static int join_mhz_on_air(join_ctx *c, uint64_t now) {
    const uint64_t came = __atomic_load_n(&c->burst_us, __ATOMIC_RELAXED);
    return came && now < came + WIDTH_GONE_US ? (int)(__atomic_load_n(&c->burst_head[6], __ATOMIC_RELAXED) & 0xffu) : 5;
}

/* Every 50 ms. The modem chooses the width (fpvos_reply_loop.h): what it says of that, and what it needs of us for it. */
static void join_width(join_ctx *c, uint64_t now, const fpvos_rx_stats *st, int linked) {
    const uint32_t r = __atomic_load_n(&c->width_report, __ATOMIC_RELAXED), was = c->width_was;
    const int want = (int)(r & 0xffu), from = (int)(r >> 8 & 0xffu), waits = (int)(r >> 16 & 1u), mcs = r >> 17 & 0xfu ? (int)(r >> 17 & 0xfu) - 2 : -99;
    const uint64_t came = __atomic_load_n(&c->burst_us, __ATOMIC_RELAXED);
    const int wide = came && now < came + WIDTH_GONE_US;
    const int mhz = join_mhz_on_air(c, now);
    const int is = c->rate.received >= 0 ? k_fpvos_rate[c->rate.received].mcs : -99;
    c->width_was = r;
    if (want && (r >> 24) != (was >> 24)) {
        const uint64_t n = st->halves - c->width_halves;
        printf("join: width: %d MHz, MCS %d wanted; %s %d MHz, MCS %d, %.1f passes a half burst\n", want, mcs,
               !linked ? "no login any more at" : want > from ? "up from" : want == from ? "it did not come, still" : "down from", !linked || want == from ? mhz : from, is,
               n ? (double)(st->passes - c->width_passes) / (double)n : 0.0);
        c->width_since = now;
        c->width_halves = st->halves;
        c->width_passes = st->passes;
    } else if (want && (was >> 16 & 1u) && !waits) {
        printf("join: width: %d MHz, MCS %d, %u ms later\n", want, is, (unsigned)((now - c->width_since) / 1000u));
    }
    /* It goes up only when it can find its own way back, and when this air unit's symbol 0 is in the image */
    if (linked && c->widths.steps > 1 && want <= 5 && !waits && (c->track & S2_FIQ_TRACK_REPLIES)) (void)join_width_seek(c);
    __atomic_store_n(&c->width_narrow, !wide && want <= 5, __ATOMIC_RELEASE);
    const int air = __atomic_load_n(&c->air_id, __ATOMIC_ACQUIRE);
    const int ready = air && __atomic_load_n(&c->burst_for, __ATOMIC_ACQUIRE) == air && __atomic_load_n(&c->shifts, __ATOMIC_ACQUIRE) == 3u;
    pthread_mutex_lock(&c->s_mu);
    c->widths_want = (int)FPVOS_WIDTHS(ready, c->widths.most, c->widths.fixed);
    pthread_mutex_unlock(&c->s_mu);
}

/* Armed, or armed when the link was lost: nothing then takes the video or the air unit away */
static int join_armed(join_ctx *c);

/* The setting, while the session runs */
static void join_width_setting(join_ctx *c) {
    const int most = fpvos_setting_width();
    if ((!c->session && !getenv("FPVOS_AIR")) || c->widths.fixed || !c->widths.most || most == c->widths.most) return;
    const int program = c->width && (most == 10) != (c->width == 10); /* 10 MHz is another program */
    if (program && join_armed(c)) return; /* at disarming */
    printf("join: width: up to %d MHz from now on\n", most);
    if (program) {
        join_relink(c, RELINK_WIDTH);
        return;
    }
    fpvos_width_most(&c->widths, most);
}

/* "Max MCS" and "Link Profile": the modem takes them up as the link runs */
static void join_rate_setting(join_ctx *c) {
    const int mcs = fpvos_setting_max_mcs(), profile = fpvos_setting_profile();
    if (mcs == c->max_mcs && profile == c->profile) return;
    printf("join: rate: from now on up to MCS %d (0: no limit), profile %d\n", mcs, profile);
    c->max_mcs = mcs;
    c->profile = profile;
}

static void join_move(join_ctx *c, int to, int linked);
static int join_width_seek(join_ctx *c);
static void join_on_channel(join_ctx *c, uint8_t channel);
static void join_modes(const ar8030_air_report *a);

static fpvos_menu_world join_world(join_ctx *c);

/* "Strips" as kept: 2 to 4, else whole pictures */
static int join_strips_kept(const join_ctx *c) {
    const int32_t n = c->menu.want[FPVOS_SET_STRIPS];
    return n >= 2 && n <= FPVOS_STRIPS_MAX ? (int)n : 1;
}

static void join_strips_mark_off(join_ctx *c) {
    char path[320];
    if (c->strips_marked && join_strips_file(c, path, sizeof path) == 0) (void)unlink(path);
}

/* A try ends well with the first joined picture, or when the goggles are still here after JOIN_STRIPS_TRIAL_US: on a
 * weak link no picture may ever be whole. */
static void join_strips_trial(join_ctx *c) {
    if (c->strips_marked != 1) return;
    if (!(c->vout && fpvos_video_strips_joined(c->vout)) && join_now_us() - c->strips_marked_us < JOIN_STRIPS_TRIAL_US) return;
    join_strips_mark_off(c);
    c->strips_marked = 2;
}

/* The video starts anew, with every setting that takes that as it is now, and nothing else does: the last picture, the HUD,
 * its menu, the recorder and the link stay. The control thread's, or the main one's between two links. */
static void join_video_again(join_ctx *c, const char *why, int end) {
    if (__atomic_load_n(&c->again, __ATOMIC_ACQUIRE)) return;
    printf("join: %s: the video starts anew\n", why);
    if (!c->au_run) { /* nobody would do it */
        c->end = end;
        g_stop = 1;
        return;
    }
    __atomic_store_n(&c->again_us, join_now_us(), __ATOMIC_RELAXED);
    c->again_end = end;
    pthread_mutex_lock(&c->au_mu);
    __atomic_store_n(&c->again, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&c->au_mu);

    const ar8030_picture_mode video = fpvos_setting_video();
    if (memcmp(&video, &c->video_set, sizeof video)) c->no_mode = 0;
    c->video_set = video;
    if (c->strips_marked == 1) join_strips_mark_off(c); /* what is on trial did not fail (else it is 2) */
    pthread_mutex_lock(&c->rx_mu); /* no callback runs, and those to come see `again` */
    pthread_mutex_lock(&c->menu_mu);
    __atomic_store_n(&c->picture, (int)c->menu.want[FPVOS_SET_PICTURE], __ATOMIC_RELAXED);
    c->strips = join_strips_kept(c);
    c->camera_start = join_camera_rec(c);
    pthread_mutex_unlock(&c->menu_mu);
    char tried[320];
    c->strips_blocked = join_strips_file(c, tried, sizeof tried) == 0 && join_strips_blocked(tried, c->strips);
    c->strips_marked = 0;
    c->strips_asked_us = 0u;
    __atomic_store_n(&c->strips_use, 0, __ATOMIC_RELAXED);
    memset(&c->gate, 0, sizeof c->gate);
    __atomic_store_n(&c->gate_anew, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&c->size_changed, 0, __ATOMIC_RELAXED);
    c->sized_for = c->au_w = c->au_h = 0;
    memset(c->strip_w, 0, sizeof c->strip_w);
    memset(c->strip_h, 0, sizeof c->strip_h);
    pthread_mutex_lock(&c->au_mu);
    memset(&c->mode, 0, sizeof c->mode);
    if (c->live_tx && !c->no_mode) c->mode = video; /* asking takes transmit */
    memset(&c->mode_seen, 0, sizeof c->mode_seen);
    c->mode_anew = 1;
    __atomic_store_n(&c->again, 2, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&c->au_cv);
    pthread_mutex_unlock(&c->au_mu);
    pthread_mutex_unlock(&c->rx_mu);
    printf("join: video: %ux%u at %u (0: as the air unit sends it), %d strips%s, %d %% of the screen\n", c->mode.width, c->mode.height,
           c->mode.fps, c->strips, c->strips_blocked ? " (they failed before: whole pictures)" : "", c->picture);
}

/* The decoder failed or its program ended: once more, but not for ever */
static void join_video_fault(join_ctx *c, const char *why) {
    if (c->strips_marked == 1) join_strips_mark(c, 1); /* strips were on trial: whole pictures then */
    if (fpvos_apply_fault(&c->video_faults, join_now_us())) {
        join_video_again(c, why, FPVOS_END_DECODER);
        return;
    }
    printf("join: %s, %d times\n", why, c->video_faults.n);
    c->end = FPVOS_END_DECODER;
    g_stop = 1;
}

/* The camera held to the screen's refresh (fpvos_lead.h): what the video output asks of it goes to the air unit */
static void join_lead_tick(join_ctx *c, int linked) {
    if (!c->vout) return;
    pthread_mutex_lock(&c->menu_mu);
    const double fastest = c->menu_air.have_info ? strtod(c->menu_air.camlock, NULL) : 0.0;
    const int sync = c->menu.want[FPVOS_SET_SYNC], on = sync == 1 || sync == 2; /* 2: LEAD TIGHT */
    pthread_mutex_unlock(&c->menu_mu);
    fpvos_video_lead_camera(c->vout, linked && on && fastest > 10.0 && fastest < 1000.0 ? fastest : 0.0, sync == 2);
    uint32_t period, anchor;
    const uint32_t seq = fpvos_video_lead(c->vout, &period, &anchor);
    if (!linked || !c->live_tx || seq == c->lead_sent) return;
    uint8_t d[9] = { period ? 1u : 0u };
    for (int i = 0; i < 4; i++) d[1 + i] = (uint8_t)(period >> (8 * i)), d[5 + i] = (uint8_t)(anchor >> (8 * i));
    pthread_mutex_lock(&c->s_mu);
    if (!c->link.set_left) { /* else at the next turn */
        fpvos_link_ask_set(&c->link, AR8030_CMD_CAM_LOCK, d, sizeof d);
        c->lead_sent = seq;
        if ((period != 0u) != c->lead_holding) {
            c->lead_holding = period != 0u;
            printf("join: camera lock: %s\n", period ? "asking the air unit to hold its camera to this screen" : "letting its camera go");
        }
    }
    pthread_mutex_unlock(&c->s_mu);
}

/* Once a second while linked: the air unit is told how many strips to send, until it does. Whole pictures for the camera
 * stream recorder, which takes one access unit a picture, and where the decoders cannot do it. */
static void join_strips_tick(join_ctx *c) {
    pthread_mutex_lock(&c->menu_mu);
    const int most = c->menu_air.have_info ? c->menu_air.strips : 0, said = c->menu_air.strips_now;
    pthread_mutex_unlock(&c->menu_mu);
    const int camera = c->camera_start;
    const int anew = __atomic_load_n(&c->gate_anew, __ATOMIC_RELAXED);
    if (!c->session || !c->vout || (most < 2 && !anew) || __atomic_load_n(&c->again, __ATOMIC_ACQUIRE)) return;
    const int failed = fpvos_video_strips_failed(c->vout);
    if (failed || anew) { /* the other kind of decoder is not opened beside these */
        if (failed) join_strips_mark(c, 1); /* whole pictures from now on */
        join_video_again(c, failed ? "strips: the decoders failed" : "strips: the air unit no longer sends them", FPVOS_END_SETTING);
        return;
    }
    const int whole = c->strips_blocked || camera || __atomic_load_n(&c->gate.kind, __ATOMIC_RELAXED) == FPVOS_GATE_WHOLE;
    int use = whole ? 1 : c->strips;
    if (use > most) use = most;
    fpvos_video_strips(c->vout, use);
    __atomic_store_n(&c->strips_use, use, __ATOMIC_RELAXED);
    const int target = use;
    const int seen = __atomic_load_n(&c->strips_seen, __ATOMIC_RELAXED), now_n = seen ? seen : said;
    const uint64_t now = join_now_us();
    if (!c->live_tx || !now_n || now_n == target || now - c->strips_asked_us < JOIN_STRIPS_EVERY_US) return;
    const uint8_t n = (uint8_t)target;
    pthread_mutex_lock(&c->s_mu);
    if (!c->link.set_left) {
        fpvos_link_ask_set(&c->link, AR8030_CMD_STRIPS, &n, 1u);
        c->strips_asked_us = now;
        printf("join: strips: the air unit sends %d, asked for %d\n", now_n, target);
    }
    pthread_mutex_unlock(&c->s_mu);
}

/* Once a second: the link goes to what is chosen (fpvos_channels.h): a channel that was asked for, or AUTO's or AUTO HOP's. A fixed
 * channel is otherwise left alone. The modem goes along by itself: for that it has to follow the bursts by itself. Not while armed. */
#define JOIN_MOVE_WAIT_S 10
static void join_place(join_ctx *c, int linked) {
    c->ch_mode = fpvos_ch_chosen(c->data_dir); /* the list can have changed it */
    if (c->session && linked && c->channel != c->saved_ch) fpvos_ch_save(c->data_dir, c->saved_ch = c->channel); /* the modem has followed it */
    const int chosen = c->move_ch > 0 ? c->move_ch : c->ch_mode;
    if (chosen == FPVOS_CH_FIXED || (!c->move_ch && c->then_ch >= 0)) { /* (pairing: its channel is kept until the move) */
        c->place.begun = 0;
        return;
    }
    if (!linked) return;
    if (join_armed(c)) {
        if (c->move_ch > 0) printf("join: move: not done (armed)\n");
        c->move_ch = 0;
        return;
    }
    if (!c->live_tx || fpvos_ch_row(c->channel) < 0 || !(c->track & S2_FIQ_TRACK_REPLIES) || !join_width_seek(c)) {
        if (c->move_ch > 0 && ++c->move_wait >= JOIN_MOVE_WAIT_S) {
            printf("join: move: not done (the modem cannot follow it)\n");
            c->move_ch = 0;
        }
        return;
    }
    pthread_mutex_lock(&c->s_mu);
    const int busy = c->link.set_left != 0u;
    const uint32_t links = c->link.links;
    pthread_mutex_unlock(&c->s_mu);
    if (busy) return;
    fpvos_place *p = &c->place;
    const uint64_t came = __atomic_load_n(&c->burst_us, __ATOMIC_RELAXED);
    const int told = came && join_now_us() < came + WIDTH_GONE_US && __atomic_load_n(&c->burst_head[5], __ATOMIC_RELAXED) >= 64u;
    const int clean = told ? (int)(__atomic_load_n(&c->burst_head[15], __ATOMIC_RELAXED) >> 24) : 0;
    const int step = fpvos_place_step(p, chosen, links, c->channel, &c->levels, clean), hop = chosen == FPVOS_CH_HOP;
    if (step == FPVOS_PLACE_LIST || step == FPVOS_PLACE_GO) {
        pthread_mutex_lock(&c->s_mu);
        if (step == FPVOS_PLACE_LIST) fpvos_link_ask_channels(&c->link, p->khz, p->n);
        else fpvos_link_ask_move(&c->link, (uint32_t)fpvos_ch_mhz(p->to) * 1000u, hop);
        pthread_mutex_unlock(&c->s_mu);
    }
    if (step == FPVOS_PLACE_GO && hop) printf("join: channel: AUTO HOP: the air unit chooses from now on, from %d MHz\n", fpvos_ch_mhz(p->to));
    else if (step == FPVOS_PLACE_GO) printf("join: channel: telling the air unit to go to CH %d, %d MHz (on CH %d)\n", fpvos_ch_number(p->to), fpvos_ch_mhz(p->to), fpvos_ch_number(c->channel));
    else if (step == FPVOS_PLACE_THERE && !hop) printf("join: channel: on CH %d, %d MHz\n", fpvos_ch_number(c->channel), fpvos_ch_mhz(c->channel));
    else if (step == FPVOS_PLACE_NOT) printf("join: channel: the air unit does not go to CH %d: it stays on CH %d\n", fpvos_ch_number(p->to), fpvos_ch_number(c->channel));
    if (step == FPVOS_PLACE_THERE || step == FPVOS_PLACE_NOT) c->move_ch = 0;
}

/* Once a second in a session: a resolution chosen since it started, and a channel to move the air unit to (run/fpvos/move,
 * from the channel list). Only a linked air unit can be told. */
static void join_menu(join_ctx *c, int linked) {
    /* "Record on Arm": the recorder is in DJI's UI program, which looks for this file. Left as it is while the link is
     * lost, so a recording does not stop in the middle of a flight. */
    if (linked) {
        pthread_mutex_lock(&c->menu_mu);
        const int on = c->menu.want[FPVOS_SET_REC_ARM] == 1 && join_world(c).armed;
        pthread_mutex_unlock(&c->menu_mu);
        char armed[320];
        if (fpvos_run_file(armed, sizeof armed, TG_FPVOS_ARMED_FILE) == 0) {
            if (!on) (void)unlink(armed);
            else if (access(armed, F_OK) != 0) {
                FILE *a = fopen(armed, "we");
                if (a) (void)fclose(a);
            }
        }
    }
    const int again = __atomic_load_n(&c->again, __ATOMIC_ACQUIRE); /* it starts anew right now */
    if (!again && c->vout && fpvos_video_decoder_gone(c->vout)) join_video_fault(c, "the video decoder's program ended");
    else if (!again && __atomic_load_n(&c->decoder_dead, __ATOMIC_RELAXED)) join_video_fault(c, "the video decoder did not start");
    else if (!again && __atomic_load_n(&c->size_changed, __ATOMIC_RELAXED) && c->move_ch <= 0) /* armed too: nothing decodes as it is */
        join_video_again(c, "the pictures changed size", FPVOS_END_SETTING);
    if (g_stop) return;
    /* AUTO or AUTO HOP turned on or off: whether the modem looks elsewhere for a lost air unit is set as it starts */
    pthread_mutex_lock(&c->menu_mu);
    const int research = c->session && c->hop_search != (c->ch_mode != FPVOS_CH_FIXED) && c->menu.stage == FPVOS_MENU_CLOSED;
    pthread_mutex_unlock(&c->menu_mu);
    if (research && c->move_ch <= 0 && !join_armed(c)) {
        printf("join: another channel mode is set\n");
        join_relink(c, RELINK_MODE);
        return;
    }
    /* What takes the video anew: all of it together, once the menu is closed (its values are stepped through), not in flight */
    const int armed = join_armed(c);
    const ar8030_picture_mode want = fpvos_setting_video();
    pthread_mutex_lock(&c->menu_mu);
    const int closed = !c->session || c->menu.stage == FPVOS_MENU_CLOSED;
    const int resize = c->picture && c->menu.want[FPVOS_SET_PICTURE] != c->picture;
    const int restrip = c->session && join_strips_kept(c) != c->strips;
    /* the DVR's source says whether there can be strips at all. At once: Record is the next row. */
    const int resource = c->session && c->strips > 1 && !c->strips_blocked && !(c->menu_air.have_info && c->menu_air.strips < 2) &&
                         join_camera_rec(c) != c->camera_start && !join_world(c).recording;
    pthread_mutex_unlock(&c->menu_mu);
    const int remode = c->live_tx && memcmp(&want, &c->video_set, sizeof want);
    if (!armed && c->move_ch <= 0 && !__atomic_load_n(&c->again, __ATOMIC_ACQUIRE)) {
        if (closed && (resize || restrip || remode)) {
            char why[96];
            snprintf(why, sizeof why, "set anew:%s%s%s", remode ? " resolution" : "", restrip ? " strips" : "", resize ? " picture size" : "");
            join_video_again(c, why, FPVOS_END_SETTING);
        } else if (resource) join_video_again(c, "the DVR source changes whether there are strips", FPVOS_END_SETTING);
    }
    join_strips_trial(c);
    if (linked) join_strips_tick(c);
    /* Air units pair on one channel only: once the link has held, take this one to where the goggles were */
    if (c->then_ch >= 0 && linked && ++c->then_wait >= JOIN_THEN_S && !armed) {
        if (c->ch_mode == FPVOS_CH_FIXED) join_move(c, c->then_ch, linked); /* AUTO and AUTO HOP place it themselves */
        c->then_ch = -1;
        return;
    }
    char path[320], line[32] = "";
    if (fpvos_run_file(path, sizeof path, TG_FPVOS_MOVE_FILE) != 0) return;
    FILE *f = fopen(path, "re");
    if (!f) return;
    if (!fgets(line, sizeof line, f)) line[0] = 0;
    fclose(f);
    (void)unlink(path);
    if (armed) printf("join: move: not done (armed)\n");
    else {
        fpvos_ch_choose(c->data_dir, c->ch_mode = FPVOS_CH_FIXED);
        join_move(c, atoi(line), linked);
    }
}

/* A move to channel `to` was asked for: join_place() takes the running link there. */
static void join_move(join_ctx *c, int to, int linked) {
    if (!linked || !c->live_tx || fpvos_ch_row(to) < 0) {
        printf("join: move: not done (no link, no transmit, or no such channel)\n");
        return;
    }
    c->move_ch = to;
    c->move_wait = 0;
    c->place.begun = 0;
}

/* The modem asks the air unit for the level that suits (fpvos_air_pwr.h). What it asked for and why, and the unit's own reports for it */
static void join_power(join_ctx *c, const fpvos_rx_stats *st) {
    static const char *const k_why[] = { "", "strong signal", "weak signal", "half bursts lost", "back at 5 MHz", "it says so", "fixed", "it does not answer", "once more, to be sure" };
    pthread_mutex_lock(&c->s_mu);
    if (st->air.dbm4) c->air_said = (uint32_t)st->air.count << 8 | st->air.dbm4;
    pthread_mutex_unlock(&c->s_mu);
    const uint32_t r = __atomic_load_n(&c->pwr_report, __ATOMIC_RELAXED), was = c->pwr_was, why = r >> 12 & 15u;
    if (!((r ^ was) & 0x00ffffffu)) return;
    const uint64_t n = st->halves - c->pwr_halves;
    char took[32] = "-";
    if (n && st->halves >= c->pwr_halves) (void)snprintf(took, sizeof took, "%.1f", (double)(st->passes - c->pwr_passes) / (double)n);
    if (why && why < sizeof k_why / sizeof k_why[0])
        printf("join: air unit's power: %s %u dBm, %u before: %s; signal %u dB over the noise, %s passes at MCS %d since the last change; it says %.2f dBm\n",
               why == FPVOS_PWR_SAID ? "taken to be" : "asking for", why == FPVOS_PWR_SAID ? r & 63u : r >> 6 & 63u, was & 63u, k_why[why], r >> 24 & 63u, took,
               c->rate.received >= 0 ? k_fpvos_rate[c->rate.received].mcs : -99, st->air.dbm4 / 4.0);
    c->pwr_was = r;
    c->pwr_halves = st->halves;
    c->pwr_passes = st->passes;
}

/* Once a second in a session: the air unit's power by the settings, and a message when it goes to low power or leaves it */
static void join_air(join_ctx *c, int linked, uint64_t now) {
    fpvos_air_want want = fpvos_setting_air();
    pthread_mutex_lock(&c->menu_mu); /* chosen in the HUD: tinkerglass's setting no longer holds */
    const int chosen = c->menu.want[FPVOS_SET_PWR] != FPVOS_MENU_UNSET ? (int)c->menu.want[FPVOS_SET_PWR] : 0;
    if (chosen) want.power = 0;
    if (c->menu.want[FPVOS_SET_STANDBY] != FPVOS_MENU_UNSET) want.low_power = -1;
    pthread_mutex_unlock(&c->menu_mu);
    pthread_mutex_lock(&c->rx_mu);
    const ar8030_air_report r = fpvos_rx_osd(c->rx)->air;
    join_modes(&r);
    pthread_mutex_unlock(&c->rx_mu);
    __atomic_store_n(&c->peek.full, r.low_power == 0 && r.dbm > 20.0f ? 1u : 0u, __ATOMIC_RELAXED);
    int say, value;
    char text[64];
    const int ask = fpvos_air_step(&c->air, &want, &r, linked, now, &say, &value);
    if (ask) {
        pthread_mutex_lock(&c->s_mu);
        if (ask & FPVOS_AIR_ASK_POWER) fpvos_link_ask_power(&c->link, (unsigned)want.power);
        if (ask & FPVOS_AIR_ASK_LOW) fpvos_link_ask_low(&c->link, want.low_power);
        pthread_mutex_unlock(&c->s_mu);
    }
    /* the level it is on or is asked for: chosen in the HUD, else tinkerglass's setting, else its own */
    fpvos_air_want top = want;
    if (chosen) top.power = chosen;
    else if (!top.power) top.power = r.power;
    pthread_mutex_lock(&c->s_mu);
    const int most = linked ? fpvos_air_most(&c->air, &top, &r) : 0, news = most && most != c->air_most;
    c->air_most = most;
    pthread_mutex_unlock(&c->s_mu);
    if (news) printf("join: air unit: %s, up to %d dBm\n", r.models != c->air.models ? r.model : "it has not said its model", most);
    if (ask & FPVOS_AIR_ASK_POWER) printf("join: air unit: its power setting is %u, asking for %d (mW, one more: up to)\n", r.power, want.power);
    if (ask & FPVOS_AIR_ASK_LOW) printf("join: air unit: asking for low power while disarmed: %s\n", want.low_power ? "on" : "off");
    if (fpvos_air_text(say, value, text, sizeof text))
        printf("join: \"%s\"%s\n", text, fpvos_osd_link_say(&c->osd, say, value) ? "" : " (the goggles' UI does not listen)");
}

/* Armed by what the flight controller draws, for a link that carries no MSP_STATUS: its OSD says DISARMED until it
 * arms. -1: that word has not been seen, so its absence says nothing. */
static int osd_armed(const ar8030_osd_screen *o) {
    static int seen;
    int words = 0;
    for (int r = 0; r < AR8030_OSD_ROWS; r++) {
        char line[AR8030_OSD_COLS + 1];
        for (int i = 0; i < AR8030_OSD_COLS; i++) line[i] = o->cell[r][i] ? (char)o->cell[r][i] : ' ';
        line[AR8030_OSD_COLS] = 0;
        if (strstr(line, "DISARMED") || strstr(line, "STATS") || strstr(line, "MENU")) return seen = 1, 0;
        words |= (int)(strspn(line, " ") < AR8030_OSD_COLS);
    }
    return seen && words ? 1 : -1;
}

/* What the HUD's menu goes by. menu_mu is held. */
static fpvos_menu_world join_world(join_ctx *c) {
    static uint8_t ch[FPVOS_NCH];
    static uint16_t mhz[FPVOS_NCH];
    for (int i = 0; i < FPVOS_NCH; i++) ch[i] = (uint8_t)FPVOS_CH[i].index, mhz[i] = (uint16_t)FPVOS_CH[i].mhz;
    const ar8030_air_report *a = &c->menu_air;
    const fpvos_menu_world w = {
        .linked = c->menu_linked, .can_send = c->live_tx, .binding = c->bind.state == FPVOS_BIND_RUNNING && !c->menu_linked,
        .bind_s = fpvos_bind_left(&c->bind, join_now_us()), .bind_state = c->bind.state,
        .searching = __atomic_load_n(&c->searching, __ATOMIC_RELAXED) ? fpvos_ch_number(c->channel) : 0,
        /* the flight controller's word; without one, full power with low-until-armed set */
        .armed = c->menu_linked && (c->fc_armed >= 0 ? c->fc_armed : a->low_setting == 1 && a->low_power == 0),
        /* a link lost in flight is when a press would cost the most; a craft that stays away stops refusing after 30 s,
         * as fpvOS has it (kestrel-gnd ui/bind_guard.hpp) */
        .bind_armed = !c->menu_linked && c->armed_last && join_now_us() - c->armed_us < 30000000u,
        .channel = c->channel, .channel_mode = c->ch_mode, .width_mhz = c->hud_data.width_mhz, .no_buzzer = c->no_buzzer,
        .recording = c->hud_data.rec_s >= 0, .folder = TG_FPVOS_CARD_MEDIA_DIR, .free_mb = c->free_mb, .channels = ch, .mhz = mhz, .channel_count = FPVOS_NCH, .air = a,
        .strips_failed = c->strips_blocked ? c->strips : 0,
    };
    return w;
}

static int join_armed(join_ctx *c) {
    pthread_mutex_lock(&c->menu_mu);
    const int armed = c->menu_linked ? join_world(c).armed : c->armed_last;
    pthread_mutex_unlock(&c->menu_mu);
    return armed;
}

static void join_menu_load(join_ctx *c) {
    char path[320], text[1024];
    fpvos_menu_init(&c->menu);
    c->fc_armed = -1;
    c->free_mb = -1;
    c->menu_air.temp_c = AR8030_NO_TEMP;
    c->menu_air.low_power = c->menu_air.camera_off = c->menu_air.low_setting = -1;
    c->hud_data = fpvos_hud_none();
    c->hud_data.channel = c->channel, c->hud_data.width_mhz = 5;
    if (!c->session) return;
    fpvos_setting_hud(c->data_dir);
    snprintf(path, sizeof path, "%s/hud.conf", c->data_dir);
    FILE *f = fopen(path, "re");
    if (!f) return;
    text[fread(text, 1u, sizeof text - 1u, f)] = 0;
    fclose(f);
    fpvos_menu_load(&c->menu, text);
}

static void join_menu_save(join_ctx *c) {
    char path[320], tmp[336], text[1024];
    const int n = fpvos_menu_save(&c->menu, text, sizeof text);
    if (n < 0 || !c->session) return;
    snprintf(path, sizeof path, "%s/hud.conf", c->data_dir);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    FILE *f = fopen(tmp, "we");
    if (!f) return;
    const int ok = fwrite(text, 1u, (size_t)n, f) == (size_t)n;
    if (fclose(f) != 0 || !ok || rename(tmp, path) != 0) printf("join: menu: the settings were not saved\n");
}

/* Every 50 ms: does the next thing the menu asks for. A command waits until the one before it has been said. */
static void join_menu_act(join_ctx *c) {
    pthread_mutex_lock(&c->menu_mu);
    if (!c->menu_have) c->menu_have = fpvos_menu_take(&c->menu, &c->menu_act);
    if (c->menu_have) {
        const fpvos_menu_act *a = &c->menu_act;
        int done = 1;
        switch (a->type) {
        case FPVOS_ACT_SAVE: join_menu_save(c); break;
        case FPVOS_ACT_RECORD: { /* the preload has the recorder: it takes the file away and starts or stops */
            char path[320];
            if (fpvos_run_file(path, sizeof path, TG_FPVOS_REC_REQUEST_FILE) == 0) {
                FILE *f = fopen(path, "we");
                if (f) fclose(f);
            }
            break;
        }
        case FPVOS_ACT_SEARCH:
            if (!c->menu_linked) __atomic_store_n(&c->searching, 1, __ATOMIC_RELAXED);
            break;
        case FPVOS_ACT_BIND:
            if (!c->session || !c->live_tx) break;
            if (c->bind.state == FPVOS_BIND_RUNNING) {
                fpvos_bind_cancel(&c->bind);
                join_relink(c, RELINK_BACK);
            } else {
                fpvos_bind_open(&c->bind, join_now_us());
                join_relink(c, RELINK_BIND);
            }
            break;
        case FPVOS_ACT_MOVE:
            fpvos_ch_choose(c->data_dir, c->ch_mode = FPVOS_CH_FIXED);
            join_move(c, a->channel, c->menu_linked);
            break;
        case FPVOS_ACT_CH_MODE:
            fpvos_ch_choose(c->data_dir, c->ch_mode = a->channel);
            c->move_ch = 0;
            c->place.begun = 0;
            /* an air unit that hops is told to stay where it is */
            if (c->ch_mode == FPVOS_CH_FIXED && c->menu_linked) join_move(c, c->channel, 1);
            break;
        case FPVOS_ACT_SEND:
            /* a video mode takes the decoder anew: join_menu() sees the kept one, and the video starts anew, which asks for it */
            /* and strips are asked for by join_strips_tick() */
            if (a->cmd == AR8030_CMD_VIDEO_MODE || a->cmd == AR8030_CMD_STRIPS || !c->menu_linked || !c->live_tx) break;
            pthread_mutex_lock(&c->s_mu);
            if (c->link.set_left) done = 0;
            else fpvos_link_ask_set(&c->link, a->cmd, a->data, a->len);
            pthread_mutex_unlock(&c->s_mu);
            break;
        default: break;
        }
        if (done) c->menu_have = 0;
    }
    pthread_mutex_unlock(&c->menu_mu);
}

/* Once a second */
static void join_menu_tick(join_ctx *c, int linked) {
    pthread_mutex_lock(&c->rx_mu);
    const ar8030_air_report r = fpvos_rx_osd(c->rx)->air;
    pthread_mutex_unlock(&c->rx_mu);
    pthread_mutex_lock(&c->au_mu);
    const ar8030_picture_mode seen = c->mode_seen;
    pthread_mutex_unlock(&c->au_mu);
    pthread_mutex_lock(&c->menu_mu);
    const uint8_t serial_live = r.serial_frames != c->menu_air.serial_frames;
    const uint32_t frames = r.serial_frames - c->menu_air.serial_frames, octets = r.serial_bytes - c->menu_air.serial_bytes;
    const int counting = r.serial_frames >= c->menu_air.serial_frames && r.serial_bytes >= c->menu_air.serial_bytes;
    c->menu_air = r;
    c->menu_air.serial_live = serial_live;
    c->menu_air.serial_fps = counting ? frames : 0u; /* a new link counts from zero */
    c->menu_air.serial_bps = counting ? octets : 0u;
    /* no settings report: the mode is that of the pictures coming in */
    if (linked && !r.have_settings && seen.width)
        c->menu_air.width = seen.width, c->menu_air.height = seen.height, c->menu_air.fps = seen.fps;
    c->menu_linked = linked;
    c->menu.width_default = fpvos_setting_width();
    c->menu.source_default = fpvos_setting_source();
    const fpvos_menu_world w = join_world(c);
    if (linked) c->armed_last = w.armed;
    if (linked && w.armed) c->armed_us = join_now_us();
    fpvos_menu_tick(&c->menu, &w);
    const int source = (int)c->menu.want[FPVOS_SET_SOURCE];
    char path[320]; /* DJI's UI program has the recorder: it reads this */
    if (c->session && source != FPVOS_MENU_UNSET && c->source_said != source + 1 && fpvos_run_file(path, sizeof path, TG_FPVOS_REC_SOURCE_FILE) == 0) {
        FILE *f = fopen(path, "we");
        if (f && fputc(source ? '1' : '0', f) != EOF) c->source_said = source + 1;
        if (f) (void)fclose(f);
    }
    pthread_mutex_unlock(&c->menu_mu);
}

static int join_goggles_temp(void);

/* Once a second while the camera stream is recorded: the HUD's readings for the telemetry file */
static void join_record_readings(join_ctx *c, const fpvos_hud_data *d, int linked, int sats, uint64_t now) {
    const uint64_t osd = __atomic_load_n(&c->srec_osd_us, __ATOMIC_RELAXED);
    fpvos_hud_data all = *d;
    all.goggles_temp_c = join_goggles_temp();
    pthread_mutex_lock(&c->au_mu);
    const int width = (int)c->mode_seen.width;
    pthread_mutex_unlock(&c->au_mu);
    const fpvos_srec_more more = { .linked = linked, .osd_fresh = osd && now - osd < 5000000u, .video_width = width, .sats = sats,
                                   .mcs = linked && c->rate.received >= 0 ? k_fpvos_rate[c->rate.received].mcs : -99 };
    fpvos_srec_readings(c->srec, &all, &more);
}

/* Four times a second, so that a reading is at most 250 ms old, as fpvOS holds its figures: the HUD's numbers.
 * kbps, quality and fps are those of the last whole second. */
static void join_hud_values(join_ctx *c, int linked, int kbps, int quality, int fps) {
    join_latency_take(c); /* the status line takes them after this and clears them: without it there is never a figure */
    pthread_mutex_lock(&c->au_mu);
    const float ms = c->lat.last.n ? fpvos_lat_ms(&c->lat.last, FPVOS_LAT_SUM, 50u) : -1.0f;
    ar8030_osd_figures seen;
    pthread_mutex_lock(&c->menu_mu);
    seen = ar8030_osd_read(&c->osd_screen);
    pthread_mutex_unlock(&c->menu_mu);
    pthread_mutex_unlock(&c->au_mu);
    /* the flight controller's, each group kept while it was heard in the last 3 s */
    static uint64_t heard_us[5], armed_us, rec_us;
    static fpvos_hud_sag sag;
    const uint64_t now = join_now_us();
    pthread_mutex_lock(&c->rx_mu);
    const ar8030_fc f = fpvos_rx_take_fc(c->rx);
    pthread_mutex_unlock(&c->rx_mu);
    unsigned fresh = 0u; /* heard on this link: kept while it lasts, dimmed once nothing came for 2 s */
    uint64_t newest = 0u;
    for (int i = 0; i < 5; i++) {
        if (f.heard >> i & 1u) heard_us[i] = now;
        if (!linked) heard_us[i] = 0u;
        if (heard_us[i]) fresh |= 1u << i;
        if (heard_us[i] > newest) newest = heard_us[i];
    }
    char rec[320];
    const int recording = fpvos_run_file(rec, sizeof rec, TG_FPVOS_RECORDING_FILE) == 0 && access(rec, F_OK) == 0;
    if (!recording) rec_us = 0u;
    else if (!rec_us) rec_us = now;

    fpvos_hud_data d = fpvos_hud_none();
    d.channel = c->channel, d.mhz = (int)(open8030_channel_freq_khz(c->channel) / 1000u);
    d.width_mhz = c->width ? join_mhz_on_air(c, now) : 5;
    if (rec_us) d.rec_s = (int)((now - rec_us) / 1000000u);
    if (fresh & AR8030_FC_BATT) d.pack_mv = f.pack_mv, d.cells = f.cells, d.amps_ca = f.amps_ca;
    /* what the OSD shows wins: the same figure at the same moment on both */
    if (linked && seen.volt_mv > 0) d.pack_mv = seen.volt_mv >= 5000 || d.cells <= 1 ? seen.volt_mv : seen.volt_mv * d.cells;
    if (linked && seen.amps_ca >= 0) d.amps_ca = seen.amps_ca;
    if (linked) d.rc_lq = seen.rc_lq;
    d.fc_stale = newest && now - newest >= 2000000u;
    if (linked) d.batt_alert = seen.warn;
    if (fresh & AR8030_FC_BATT && (f.batt_state == 1u || f.batt_state == 2u) && f.batt_state > d.batt_alert)
        d.batt_alert = f.batt_state;
    const float cell = d.cells > 0 ? (float)d.pack_mv / (float)d.cells : 0.0f;
    if (!linked) sag.at_us = 0u;
    else if (!d.fc_stale && cell > 2500.0f) d.sag_mv = fpvos_hud_sag_mv(&sag, cell, now);
    if (fresh & AR8030_FC_ALT) d.have_alt = 1, d.alt_m = f.alt_dm / 10;
    if (fresh & AR8030_FC_GPS) d.speed_kmh = f.speed_kmh;
    if (fresh & AR8030_FC_HOME) d.dist_m = f.dist_m;
    if (fresh & AR8030_FC_MODE) d.armed = f.armed, memcpy(d.mode, f.mode, sizeof d.mode);

    pthread_mutex_lock(&c->au_mu);
    const int seen_height = (int)c->mode_seen.height;
    pthread_mutex_unlock(&c->au_mu);

    pthread_mutex_lock(&c->menu_mu);
    c->fc_armed = !linked ? -1 : fresh & AR8030_FC_MODE ? f.armed : osd_armed(&c->osd_screen);
    if (linked) {
        d.link_pct = quality, d.kbps = kbps, d.fps = fps, d.latency_ms = ms < 0 ? -1 : (int)(ms + 0.5f);
        d.mcs = c->rate.received >= 0 ? k_fpvos_rate[c->rate.received].mcs : -99;
        d.pic_w = c->menu_air.height ? (int)c->menu_air.width : (int)c->mode_seen.width;
        d.link_kbps = c->rate.received >= 0 ? fpvos_rate_kbps(k_fpvos_rate[c->rate.received].mcs, d.width_mhz) : 0;
        d.air_temp_c = c->menu_air.temp_c;
        d.pic_h = c->menu_air.height ? c->menu_air.height : seen_height;
        if (d.pic_h == 1044 || d.pic_h == 1088) d.pic_h = 1080;
        if (fps > 0 && c->menu_air.fps) d.fps = c->menu_air.fps;
        d.low_power = c->menu_air.low_power == 1;
        const int set_mw = c->menu_air.power; /* AUTO is the level plus one */
        d.air_auto = set_mw > 1 && set_mw % 5 == 1; /* 26, 101 ... 4001 */
        const float heard_dbm = c->menu_air.dbm;
        const int live_dbm = fpvos_hud_live_dbm(set_mw ? set_mw - d.air_auto : 0,
                                                heard_dbm > 0.0f ? heard_dbm + (float)ar8030_air_scale_db(&c->menu_air) : 0.0f);
        d.air_mw = fpvos_hud_air_mw(set_mw ? set_mw - d.air_auto : 0, live_dbm, d.low_power);
        d.range_blocks = fpvos_hud_range(c->rate.received >= 0 ? k_fpvos_rate[c->rate.received].mcs : -99,
                                         d.width_mhz, set_mw, live_dbm);
        if (d.armed < 0 && c->fc_armed >= 0) d.armed = c->fc_armed; /* by its OSD */
        if (d.armed < 0 && join_world(c).armed) d.armed = 1;       /* no word from the FC: the air unit at full power */
    }
    if (d.armed != 1) armed_us = 0u;
    else if (!armed_us) armed_us = now;
    if (armed_us) d.flight_s = (int)((now - armed_us) / 1000000u);
    c->hud_data = d;
    fpvos_stats_frame *s = &c->stats_link;
    s->video_mbps = linked && kbps > 0 ? (float)kbps / 1000.0f : 0.0f;
    s->link_mbps = linked ? (float)d.link_kbps / 1000.0f : 0.0f;
    s->air_dbm = linked ? (float)c->menu_air.dbm : 0.0f;
    s->freq_mhz = linked ? (uint16_t)d.mhz : 0u;
    s->mcs = linked && d.mcs > -99 ? (int8_t)(d.mcs + 2) : -1;
    s->bw = !linked ? -1 : d.width_mhz == 5 ? 2 : d.width_mhz == 10 ? 3 : d.width_mhz == 20 ? 4 : d.width_mhz == 40 ? 5 : -1;
    s->dist_m = linked ? d.dist_m : -1;
    pthread_mutex_unlock(&c->menu_mu);
    if (fpvos_srec_active(c->srec)) /* the recording's telemetry track keeps what changed */
        join_record_readings(c, &d, linked, fresh & AR8030_FC_GPS ? f.sats : -1, now);
}

/* The goggles' battery, percent charged, from the last report dji_sys wrote to the system log. -1: not known. */
static int join_goggles_battery(void) {
    static char buf[256 * 1024 + 1];
    FILE *f = fopen(TG_PATH_BLACKBOX_LOG, "re");
    if (!f) return -1;
    size_t got = 0;
    if (fseek(f, 0, SEEK_END) == 0) {
        const long n = ftell(f), take = n > (long)sizeof buf - 1 ? (long)sizeof buf - 1 : n;
        if (take > 0 && fseek(f, n - take, SEEK_SET) == 0) got = fread(buf, 1, (size_t)take, f);
    }
    fclose(f);
    for (size_t i = 0; i < got; i++)
        if (!buf[i]) buf[i] = ' ';
    while (got && buf[got - 1] != '\n') got--; /* not a line that is still being written */
    buf[got] = 0;
    const char *last = NULL;
    for (const char *q = strstr(buf, "real_soc:"); q; q = strstr(q + 1, "real_soc:")) last = q;
    int v = 0;
    return last && sscanf(last, "real_soc:%d", &v) == 1 && v >= 0 && v <= 100 ? v : -1;
}

/* The goggles' temperature, degrees C: the hottest of their processor chip's sensors (thousandths there). */
static int join_goggles_temp(void) {
    int hottest = AR8030_NO_TEMP;
    for (int i = 0; i < 5; i++) {
        char path[128];
        snprintf(path, sizeof path, TG_FPVOS_SOC_TEMP_PATH, i);
        FILE *f = fopen(path, "re");
        if (!f) continue;
        int v = 0;
        if (fscanf(f, "%d", &v) == 1 && v > -40000 && v < 150000 && (hottest == AR8030_NO_TEMP || v / 1000 > hottest)) hottest = v / 1000;
        fclose(f);
    }
    return hottest;
}

/* Every 10 s into the log: what this process and the whole system use, and how hot the goggles are */
static void join_print_load(uint64_t now) {
    static uint64_t at, cpu_at;
    if (at && now - at < 10000000u) return;
    struct rusage u;
    struct sysinfo s;
    if (getrusage(RUSAGE_SELF, &u) != 0 || sysinfo(&s) != 0) return;
    const uint64_t cpu = (uint64_t)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000000u + (uint64_t)(u.ru_utime.tv_usec + u.ru_stime.tv_usec);
    const int temp = join_goggles_temp();
    if (at)
        printf("join: load: this process %u%% of one core, system load %.2f, goggles %d C\n",
               (unsigned)((cpu - cpu_at) * 100u / (now - at)), (double)s.loads[0] / 65536.0, temp == AR8030_NO_TEMP ? -1 : temp);
    at = now, cpu_at = cpu;
}

/* Room left on the recordings' card, MB; -1: no card. */
static int join_card_room(void) {
    struct statvfs v;
    if (access(TG_FPVOS_CARD_MOUNT, F_OK) != 0 || statvfs(TG_FPVOS_CARD_MOUNT, &v) != 0) return -1;
    return (int)((uint64_t)v.f_bavail * v.f_frsize / (1024u * 1024u));
}

/* The clock runs in the chosen time zone; none chosen: the goggles' own */
static void join_zone(int zone) {
    static int applied = -1;
    if (zone == applied || zone >= fpvos_zone_count) return;
    applied = zone;
    if (zone >= 0) setenv("TZ", fpvos_zones[zone].posix, 1);
    else unsetenv("TZ");
    tzset();
}

/* The clock as the setting writes it: 1, 2 only with no picture, 3, 4 always; the odd ones in twelve hours */
static void join_clock(int mode, int idle, char *out, size_t cap) {
    out[0] = 0;
    if (mode < 1 || mode > 4 || (mode < 3 && !idle)) return;
    const time_t now = time(NULL);
    struct tm t;
    if (!localtime_r(&now, &t)) return;
    if (mode & 1) snprintf(out, cap, "%d:%02d %s", t.tm_hour % 12 ? t.tm_hour % 12 : 12, t.tm_min, t.tm_hour < 12 ? "AM" : "PM");
    else snprintf(out, cap, "%02d:%02d", t.tm_hour, t.tm_min);
}

/* Debug: processor and memory in use, and the pictures a second */
static void join_stats(int fps, char *out, size_t cap) {
    static unsigned long long was_busy, was_all;
    unsigned long long n[8] = { 0 }, all = 0;
    FILE *f = fopen("/proc/stat", "re");
    int cpu = -1;
    if (f) {
        if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &n[0], &n[1], &n[2], &n[3], &n[4], &n[5], &n[6], &n[7]) >= 4) {
            for (int i = 0; i < 8; i++) all += n[i];
            const unsigned long long busy = all - n[3] - n[4]; /* all but idle and waiting for the disk */
            if (was_all && all > was_all && busy >= was_busy) cpu = (int)((busy - was_busy) * 100u / (all - was_all));
            was_busy = busy, was_all = all;
        }
        fclose(f);
    }
    long total = 0, available = 0;
    f = fopen("/proc/meminfo", "re");
    if (f) {
        char line[96];
        while (fgets(line, sizeof line, f)) {
            (void)sscanf(line, "MemTotal: %ld", &total);
            (void)sscanf(line, "MemAvailable: %ld", &available);
        }
        fclose(f);
    }
    int at = 0;
    if (cpu >= 0) at = snprintf(out, cap, "CPU %d%%   ", cpu);
    else out[0] = 0;
    if (total > 0 && at >= 0 && (size_t)at < cap) at += snprintf(out + at, cap - (size_t)at, "MEM %ld/%ld MB   ", (total - available) / 1024, total / 1024);
    if (fps >= 0 && at >= 0 && (size_t)at < cap) snprintf(out + at, cap - (size_t)at, "%d FPS", fps);
}

/*
 * What is on the screen layer: the panels (which the Dynamic HUD moves) under everything else (fpvos_layers.h).
 * The HUD thread draws into the buffers that are not shown and then swaps; the mover only puts the shown ones
 * together again, at other offsets, FPVOS_MOTION_STEP_US apart, so that the panels move smoothly however long a
 * drawing takes.
 */
typedef struct {
    pthread_mutex_t mu; /* guards all but the back buffers, and the calls to the screen layer */
    join_ctx *c;
    uint32_t *out;                /* as handed to the screen layer */
    uint32_t *fixed[2], *pan[2];  /* [front] is shown */
    fpvos_ink ink[2];             /* of fixed[] */
    fpvos_panels panels[2];
    int front;
    fpvos_composed composed;
    fpvos_motion motion;
    float scale;  /* the Dynamic HUD's, 0: the panels stay */
    int live;     /* out is the panels and fixed alone: they may be moved */
    int ox, oy;
    int done;     /* __atomic */
    unsigned moves;
    uint64_t move_us; /* spent moving, since last logged */
} join_screen;

static void *join_screen_mover(void *ctx) {
    join_screen *s = (join_screen *)ctx;
    join_ctx *c = s->c;
    uint64_t next = join_now_us();
    while (!__atomic_load_n(&s->done, __ATOMIC_ACQUIRE)) {
        /* even steps, whatever the last one took */
        next += FPVOS_MOTION_STEP_US;
        const uint64_t at = join_now_us();
        if (next <= at) next = at + FPVOS_MOTION_STEP_US;
        usleep((useconds_t)(next - at));
        if (!__atomic_load_n(&c->motion_on, __ATOMIC_RELAXED)) continue;
        pthread_mutex_lock(&c->motion_mu);
        fpvos_motion_in in = c->motion_in;
        pthread_mutex_unlock(&c->motion_mu);
        pthread_mutex_lock(&s->mu);
        if (s->live && s->scale > 0.0f) {
            const uint64_t now = join_now_us(), last = __atomic_load_n(&c->last_video_us, __ATOMIC_RELAXED);
            if (!last || (now > last && now - last > 400000u)) in.cam_us = in.fc_us = 0u; /* no link: back to the middle */
            int ox, oy;
            fpvos_motion_step(&s->motion, &in, s->scale, now, &ox, &oy);
            if (ox != s->ox || oy != s->oy) {
                fpvos_ink dirty;
                s->ox = ox, s->oy = oy;
                fpvos_compose(&s->composed, s->out, &s->panels[s->front], s->fixed[s->front], &s->ink[s->front], ox, oy, 0, &dirty);
                (void)fpvos_video_overlay_show_dirty(c->vout, s->out, &dirty);
                s->moves++, s->move_us += join_now_us() - now;
            }
        }
        pthread_mutex_unlock(&s->mu);
    }
    return NULL;
}

static join_screen *join_screen_new(join_ctx *c) {
    const size_t bytes = (size_t)FPVOS_HUD_W * FPVOS_HUD_H * 4u;
    join_screen *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->c = c;
    s->out = calloc(1, bytes);
    for (int i = 0; i < 2; i++) s->fixed[i] = calloc(1, bytes), s->pan[i] = calloc(1, (size_t)FPVOS_PAN_STRIDE * FPVOS_HUD_H * 4u);
    if (!s->out || !s->fixed[0] || !s->fixed[1] || !s->pan[0] || !s->pan[1]) return NULL; /* goes with the process */
    pthread_mutex_init(&s->mu, NULL);
    return s;
}

static void join_screen_free(join_screen *s) {
    if (!s) return;
    pthread_mutex_destroy(&s->mu);
    free(s->out);
    for (int i = 0; i < 2; i++) free(s->fixed[i]), free(s->pan[i]);
    free(s);
}

/* The HUD and its menu: reads the buttons, and draws the layer over the video when something changed, ten times a second
 * at most. DJI's UI is invisible but for while it is in use: its quick bar (down: record, defog, brightness), menu or a
 * popup. Then the HUD makes way for it, the OSD stays, and the buttons are DJI's. */
static void *join_hud_worker(void *ctx) {
    join_ctx *c = (join_ctx *)ctx;
    static const char *const dev[2] = { "/dev/input/" TG_KEY_OK_DEV, "/dev/input/" TG_KEY_UP_DEV };
    struct pollfd fd[2];
    for (int i = 0; i < 2; i++) fd[i] = (struct pollfd){ .fd = open(dev[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC), .events = POLLIN };
    if (fd[0].fd < 0 || fd[1].fd < 0) printf("join: hud: the buttons cannot be read: no menu\n");
    const int keys_ok = fd[0].fd >= 0 && fd[1].fd >= 0;
    int clock_logged = 0;
    char busy[320];
    snprintf(busy, sizeof busy, "%s/%s", fpvos_run_root(), TG_FILE_UI_BUSY);
    const size_t bytes = (size_t)FPVOS_HUD_W * FPVOS_HUD_H * 4u;
    int picture_pct = 100;  /* Picture Size: the HUD shrinks with the video, once the new one is there */
    uint32_t *small = NULL; /* for that */
    uint64_t apply_seen = 0u, applied_at = 0u; /* the video starting anew that is shown, and when its first picture came */
    int applying = 0;
    /* what is shown, and all but the menu as last drawn: a key press only draws the menu over that, without waiting
     * for the HUD */
    join_screen *sc = join_screen_new(c);
    pthread_t mover;
    const int moving_thr = sc && pthread_create(&mover, NULL, join_screen_mover, sc) == 0;
    uint32_t *const px = sc ? sc->out : NULL;
    int shown_small = 0; /* the screen layer was last given another picture than px */
    unsigned draws = 0u, shows = 0u;
    uint64_t draw_us = 0u, draw_max = 0u, show_us = 0u, said_at = 0u;
    uint64_t frame_us = JOIN_HUD_FRAME_US; /* between drawings for changed figures: by how long the last one took */
    /* what the last picture was drawn from; compared as bytes */
    static struct { fpvos_menu menu; fpvos_hud_data data; ar8030_air_report air; int linked, can_send, binding, armed, channel, dji, searching; unsigned veil, dim; uint32_t osd_seq; char clock[12], stats[80]; int bound, bind_s, bind_state; uint32_t peer; } was, is, hud_is;
    memset(&was, 0, sizeof was);
    static fpvos_menu was_menu; /* as last shown */
    int stats_up = 0;
    int drawn = 0, bar_busy = 0, move_us = 0; /* move_us: the HUD wants drawing again this soon, changed or not */
    uint64_t drawn_at = 0u, linked_at = 0u, temp_at = 0u, bar_until = 0u;
    static ar8030_osd_screen osd;
    fpvos_beep_state beeps;
    memset(&beeps, 0, sizeof beeps);
    int tune = !getenv("FPVOS_RESTARTED"); /* not again when the receiver starts anew within a session */
    char path[320];
    if (fpvos_run_file(path, sizeof path, TG_FPVOS_NO_BUZZER_FILE) == 0) c->no_buzzer = access(path, F_OK) == 0;
    int temp = AR8030_NO_TEMP, pct = -1, room = -1;
    char stats[80] = "";
    char rec_why[16] = ""; /* why a recording went off, shown for 5 s */
    uint64_t rec_why_us = 0u;
    int was_bind = FPVOS_BIND_IDLE;
    uint64_t lock_us = 0u, locked_us = 0u; /* the pairing figure's clocks */
    uint64_t stats_at = 0u;
    uint64_t picture_at = 0u; /* when the picture now showing began; 0: none is */
    while (sc && !__atomic_load_n(&c->hud_done, __ATOMIC_ACQUIRE)) {
        int wait_ms = 100;
        if (g_stop) c->halt = 1; /* also while nothing comes from the radio */
        if (move_us && move_us < 100000) { /* from the last drawing, so its own time is not waited twice */
            const int64_t left = (int64_t)(drawn_at + (uint64_t)move_us) - (int64_t)join_now_us();
            wait_ms = left > 0 ? (int)(left / 1000) : 0;
        }
        if ((applying || applied_at) && wait_ms > 33) wait_ms = 33;
        if (poll(fd, 2, wait_ms) < 0) usleep(100000);
        const int ui_busy = access(busy, F_OK) == 0;
        const uint64_t now = join_now_us();
        if (!temp_at || now - temp_at >= 5000000u) pct = join_goggles_battery(), temp = join_goggles_temp(), room = join_card_room(), temp_at = now;
        pthread_mutex_lock(&c->menu_mu);
        c->free_mb = room;
        const fpvos_menu_world w = join_world(c);
        for (int i = 0; i < 2; i++) {
            struct input_event e;
            while (fd[i].fd >= 0 && read(fd[i].fd, &e, sizeof e) == (ssize_t)sizeof e) {
                if (!keys_ok || e.type != EV_KEY || (e.value != 1 && e.value != 2)) continue;
                if (ui_busy || bar_until) { /* the buttons are DJI's */
                    if (bar_until) bar_until = e.code == TG_KEY_BACK_CODE && !ui_busy ? 0u : now + JOIN_BAR_US;
                    continue;
                }
                if (e.code == TG_KEY_DOWN_CODE && e.value == 1 && c->menu.stage == FPVOS_MENU_CLOSED) {
                    bar_until = now + JOIN_BAR_US; /* it has gone to DJI's UI too: show its quick bar */
                    bar_busy = 0;
                    continue;
                }
                const int k = e.code == TG_KEY_UP_CODE ? FPVOS_KEY_UP : e.code == TG_KEY_DOWN_CODE ? FPVOS_KEY_DOWN
                            : e.code == TG_KEY_LEFT_CODE ? FPVOS_KEY_LEFT : e.code == TG_KEY_RIGHT_CODE ? FPVOS_KEY_RIGHT
                            : e.code == TG_KEY_OK_CODE && e.value == 1 ? FPVOS_KEY_OK
                            : e.code == TG_KEY_BACK_CODE && e.value == 1 ? FPVOS_KEY_BACK : -1;
                if (k < 0) continue;
                if (k == FPVOS_KEY_BACK && c->menu.stage == FPVOS_MENU_CLOSED && !w.armed) { /* BACK with no menu: end the session */
                    printf("join: hud: BACK: leaving\n");
                    c->end = FPVOS_END_STOPPED;
                    g_stop = 1;
                    continue;
                }
                fpvos_menu_key(&c->menu, &w, k);
                if (c->menu.want[FPVOS_SET_ALERT_KEY] == 1) fpvos_osd_link_beep(&c->osd, FPVOS_TONE_CLICK);
            }
        }
        if (ui_busy && bar_until) bar_busy = 1;
        if (!ui_busy && (bar_busy || now >= bar_until)) bar_until = 0u, bar_busy = 0; /* closed, or never opened */
        const int dji = ui_busy || bar_until;
        if (dji) fpvos_menu_close(&c->menu, &w);
        memset(&is, 0, sizeof is);
        memcpy(&is.menu, &c->menu, sizeof is.menu);
        memcpy(&is.data, &c->hud_data, sizeof is.data);
        is.data.goggles_temp_c = temp;
        is.data.goggles_pct = pct;
        /* fpvOS: red too when the pictures stop; one must have come on this link first */
        const uint64_t last = __atomic_load_n(&c->last_video_us, __ATOMIC_RELAXED);
        if (!w.linked) linked_at = 0u;
        else if (!linked_at) linked_at = now;
        is.data.frozen = linked_at && last >= linked_at && now > last && now - last > 400000u;
        memcpy(&is.air, &c->menu_air, sizeof is.air);
        /* the video starts anew: the last picture stays, dimmed, until the first new one, which then comes out of the dark */
        const uint64_t asked = __atomic_load_n(&c->again_us, __ATOMIC_RELAXED);
        if (asked != apply_seen) apply_seen = asked, applying = picture_at != 0u, applied_at = 0u;
        if (applying && !__atomic_load_n(&c->again, __ATOMIC_ACQUIRE)) {
            uint32_t decoded = 0u;
            fpvos_video_stats(c->vout, &decoded, NULL, NULL, NULL);
            if (decoded != __atomic_load_n(&c->again_from, __ATOMIC_RELAXED)) applying = 0, applied_at = now;
        }
        if (applying && now > asked && now - asked > JOIN_APPLY_MAX_US) applying = 0, applied_at = now;
        is.dim = fpvos_apply_dim(applying, asked, applied_at, now);
        if (!is.dim && !applying) applied_at = 0u;
        if (applying) is.data.frozen = 0;
        const int pct = __atomic_load_n(&c->picture, __ATOMIC_RELAXED), size_now = pct > 0 && pct < 100 ? pct : 100;
        const int resized = !applying && size_now != picture_pct;
        if (resized) picture_pct = size_now;
        if (picture_pct < 100 && !small && !(small = malloc(bytes))) picture_pct = 100;
        const int shrunk = picture_pct < 100;
        /* with no picture the idle screen covers the video layer, or "LAST PICTURE" keeps what it holds */
        const int picture = applying || (last && (is.menu.want[FPVOS_SET_NO_SIGNAL] == 1 || now < last || now - last < JOIN_NO_PICTURE_US));
        if (!picture) picture_at = 0u;
        else if (!picture_at) picture_at = now;
        const uint64_t shown = picture ? now - picture_at : 0u;
        is.veil = !picture ? 255u : shown < JOIN_FADE_US ? (unsigned)(255u - 255u * shown / JOIN_FADE_US) : 0u;
        is.searching = w.searching;
        /* the pairing window and its result, as kestrel-gnd shows them */
        is.bind_s = w.bind_s, is.bind_state = w.bind_state;
        is.bound = w.bind_state == FPVOS_BIND_OK;
        is.peer = is.bound ? c->ap_peer : 0u;
        const int32_t *on = c->menu.want;
        is.data.pack_volts = on[FPVOS_SET_VOLTS] == 1;
        is.data.debug = on[FPVOS_SET_DEBUG] == 1;
        cpu_account_run(is.data.debug);
        if (is.data.debug && !clock_logged) fpvos_panel_clock_log(), clock_logged = 1;
        is.data.menu_awake = is.menu.stage != FPVOS_MENU_CLOSED;
        is.data.menu = (uint8_t)(is.menu.stage == FPVOS_MENU_CLOSED ? FPVOS_HUD_MENU_SHUT
                                 : is.menu.stage == FPVOS_MENU_PICK ? FPVOS_HUD_MENU_PICKING : FPVOS_HUD_MENU_UNFOLDED);
        is.data.menu_side = (uint8_t)is.menu.side;
        is.data.camera_off = w.linked && c->menu_air.camera_off == 1;
        is.data.rec_stream = fpvos_srec_active(c->srec);
        is.data.quiet_alert = !(on[FPVOS_SET_ALERT_AIR] & 2);
        is.data.quiet_rec = !(on[FPVOS_SET_ALERT_REC] & 2);
        is.data.quiet_edge = !on[FPVOS_SET_ALERT_LINK];
        join_zone(on[FPVOS_SET_ZONE] < 0 ? -1 : (int)on[FPVOS_SET_ZONE]);
        join_clock((int)on[FPVOS_SET_CLOCK], is.veil == 255u, is.clock, sizeof is.clock);
        if (on[FPVOS_SET_DEBUG] != 1) stats[0] = 0, stats_at = 0u;
        else if (!stats_at || now - stats_at >= 1000000u) join_stats(is.data.fps, stats, sizeof stats), stats_at = now;
        memcpy(is.stats, stats, sizeof is.stats);
        const fpvos_beep_on allow = { .air_batt = on[FPVOS_SET_ALERT_AIR] & 1, .goggles_batt = on[FPVOS_SET_ALERT_GOGGLES] == 1,
                                      .recording = on[FPVOS_SET_ALERT_REC] & 1, .keys = on[FPVOS_SET_ALERT_KEY] == 1,
                                      .pairing = on[FPVOS_SET_ALERT_PAIR] == 1, .startup = on[FPVOS_SET_ALERT_START] == 1 };
        const fpvos_beep_in heard = { .recording = is.data.rec_s >= 0, .binding = w.binding || (is.bound && !w.linked), .linked = w.linked,
                                      .air_batt = w.linked && !is.data.fc_stale ? is.data.batt_alert : 0, .goggles_pct = pct };
        int tones[4];
        const int due = fpvos_beep_step(&beeps, &allow, &heard, now, tones);
        if (tune && allow.startup) fpvos_osd_link_beep(&c->osd, FPVOS_TONE_STARTUP);
        tune = 0;
        if (w.bind_state == FPVOS_BIND_FAILED && was_bind != FPVOS_BIND_FAILED && allow.pairing) fpvos_osd_link_beep(&c->osd, FPVOS_TONE_FAIL);
        was_bind = w.bind_state;
        for (int i = 0; i < due; i++) fpvos_osd_link_beep(&c->osd, tones[i]);
        if (fpvos_run_file(path, sizeof path, TG_FPVOS_REC_FAILED_FILE) == 0 && unlink(path) == 0) {
            /* the camera stream's recorder says why; DJI's own recorder does not */
            const char *why = fpvos_srec_take_failure(c->srec);
            snprintf(rec_why, sizeof rec_why, "%s", why ? why : "REC FAILED");
            rec_why_us = now;
            if (allow.recording) fpvos_osd_link_beep(&c->osd, FPVOS_TONE_FAIL);
        }
        if (rec_why[0] && (now - rec_why_us >= 5000000u || is.data.rec_s >= 0)) rec_why[0] = 0;
        memcpy(is.data.rec_why, rec_why, sizeof is.data.rec_why); /* drawn from the next round at the latest */
        memcpy(&osd, &c->osd_screen, sizeof osd);
        is.osd_seq = c->osd_seq, is.dji = dji;
        is.linked = w.linked, is.can_send = w.can_send, is.binding = w.binding, is.armed = w.armed | w.bind_armed << 1, is.channel = w.channel;
        pthread_mutex_unlock(&c->menu_mu);
        const int open = is.menu.stage != FPVOS_MENU_CLOSED;
        fpvos_video_claim_keys(c->vout, dji || !keys_ok ? FPVOS_KEYS_NONE : open ? FPVOS_KEYS_MENU : FPVOS_KEYS_OK);
        fpvos_video_show_ui(c->vout, dji ? FPVOS_UI_SHOWN : FPVOS_UI_UNSEEN);
        /* fpvOS's Stats screen, in place of the HUD and the menu, which stay as they are under it */
        if (is.menu.stats_open && !dji) {
            static fpvos_stats_view view, figures;
            static uint64_t built_at, figures_at;
            static int drawn_boxed;
            static int window = -1, drawn_theme = -1;
            const int theme = (int)is.menu.want[FPVOS_SET_THEME], w_i = is.menu.stats_window;
            join_latency_take(c);
            int fresh = 0;
            if (window != w_i || !stats_up || now - built_at >= fpvos_stats_period_us(w_i)) {
                pthread_mutex_lock(&join_history_mu);
                fpvos_stats_build(&join_history, join_now_us(), fpvos_stats_window_s(w_i),
                                  is.air.fps ? 1000.0f / (float)is.air.fps : 0.0f, &view);
                pthread_mutex_unlock(&join_history_mu);
                double cam, cam_s, scr, scr_s;
                fpvos_video_rates(c->vout, &cam, &cam_s, &scr, &scr_s);
                view.screen_w = 1920, view.screen_h = 1080, view.screen_mode_hz = 60;
                view.screen_hz = (float)scr, view.refresh_ms = scr > 0 ? (float)(1000.0 / scr) : 1000.0f / 60.0f;
                view.vrx_temp_c = temp == AR8030_NO_TEMP ? -1 : temp;
                view.vtx_temp_c = is.air.temp_c == AR8030_NO_TEMP ? -1 : is.air.temp_c;
                view.video_h = is.data.pic_h;
                if (window != w_i || !stats_up || now - figures_at >= 500000u) figures = view, figures_at = now;
                built_at = now, window = w_i, fresh = 1;
            }
            move_us = 100000;
            /* the live picture's box (fpvos_stats_page): 208 x 117 at 464, 10 of its 680 x 383 */
            const int boxed = fpvos_video_slot(c->vout, 1, 1310, 28);
            if (!fresh && theme == drawn_theme && boxed == drawn_boxed) continue;
            drawn_boxed = boxed;
            pthread_mutex_lock(&sc->mu);
            sc->live = 0; /* from here the mover keeps off px */
            fpvos_ink_full(&sc->composed.ink);
            fpvos_ink_full(&sc->composed.panels);
            pthread_mutex_unlock(&sc->mu);
            fpvos_stats_page(c->hud, px, theme, &view, &figures, fpvos_stats_window_s(w_i));
            if (!boxed) /* no engine: a dark box, not a corner of the picture */
                fpvos_hud_box(px, 1310, 28, 1310 + FPVOS_SLOT_W, 28 + FPVOS_SLOT_H, 0x0f111au, 1.0f);
            pthread_mutex_lock(&sc->mu);
            (void)fpvos_video_overlay_show(c->vout, px); /* the whole panel at any Picture Size, as the box's place */
            pthread_mutex_unlock(&sc->mu);
            shown_small = 0;
            drawn_theme = theme, drawn_at = now, stats_up = 1;
            continue;
        }
        if (stats_up) (void)fpvos_video_slot(c->vout, 0, 0, 0), drawn = 0, stats_up = 0, move_us = 0; /* everything again */
        const int moving = move_us && now - drawn_at >= (uint64_t)move_us;
        /* the HUD: everything but where the menu's cursor is */
        memcpy(&hud_is, &is, sizeof hud_is);
        memset(&hud_is.menu, 0, sizeof hud_is.menu);
        memcpy(hud_is.menu.want, is.menu.want, sizeof hud_is.menu.want);
        const int urgent = !drawn || resized || is.dim != was.dim || is.dji != was.dji || is.data.menu != was.data.menu || is.data.menu_side != was.data.menu_side ||
                           memcmp(hud_is.menu.want, was.menu.want, sizeof was.menu.want);
        const int redraw = urgent || moving || (now - drawn_at >= frame_us && memcmp(&hud_is, &was, sizeof was));
        if (!redraw && !memcmp(&is.menu, &was_menu, sizeof was_menu)) continue;
        memcpy(&was_menu, &is.menu, sizeof was_menu);
        const uint64_t began = join_now_us();
        fpvos_menu_world world = w; /* with our copy of the report, not the one the control thread writes */
        world.air = &is.air;
        const int theme = (int)is.menu.want[FPVOS_SET_THEME];
        if (redraw) {
        memcpy(&was, &hud_is, sizeof was);
        move_us = 0;
        const int hud = is.menu.want[FPVOS_SET_HUD] && !dji;
    is.data.style = is.menu.want[FPVOS_SET_HUD] >= 2 ? (uint8_t)(is.menu.want[FPVOS_SET_HUD] - 1) : 0;
        fpvos_hud_place(c->hud, (int)is.menu.want[FPVOS_SET_HUD_UP], (int)is.menu.want[FPVOS_SET_HUD_INSET], (int)is.menu.want[FPVOS_SET_HUD_SCALE]);
        is.data.menu_only = !hud;
        /* the panels kept apart, except where something goes behind them or the picture is shrunk */
        const int layered = !dji && !shrunk && !is.veil && !is.dim;
        const int back = sc->front ^ 1;
        uint32_t *const draw = sc->fixed[back];
        fpvos_ink_clear(draw, &sc->ink[back]);
        fpvos_hud_layered(c->hud, layered && is.menu.want[FPVOS_SET_DYNAMIC] ? 2 : layered);
        if (!dji) move_us = fpvos_hud_draw(c->hud, draw, &is.data, theme, now); /* HUD off: the menu's side names */
        if (is.menu.want[FPVOS_SET_OSD] && w.linked) fpvos_hud_osd(hud ? c->hud : NULL, c->hud, is.menu.want[FPVOS_SET_OSD], draw, &osd);
        if (is.dim && !is.veil) fpvos_hud_dim(c->hud, draw, theme, is.dim, applying && !dji ? "Applying..." : "");
        if (is.veil && !dji) {
            char number[16] = "";
            if (is.searching) snprintf(number, sizeof number, "CH %d", is.searching);
            const int side = is.menu.stage == FPVOS_MENU_BROWSE || is.menu.stage == FPVOS_MENU_EDIT ? is.menu.side : -1;
            const int ready = !is.binding && !is.searching && !is.linked; /* as fpvOS: "HD Ready" waits for the link */
            const char *head = is.searching ? "Searching " : ready ? "HD " : "", *tail = is.searching ? number : ready ? "Ready" : "";
            if (is.binding || is.bind_state > FPVOS_BIND_RUNNING) head = "", tail = ""; /* the pairing figure says it */
            fpvos_hud_backdrop(c->hud, draw, theme, is.veil, side, head, tail);
        }
        if (is.veil && is.veil < 255u && (!move_us || move_us > 33000)) move_us = 33000; /* the fade */
        /* pairing, and its result: fpvOS's figure, over the idle screen or the picture */
        const int unfound = is.bind_state == FPVOS_BIND_FAILED;
        if ((is.binding || is.bound || unfound) && !dji) {
            char head[24] = "BOUND", sub[80] = "Push the bind button on the air unit";
            if (unfound) snprintf(head, sizeof head, "NO AIR UNIT FOUND");
            else if (is.binding) {
                snprintf(head, sizeof head, "BINDING   %ds", is.bind_s);
                snprintf(sub, sizeof sub, "Push the bind button on the air unit  -  bind again to cancel");
            }
            if (!lock_us) lock_us = now;
            if (!is.bound) locked_us = 0u;
            else if (!locked_us) locked_us = now;
            if (is.bound) {
                if (is.peer) snprintf(sub, sizeof sub, "%02X:%02X:%02X:%02X   saved", (unsigned)(is.peer >> 24),
                                      (unsigned)(is.peer >> 16 & 255u), (unsigned)(is.peer >> 8 & 255u), (unsigned)(is.peer & 255u));
                else snprintf(sub, sizeof sub, "saved");
            }
            fpvos_hud_lock(c->hud, draw, theme, (float)(now - lock_us) / 1e6f, locked_us ? (float)(now - locked_us) / 1e6f : -1.0f,
                           head, sub);
            if (!move_us || move_us > 33000) move_us = 33000;
        } else lock_us = locked_us = 0u;
        if (is.menu.want[FPVOS_SET_CROSSHAIR] == 1 && !dji && !is.veil) fpvos_hud_crosshair(draw);
        if (!dji) fpvos_hud_corner(c->hud, draw, theme, is.clock, is.stats);
        fpvos_ink_scan(&sc->ink[back], draw);
        if (layered) fpvos_hud_panels(c->hud, sc->pan[back], &sc->panels[back]);
        else memset(&sc->panels[back], 0, sizeof sc->panels[back]);
        drawn_at = now;
        const uint64_t took = join_now_us() - began;
        draws++, draw_us += took;
        if (took > draw_max) draw_max = took;
        frame_us = took * 5u / 2u;
        if (frame_us < JOIN_HUD_FRAME_US) frame_us = JOIN_HUD_FRAME_US;
        if (frame_us > JOIN_HUD_SLOW_US) frame_us = JOIN_HUD_SLOW_US;
        }
        const uint64_t composing = join_now_us();
        const float scale = 0.5f * (float)(is.menu.want[FPVOS_SET_DYNAMIC] == 3 ? 6 : is.menu.want[FPVOS_SET_DYNAMIC]);
        __atomic_store_n(&c->motion_on, scale > 0.0f, __ATOMIC_RELAXED);
        __atomic_store_n(&c->motion_cam, is.air.features & AR8030_FEAT_CAM_IMU ? (is.air.angle ? 2 : 1) : 0, __ATOMIC_RELAXED);
        pthread_mutex_lock(&sc->mu);
        if (redraw) sc->front ^= 1;
        /* the panels stay in the middle under a menu, and in a shrunk picture: the mover does not shrink */
        const int still = is.menu.stage != FPVOS_MENU_CLOSED || dji || scale <= 0.0f || shrunk || is.dim ||
                          !(sc->panels[sc->front].on[0] || sc->panels[sc->front].on[1]);
        sc->scale = scale;
        if (still) sc->ox = sc->oy = 0, memset(&sc->motion, 0, sizeof sc->motion);
        fpvos_ink dirty;
        fpvos_compose(&sc->composed, px, &sc->panels[sc->front], sc->fixed[sc->front], &sc->ink[sc->front], sc->ox, sc->oy, 1, &dirty);
        sc->live = !still;
        if (!dji && is.menu.stage != FPVOS_MENU_CLOSED) {
            fpvos_hud_menu(c->hud, px, &is.menu, &world, theme);
            fpvos_ink_scan(&sc->composed.ink, px);
            fpvos_ink_or(&dirty, &sc->composed.ink);
        }
        int gave;
        if (shrunk) {
            fpvos_picture_shrink(small, px, FPVOS_HUD_W, FPVOS_HUD_H, picture_pct);
            gave = fpvos_video_overlay_show(c->vout, small);
            shown_small = 1;
        } else {
            gave = shown_small ? fpvos_video_overlay_show(c->vout, px) : fpvos_video_overlay_show_dirty(c->vout, px, &dirty);
            shown_small = 0;
        }
        const unsigned moves = sc->moves;
        const uint64_t moved_us = sc->move_us;
        const int say = !said_at || now - said_at >= 10000000u;
        if (say) sc->moves = 0u, sc->move_us = 0u;
        pthread_mutex_unlock(&sc->mu);
        shows++, show_us += join_now_us() - composing;
        if (gave != 0 && !drawn) {
            printf("join: hud: the screen layer takes no picture\n");
            __atomic_store_n(&c->hud_on, 0, __ATOMIC_RELEASE);
            fpvos_video_show_ui(c->vout, FPVOS_UI_SHOWN);
            break;
        }
        drawn = 1;
        if (say) {
            pthread_mutex_lock(&c->motion_mu);
            const unsigned cam_n = c->motion_in.cam_n, fc_n = c->motion_in.fc_n;
            pthread_mutex_unlock(&c->motion_mu);
            printf("join: hud: drawn %u times, %u ms each (%u at most); shown %u times, %u ms each", draws,
                   (unsigned)(draws ? draw_us / draws / 1000u : 0u), (unsigned)(draw_max / 1000u), shows,
                   (unsigned)(shows ? show_us / shows / 1000u : 0u));
            if (scale > 0.0f)
                printf("; panels moved %u times, %u ms each; IMU messages: camera %u, flight controller %u", moves,
                       (unsigned)(moves ? moved_us / moves / 1000u : 0u), cam_n, fc_n);
            pthread_mutex_lock(&c->rx_mu); /* a new link has a new receiver */
            if (c->rx) {
                const ar8030_osd_parser *o = fpvos_rx_osd(c->rx);
                printf("; OSD screens %u, damaged %u, other damaged messages %u", (unsigned)o->screen.count, (unsigned)o->bad_screens,
                       (unsigned)o->bad_other);
            }
            pthread_mutex_unlock(&c->rx_mu);
            printf("\n");
            draws = shows = 0u, draw_us = draw_max = show_us = 0u, said_at = now;
        }
    }
    fpvos_video_claim_keys(c->vout, FPVOS_KEYS_NONE);
    if (moving_thr) {
        __atomic_store_n(&sc->done, 1, __ATOMIC_RELEASE);
        pthread_join(mover, NULL);
    }
    join_screen_free(sc);
    free(small);
    for (int i = 0; i < 2; i++)
        if (fd[i].fd >= 0) close(fd[i].fd);
    return NULL;
}

/* A session's HUD, if its fonts and the screen layer are there. Returns 1 when its thread runs. */
static int join_hud_start(join_ctx *c, pthread_t *thr) {
    char dir[384];
    const char *off = getenv("FPVOS_HUD");
    if (!c->session || !c->vout || (off && !strcmp(off, "0"))) return 0;
    if (fpvos_asset_dir("hud_small.tgf", dir, sizeof dir) != 0 || !(c->hud = fpvos_hud_open(dir))) {
        printf("join: hud: no fonts: no HUD\n");
        return 0;
    }
    /* the panels' spots as the card's file has them (fpvOS's "canopy_<side>_<spot>: <field>" lines) */
    FILE *lf = fopen(TG_FPVOS_HUD_LAYOUT_FILE, "r");
    if (lf) {
        char text[2048];
        text[fread(text, 1, sizeof text - 1, lf)] = 0;
        fclose(lf);
        fpvos_hud_layout(c->hud, text);
    }
    int layer = fpvos_video_overlay_open(c->vout);
    for (int i = 0; layer != 0 && i < 10; i++) { /* a service that was just stopped may still hold it */
        usleep(100000);
        layer = fpvos_video_overlay_open(c->vout);
    }
    if (layer != 0) {
        printf("join: hud: no screen layer: no HUD\n");
        return 0;
    }
    __atomic_store_n(&c->hud_on, 1, __ATOMIC_RELEASE); /* before the thread, which takes it back if it cannot draw */
    if (pthread_create(thr, NULL, join_hud_worker, c) != 0) {
        __atomic_store_n(&c->hud_on, 0, __ATOMIC_RELEASE);
        return 0;
    }
    fpvos_video_show_ui(c->vout, FPVOS_UI_UNSEEN);
    return 1;
}

/* Once a second. Too many of its blocks failed: have the DSP send samples again and record them, once a run. They are
 * written at exit: that takes seconds, and without this thread the replies stop and the air unit drops the link. */
static void join_ring_when_bad(join_ctx *c, const fpvos_rx_stats *st, uint64_t last[2]) {
    uint64_t all = 0u, bad = 0u;
    for (int i = 0; i < FPVOS_RATE_STATS; i++) {
        all += st->coded_blocks[i];
        bad += st->coded_bad[i];
    }
    const uint64_t n = all - last[0], b = bad - last[1];
    last[0] = all;
    last[1] = bad;
    if (c->ring_waits && n >= 100u && b * 100u >= n * (uint64_t)c->ring_bad) {
        printf("join: %llu of %llu blocks failed in the last second: recording\n", (unsigned long long)b, (unsigned long long)n);
        join_ring_begin(c);
    } else {
        join_ring_end(c);
    }
}

/* A slot from a wide link: what a gap was like, for the log. The bursts' place tells whether the air unit has moved, the power where they
 * were to be whether there was a signal. */
static void join_gap_slot(join_ctx *c) {
    const uint32_t *h = c->burst_head;
    const uint32_t taken = h[5], missed = h[9] & 0xffffu, power = h[12] > h[13] ? h[12] : h[13];
    if (c->gap.over != __atomic_load_n(&c->gap.told, __ATOMIC_ACQUIRE)) return; /* the last one is not in the log yet */
    if (taken && !missed && !(h[14] >> 31)) {
        if (c->gap.n >= 4u && c->gap.mhz == (h[6] & 0xffu)) {
            memcpy(c->gap.after, h, sizeof c->gap.after);
            memcpy(c->gap.gain_after, c->gain_tlm, sizeof c->gap.gain_after);
            c->gap.us = join_now_us() - c->gap.since;
            c->gap.n = 0u;
            __atomic_store_n(&c->gap.over, c->gap.over + 1u, __ATOMIC_RELEASE);
            return; /* the values from before it stay until they are in the log */
        }
        c->gap.n = 0u;
        c->gap.at = h[4];
        c->gap.step = (int32_t)h[8];
        c->gap.mhz = h[6] & 0xffu;
        c->gap.finds = h[9] >> 16 & 0xffu;
        memcpy(c->gap.gain, c->gain_tlm, sizeof c->gap.gain);
        c->gap.since = join_now_us();
        return;
    }
    if (!c->gap.n++) c->gap.low = c->gap.high = power;
    if (power < c->gap.low) c->gap.low = power;
    if (power > c->gap.high) c->gap.high = power;
}

/* The carrier as the wide status line has it */
static double wide_hz(const fpvos_wide_shape *s, int32_t step) { return step / 4294967296.0 * 1000.0 * s->per_ms + 480062.5; }

/* USB thread */
static void join_fall_slot(join_ctx *c, const uint8_t *slot) {
    uint32_t gain[4], comb[2];
    if (__atomic_load_n(&c->falls_due, __ATOMIC_ACQUIRE)) return; /* it is not in the log yet */
    memcpy(gain, slot + S2_FIQ_RXGAIN_OFF, 8u);
    memcpy(gain + 2, slot + S2_FIQ_RXGAIN2_OFF, 8u);
    memcpy(comb, slot + S2_FIQ_COMB_OFF, 4u);
    memcpy(comb + 1, slot + S2_FIQ_COMB2_OFF, 4u);
    if (fpvos_fall_put(&c->falls_kept, (const uint32_t *)(const void *)slot, gain, comb)) __atomic_store_n(&c->falls_due, 1, __ATOMIC_RELEASE);
}
static void join_fall_report(join_ctx *c) {
    if (!__atomic_load_n(&c->falls_due, __ATOMIC_ACQUIRE)) return;
    char text[FPVOS_FALL_TEXT];
    fpvos_fall_say(&c->falls_kept, text, sizeof text);
    fpvos_fall_done(&c->falls_kept);
    __atomic_store_n(&c->falls_due, 0, __ATOMIC_RELEASE);
    printf("join: half bursts failed at %s\n", text);
}

static void join_gap_report(join_ctx *c) {
    const uint32_t over = __atomic_load_n(&c->gap.over, __ATOMIC_ACQUIRE);
    if (over == c->gap.told) return;
    fpvos_wide_shape s;
    if (fpvos_wide_shape_of(c->gap.mhz, &s) == 0) {
        const double period = s.period_q8 / 256.0 / 122.88, away = fpvos_wide_from(&s, c->gap.after[4], c->gap.at) / 16.0 / s.per_ms * 1000.0;
        printf("join: gap: %u ms at %u MHz, back %+.0f us off its place, carrier %+.0f Hz, then %+.0f, %u searches, power there %u to %u (%u/%u after), gain %u/%u, then %u/%u steps down\n",
               (unsigned)(c->gap.us / 1000u), c->gap.mhz, remainder(away, period), wide_hz(&s, c->gap.step), wide_hz(&s, (int32_t)c->gap.after[8]), ((c->gap.after[9] >> 16) - c->gap.finds) & 0xffu, c->gap.low, c->gap.high,
               c->gap.after[12], c->gap.after[13], c->gap.gain[0] >> 24 & 0x7fu, c->gap.gain[1] >> 24 & 0x7fu, c->gap.gain_after[0] >> 24 & 0x7fu, c->gap.gain_after[1] >> 24 & 0x7fu);
    }
    __atomic_store_n(&c->gap.told, over, __ATOMIC_RELEASE);
}

/* Every 50 ms in a session: the samples to the run folder, for whoever looks into a flight. At most 10 MB; a session's
 * file takes the place of the last one's with its first samples. */
#define PEEK_QUEUE 64u
#define PEEK_LOW   150u
#define PEEK_FULL  1100u
#define PEEK_JUMPS 200u  /* whole slots, 2 MB, in a file of their own */
/* A burst that got louder (fpvos_peek.h): by how much on each antenna, to the log; and as it is, to the file */
static void join_jump_write(join_ctx *c, const uint32_t *s, const uint32_t *jump) {
    double db[4];
    if (c->peek.jumps >= PEEK_JUMPS) return;
    for (int a = 0; a < 4; a++) {
        double p[2];
        for (int part = 0; part < 2; part++) {
            const uint32_t *v = jump + FPVOS_PEEK_INFO + (part * 4 + a) * FPVOS_JUMP_EACH;
            double re = 0.0, im = 0.0, all = 0.0;
            for (int i = 0; i < FPVOS_JUMP_EACH; i++) {
                const double x = (int16_t)(v[i] & 0xffffu), y = (int16_t)(v[i] >> 16);
                re += x, im += y, all += x * x + y * y;
            }
            p[part] = (all - (re * re + im * im) / FPVOS_JUMP_EACH) / FPVOS_JUMP_EACH;
        }
        db[a] = 10.0 * log10((p[1] + 1e-3) / (p[0] + 1e-3));
    }
    printf("join: a burst got louder within its first half, %u MHz: antennas %+.1f %+.1f %+.1f %+.1f dB, shift %u, less by %06x\n", s[6] & 0xffu, db[0], db[1], db[2], db[3],
           jump[FPVOS_JUMP_TIMES], jump[FPVOS_JUMP_EASED]);
    if (!c->peek.jf) {
        char path[256];
        if (fpvos_run_file(path, sizeof path, "jumps.bin") != 0 || !(c->peek.jf = fopen(path, "wb"))) c->peek.jumps = PEEK_JUMPS;
    }
    if (c->peek.jf && fwrite(s, 1, FPVOS_BURST_SLOT, c->peek.jf) != FPVOS_BURST_SLOT) c->peek.jumps = PEEK_JUMPS;
    if (c->peek.jf) (void)fflush(c->peek.jf);
    c->peek.jumps++;
}
static void join_peek_write(join_ctx *c) {
    if (!c->session) return;
    if (!c->peek.slots) {
        uint8_t *q = malloc((size_t)PEEK_QUEUE * FPVOS_BURST_SLOT);
        __atomic_store_n(&c->peek.slots, q, __ATOMIC_RELEASE);
        return;
    }
    const uint32_t head = __atomic_load_n(&c->peek.head, __ATOMIC_ACQUIRE);
    for (; c->peek.tail != head; __atomic_store_n(&c->peek.tail, c->peek.tail + 1u, __ATOMIC_RELEASE)) {
        const uint32_t *s = (const uint32_t *)(const void *)(c->peek.slots + (size_t)(c->peek.tail % PEEK_QUEUE) * FPVOS_BURST_SLOT);
        const uint32_t *jump = fpvos_jump_there(s);
        if (jump) {
            join_jump_write(c, s, jump);
            continue;
        }
        const uint32_t full = s[3]; /* join_peek_slot()'s */
        if (c->peek.n[full] >= (full ? PEEK_FULL : PEEK_LOW)) continue;
        if (!c->peek.f) {
            char path[256];
            if (fpvos_run_file(path, sizeof path, "samples.bin") != 0 || !(c->peek.f = fopen(path, "wb"))) {
                c->peek.n[0] = PEEK_LOW, c->peek.n[1] = PEEK_FULL;
                continue;
            }
            printf("join: keeping samples in %s\n", path);
        }
        if (fwrite(s, 1, FPVOS_PEEK_FILE, c->peek.f) != FPVOS_PEEK_FILE) c->peek.n[0] = PEEK_LOW, c->peek.n[1] = PEEK_FULL;
        else if (++c->peek.n[full] == (full ? PEEK_FULL : PEEK_LOW)) printf("join: enough samples at %s power\n", full ? "full" : "low");
        if (c->peek.tail + 1u == head) (void)fflush(c->peek.f);
    }
}
/* USB thread: word 3, the bridge's clock, gives way to what is known of the power */
static void join_peek_slot(join_ctx *c, const uint8_t *slot) {
    uint8_t *q = __atomic_load_n(&c->peek.slots, __ATOMIC_ACQUIRE);
    const int jump = fpvos_jump_there((const uint32_t *)(const void *)slot) != NULL;
    if (!q || !(jump || fpvos_peek_there((const uint32_t *)(const void *)slot)) || c->peek.head - __atomic_load_n(&c->peek.tail, __ATOMIC_ACQUIRE) >= PEEK_QUEUE) return;
    q += (size_t)(c->peek.head % PEEK_QUEUE) * FPVOS_BURST_SLOT;
    if (jump) {
        memcpy(q, slot, FPVOS_BURST_SLOT);
    } else {
        memcpy(q, slot, FPVOS_PEEK_FILE_TLM);
        memcpy(q + FPVOS_PEEK_FILE_TLM, slot + FPVOS_BURST_SLOT_TLM, FPVOS_PEEK_FILE - FPVOS_PEEK_FILE_TLM);
    }
    const uint32_t full = __atomic_load_n(&c->peek.full, __ATOMIC_RELAXED);
    memcpy(q + 12u, &full, sizeof full);
    __atomic_store_n(&c->peek.head, c->peek.head + 1u, __ATOMIC_RELEASE);
}

static int join_fiq_cb(const uint8_t *slot, void *ctx) {
    join_ctx *c = (join_ctx *)ctx;
    uint32_t mark;
    if (g_stop) c->halt = 1;
    memcpy(&mark, slot + 24u, 4u);
    const int wide = (mark & 0xff000000u) == S2_FIQ_WIDE; /* not for the receiver */
    if (!wide) join_enqueue(c, slot);
    s2_sched_tlm_from_slot(slot, &c->tlm);
    c->tlm_valid = 1;
    uint32_t was[4];
    memcpy(was, c->gain_tlm, sizeof was);
    memcpy(c->gain_tlm, slot + S2_FIQ_RXGAIN_OFF, 8u);
    memcpy(c->gain_tlm + 2, slot + S2_FIQ_RXGAIN2_OFF, 8u);
    for (int a = 0; a < 4; a++) /* for the log: how often a gain was changed */
        if (was[a] >> 31 && c->gain_tlm[a] >> 31 && (was[a] ^ c->gain_tlm[a]) >> 24) c->gain_changes++;
    memcpy(&c->comb_tlm, slot + S2_FIQ_COMB_OFF, sizeof c->comb_tlm);
    memcpy(&c->comb_tlm2, slot + S2_FIQ_COMB2_OFF, sizeof c->comb_tlm2);
    memcpy(&c->comb_excl, slot + S2_FIQ_COMB_EXCL_OFF, sizeof c->comb_excl);
    c->on_air = (uint8_t)fpvos_hop_channel(c->comb_excl >> 8 & 0xffffu);
    __atomic_store_n(&c->hops, c->comb_excl >> 24, __ATOMIC_RELAXED);
    c->comb_excl &= 15u;
    jp_frame(slot);
    jp_gap();
    uint32_t len;
    memcpy(&len, slot + 28u, 4u);
    uint32_t say;
    memcpy(&say, slot + S2_FIQ_SAY_OFF, sizeof say);
    c->say_done = say & 0xffffu;
    __atomic_store_n(&c->falls, (uint8_t)(say >> 24), __ATOMIC_RELAXED);
    memcpy(&say, slot + S2_FIQ_RATE_OFF, sizeof say);
    __atomic_store_n(&c->rate_report, say, __ATOMIC_RELAXED);
    memcpy(&say, slot + S2_FIQ_WIDTH_OFF, sizeof say);
    __atomic_store_n(&c->width_report, say, __ATOMIC_RELAXED);
    memcpy(&say, slot + S2_FIQ_PWR_OFF, sizeof say);
    __atomic_store_n(&c->pwr_report, say, __ATOMIC_RELAXED);
    memcpy(c->correct, slot + S2_FIQ_CORRECT_OFF, sizeof c->correct);
    memcpy(c->hurt, slot + S2_FIQ_HURT_OFF, sizeof c->hurt);
    memcpy(&say, slot + S2_FIQ_KEYS_OFF, sizeof say);
    __atomic_store_n(&c->keys_report, say, __ATOMIC_RELAXED);
    if (c->say_step == SAY_NEWS && c->say_done) c->packet = (uint8_t)(say >> 16);
    if (len == S2_FIQ_WORDS_BYTES) memcpy(&c->track, slot + S2_FIQ_WORDS_OFF + 12u, 4u);
    if (len == S2_FIQ_BURST_BYTES) {
        memcpy(c->burst_head, slot, sizeof c->burst_head);
        memcpy(&c->burst_bend, slot + 64u + 4u * FPVOS_BURST_BEND, sizeof c->burst_bend);
        __atomic_store_n(&c->burst_us, join_now_us(), __ATOMIC_RELAXED);
        join_gap_slot(c);
        join_fall_slot(c, slot);
        join_peek_slot(c, slot);
    }
    if (__atomic_load_n(&c->ring_on, __ATOMIC_ACQUIRE) && len != S2_FIQ_BINS_BYTES && len != S2_FIQ_WORDS_BYTES &&
        len != S2_FIQ_SEEK_BYTES && len != S2_FIQ_BURST_BYTES && (c->probe_width < 20 || wide) &&
        !(c->ring_runs && c->ring_head >= c->ring_n)) {
        uint32_t h = c->ring_head;
        memcpy(c->iqring + (size_t)(h % c->ring_n) * S2_FIQ_SLOT_BYTES, slot, S2_FIQ_SLOT_BYTES);
        __atomic_store_n(&c->ring_head, h + 1u, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&c->dump_left, __ATOMIC_ACQUIRE) != 0u) { /* tmpfs append: ~64 KB memcpy */
        if (!c->dump_f) c->dump_f = fopen(c->dump_path, "ab");
        if (c->dump_f) (void)fwrite(slot, 1, S2_FIQ_SLOT_BYTES, c->dump_f);
        if (__atomic_sub_fetch(&c->dump_left, 1u, __ATOMIC_RELEASE) == 0u && c->dump_f) {
            fclose(c->dump_f);
            c->dump_f = NULL;
        }
    }
    return 0;
}

static int join_lock_cb(const uint8_t *slot, void *ctx) {
    if (g_stop) ((join_ctx *)ctx)->halt = 1;
    join_enqueue((join_ctx *)ctx, slot);
    return 0;
}

/* ---- what the modem's replies say (include/fpvos_reply_loop.h) ---- */

/* All of a burst, made here: the slots need its preamble and training symbol, which are the air unit's own */
static void join_burst(join_ctx *c, int identity, const uint8_t *bits) {
    ar8030_ci16 *iq = (ar8030_ci16 *)(void *)c->burst;
    if (identity < 0 || !fpvos_reply_wave((uint8_t)identity, bits, c->carrier_hz, c->tx_rms, iq, FPVOS_REPLY_OUT_SAMPLES))
        memset(iq, 0, FPVOS_REPLY_OUT_SAMPLES * sizeof *iq); /* whose air unit is not known yet: silence */
    fpvos_reply_turns(c->carrier_hz, (uint32_t *)(void *)(c->burst + FPVOS_SLOT_TURNS_AT));
}

/* A reply for a slot before the stream begins */
static void join_first(join_ctx *c) {
    uint8_t packet[FPVOS_REPLY_PACKET_MAX], ctl[7], bits[FPVOS_REPLY_SYMBOLS * FPVOS_REPLY_TONES], seq = 0u;
    pthread_mutex_lock(&c->s_mu);
    c->link.seq = c->packet;
    const size_t len = fpvos_link_next(&c->link, &seq, packet, ctl);
    c->packet = c->link.seq;
    c->slot_for = len && fpvos_reply_bits(seq, ctl, packet, len, bits) == 0 ? fpvos_reply_identity(c->link.air) : -1;
    pthread_mutex_unlock(&c->s_mu);
    join_burst(c, c->slot_for, bits);
}

static void join_say_order(join_ctx *c, uint32_t kind, uint32_t count) {
    c->say_kind = kind;
    c->say_count = count;
    c->say_no++;
    c->say_us = 0u;
}

/* Decides on the next order. Returns 0 if there is nothing new. s_mu is held. */
static int join_say_next(join_ctx *c, uint64_t now) {
    fpvos_link *l = &c->link, a = fpvos_link_always(l);
    if (!l->have_air) return 0;
    if (c->on_air && c->on_air != l->channel && c->say_step != SAY_ALWAYS_GOES_ON && c->say_step != SAY_GO) {
        /* The link is on another channel, and our reports name it: the messages the modem keeps are to be made anew, as it goes on */
        printf("join: channel: the link is on CH %d, %d MHz now\n", fpvos_ch_number(c->on_air), fpvos_ch_mhz(c->on_air));
        join_on_channel(c, c->on_air);
        if (c->say_step == SAY_NEWS) {
            a = fpvos_link_always(l);
            c->say_asks = 0u;
            c->say_key = -1;
            c->say_step = SAY_ALWAYS_GOES_ON;
        }
    }
    if (c->say_step == SAY_NEWS && l->login && (!c->say_login || now - c->say_t0 >= JOIN_LOGIN_US)) {
        c->slot_for = -1;
        c->say_step = SAY_STOP;
    }
    if (c->say_step == SAY_NEWS) {
        if (c->say_login && !l->login) {
            c->say_step = SAY_ALWAYS_GOES_ON;
        } else if (fpvos_link_commands(l) || l->mcs_left) {
            uint32_t next[FPVOS_LOOP_WORDS], count = 0u;
            const uint32_t kind = fpvos_link_commands(l) ? FPVOS_SAY_COMMAND : FPVOS_SAY_TIMES;
            for (;;) { /* the same message in a row is one order */
                fpvos_link was = *l;
                const int ok = (fpvos_link_commands(l) || l->mcs_left) &&
                               fpvos_link_message(l, 0u, c->carrier_hz, c->tx_rms, next) == 0;
                if (!ok || (count && memcmp(next, c->say_msg, sizeof next) != 0) || count == 255u) {
                    if (count) *l = was;
                    break;
                }
                memcpy(c->say_msg, next, sizeof next);
                count++;
            }
            if (!count) return 0;
            join_say_order(c, kind, count);
            return 1;
        } else if (c->say_rates < FPVOS_SAY_RATE_SETS * FPVOS_RATES) {
            /* What a rate turns over in a reply: the same one with and without it. Once, the patterns stay with the modem. */
            const uint32_t rate = c->say_rates % FPVOS_RATES, set = c->say_rates / FPVOS_RATES;
            uint32_t none[FPVOS_LOOP_WORDS];
            a.login = 0;
            a.mcs = FPVOS_LINK_NO_MCS;
            if (set & 2u) a.key_left = 1u; /* any command will do */
            fpvos_link b = a;
            fpvos_link_ask_rate(&b, k_fpvos_rate[rate].mcs, set & 1u ? 0u : 1u); /* (odd numbers name it) */
            if (fpvos_link_message(&a, 1u, c->carrier_hz, c->tx_rms, none) != 0 ||
                fpvos_link_message(&b, 1u, c->carrier_hz, c->tx_rms, c->say_msg) != 0) return 0;
            for (uint32_t i = 0u; i < FPVOS_LOOP_WORDS; i++) c->say_msg[i] ^= none[i];
            c->say_rates++;
            join_say_order(c, FPVOS_SAY_RATE, FPVOS_SAY_RATE_AT(rate, set & 1u, set >> 1));
            return 1;
        } else if (c->say_pwrs < 2u * FPVOS_SAY_PWR_PARTS) {
            /* The same for a request for the air unit's power: one for 0 dBm, and what each bit of the level turns over */
            const uint32_t part = c->say_pwrs % FPVOS_SAY_PWR_PARTS, command = c->say_pwrs / FPVOS_SAY_PWR_PARTS;
            uint32_t none[FPVOS_LOOP_WORDS];
            a.login = 0;
            a.mcs = FPVOS_LINK_NO_MCS;
            if (command) a.key_left = 1u;
            fpvos_link b = a;
            a.dbm = part ? 1 : 0;
            b.dbm = part ? 1 + (1 << (part - 1u)) : 1;
            if (fpvos_link_message(&a, 1u, c->carrier_hz, c->tx_rms, none) != 0 ||
                fpvos_link_message(&b, 1u, c->carrier_hz, c->tx_rms, c->say_msg) != 0) return 0;
            for (uint32_t i = 0u; i < FPVOS_LOOP_WORDS; i++) c->say_msg[i] ^= none[i];
            c->say_pwrs++;
            join_say_order(c, FPVOS_SAY_RATE, FPVOS_SAY_PWR_AT(part, command));
            return 1;
        } else if (c->width && c->say_asks < 4u) {
            /* The packets that ask the air unit for a width. Once, they stay with the modem too. */
            a.login = 0;
            a.mcs = FPVOS_LINK_NO_MCS;
            fpvos_link_ask_width(&a, (uint8_t)(2u + c->say_asks));
            if (fpvos_link_message(&a, 0u, c->carrier_hz, c->tx_rms, c->say_msg) != 0) return 0;
            join_say_order(c, FPVOS_SAY_WIDTH, 2u + c->say_asks);
            c->say_asks++;
            return 1;
        } else if (!l->login && c->say_key != (int)(__atomic_load_n(&c->keys_report, __ATOMIC_RELAXED) & 0xffu)) {
            /* The packet with which the modem asks for a keyframe when it sees that one is needed. The air unit takes a command once
             * by its number: a new one after each. */
            a.login = 0;
            a.mcs = FPVOS_LINK_NO_MCS;
            a.key_left = 1u;
            a.key_no = l->msg_no++;
            if (fpvos_link_message(&a, 0u, c->carrier_hz, c->tx_rms, c->say_msg) != 0) return 0;
            c->say_key = (int)(__atomic_load_n(&c->keys_report, __ATOMIC_RELAXED) & 0xffu);
            join_say_order(c, FPVOS_SAY_WIDTH, FPVOS_SAY_KEY);
            return 1;
        } else if (c->width && c->widths_want != c->say_widths) {
            c->say_widths = c->widths_want;
            join_say_order(c, FPVOS_SAY_WIDTHS, (uint32_t)c->say_widths);
            return 1;
        } else if ((c->policy_want | (l->login ? 0 : 1 << 5)) != c->say_policy) {
            c->say_policy = c->policy_want | (l->login ? 0 : 1 << 5);
            join_say_order(c, FPVOS_SAY_POLICY, (uint32_t)c->say_policy);
            return 1;
        } else if (c->air_fixed != c->say_fixed) {
            c->say_fixed = c->air_fixed;
            join_say_order(c, FPVOS_SAY_AIR_FIXED, (uint32_t)c->say_fixed);
            return 1;
        } else if (c->air_most != c->say_most) {
            c->say_most = c->air_most;
            join_say_order(c, FPVOS_SAY_AIR_MOST, (uint32_t)c->say_most);
            return 1;
        } else if (c->say_most && c->air_said != c->say_said) {
            c->say_said = c->air_said;
            join_say_order(c, FPVOS_SAY_AIR_SAID, c->say_said & 0xffu);
            return 1;
        } else {
            return 0;
        }
    }
    switch (c->say_step) {
    case SAY_STOP:
        c->say_t0 = now;
        c->say_step = c->slot_for == fpvos_reply_identity(l->air) ? SAY_BIT : SAY_BURST;
        c->say_at = 0u;
        c->say_policy = c->say_key = -1; /* it takes the link for gone */
        join_say_order(c, FPVOS_SAY_STOP, 0u);
        return 1;
    case SAY_BIT: {
        uint32_t zero[FPVOS_LOOP_WORDS];
        a.mcs = FPVOS_LINK_NO_MCS;
        if (c->say_at >= 8u) { /* any command will do */
            a.login = 0;
            a.key_left = 1u;
        }
        fpvos_link b = a;
        if (fpvos_link_message(&a, 0u, c->carrier_hz, c->tx_rms, zero) != 0 ||
            fpvos_link_message(&b, (uint8_t)(1u << c->say_at % 8u), c->carrier_hz, c->tx_rms, c->say_msg) != 0) return 0;
        for (uint32_t i = 0u; i < FPVOS_LOOP_WORDS; i++) c->say_msg[i] ^= zero[i];
        if (c->say_at == 0u) memcpy(c->say_one, c->say_msg, sizeof c->say_one);
        join_say_order(c, c->say_at, 0u);
        if (++c->say_at == FPVOS_SAY_BITS) c->say_step = SAY_ALWAYS;
        return 1;
    }
    case SAY_ALWAYS:
    case SAY_ALWAYS_GOES_ON:
        a.mcs = FPVOS_LINK_NO_MCS;
        if (fpvos_link_message(&a, 0u, c->carrier_hz, c->tx_rms, c->say_msg) != 0) return 0;
        c->say_login = l->login;
        c->say_step = c->say_step == SAY_ALWAYS ? SAY_GO : SAY_NEWS;
        join_say_order(c, FPVOS_SAY_ALWAYS, 0u);
        return 1;
    case SAY_GO:
        c->say_step = SAY_NEWS;
        join_say_order(c, FPVOS_SAY_GO, c->packet);
        return 1;
    default:
        return 0;
    }
}

static int join_say(join_ctx *c, s2_duplex_pkt *pk) {
    const uint64_t now = join_now_us();
    if (c->say_done == (c->say_no & 0xffffu)) { /* the last one was taken */
        if (c->say_step == SAY_BURST) { /* both slots, in pieces. The loop stands still. */
            if (c->say_at == 0u) {
                static const uint8_t k_none[FPVOS_REPLY_SYMBOLS * FPVOS_REPLY_TONES];
                pthread_mutex_lock(&c->s_mu);
                c->slot_for = fpvos_reply_identity(c->link.air);
                pthread_mutex_unlock(&c->s_mu);
                join_burst(c, c->slot_for, k_none);
            }
            const uint32_t k = c->say_at / FPVOS_SLOT_MSG_AT, off = c->say_at % FPVOS_SLOT_MSG_AT, left = FPVOS_SLOT_MSG_AT - off;
            pk->op = S2_DUPLEX_OP_WRITE;
            pk->a0 = c->slot_addr[k] + off;
            pk->a1 = pk->len = left < S2_DUPLEX_MAX_CHUNK ? left : S2_DUPLEX_MAX_CHUNK;
            pk->data = c->burst + off;
            c->say_at += pk->len;
            if (c->say_at == 2u * FPVOS_SLOT_MSG_AT) {
                c->say_at = 0u;
                c->say_step = SAY_BIT;
            }
            return 1;
        }
        pthread_mutex_lock(&c->s_mu);
        const int some = join_say_next(c, now);
        pthread_mutex_unlock(&c->s_mu);
        if (!some) return 0;
    } else if (now - c->say_us < JOIN_SAY_US) {
        return 0;
    }
    if (c->say_us) c->say_again++;
    c->say_us = now;
    pk->op = S2_DUPLEX_OP_SAY;
    pk->a0 = FPVOS_SAY_HEAD(c->say_kind, c->say_count, c->say_no);
    pk->a1 = pk->len = c->say_kind >= FPVOS_SAY_STOP ? 0u : (uint32_t)sizeof c->say_msg;
    c->say_msg[FPVOS_LOOP_WORDS] = fpvos_loop_check(pk->a0, c->say_msg);
    pk->data = (const uint8_t *)c->say_msg;
    return 1;
}

/* The receiver's orders to the modem, or a heartbeat */
static int join_order_cb(void *ctx, s2_duplex_pkt *pk) {
    join_ctx *c = (join_ctx *)ctx;
    const uint64_t now = join_now_us();
    pthread_mutex_lock(&c->a_mu);
    const int some = c->order_tail != c->order_head;
    if (some) {
        c->order_out = c->orders[c->order_tail++ % JOIN_ORDERS]; /* outlives this call */
        pk->op = c->order_out.op;
        pk->a0 = c->order_out.a0;
        pk->a1 = c->order_out.a1;
        pk->data = (const uint8_t *)c->order_out.data;
        pk->len = c->order_out.len;
    }
    pthread_mutex_unlock(&c->a_mu);
    if (!some && now - c->last_pkt_us < JOIN_HB_US) return 0;
    if (!some) pk->op = S2_DUPLEX_OP_HB;
    c->last_pkt_us = now;
    return 1;
}

/* ---- duplex OUT: one packet per call (order, ANCHOR or heartbeat) ---- */
static int join_pull_cb(void *ctx, s2_duplex_pkt *pk) {
    join_ctx *c = (join_ctx *)ctx;
    uint64_t now = join_now_us();
    if (c->tlm_valid && join_say(c, pk)) {
        c->last_pkt_us = now;
        return 1;
    }
    pthread_mutex_lock(&c->a_mu);
    const int air_id = __atomic_load_n(&c->air_id, __ATOMIC_ACQUIRE);
    /* What the modem needs before it may go wide: this air unit's symbol 0 in the image, and when the replies are due at each width */
    if (c->width && air_id && air_id != c->burst_for && __atomic_load_n(&c->width_narrow, __ATOMIC_ACQUIRE)) {
        const int words = ar8030_burst_sym0_row(c->width >= 20 ? 4 : c->width / 5, (uint8_t)(air_id - 1), c->burst_row);
        __atomic_store_n(&c->burst_for, air_id, __ATOMIC_RELEASE);
        pk->a0 = s2_bridge_burst_sym0(c->burst_row, (size_t)words);
        if (pk->a0) {
            pk->op = S2_DUPLEX_OP_WRITE;
            pk->a1 = pk->len = 4u * (uint32_t)words;
            pk->data = (const uint8_t *)c->burst_row;
            pthread_mutex_unlock(&c->a_mu);
            c->last_pkt_us = now;
            return 1;
        }
        fprintf(stderr, "join: width: the image has no symbol 0 to change\n");
    }
    if (c->width && c->shifts < 3u) {
        static const int k_mhz[3] = { 10, 20, 40 };
        const int mhz = k_mhz[c->shifts];
        const char *shift = getenv("FPVOS_WIDTH_SHIFT"); /* bench, us */
        pk->op = S2_DUPLEX_OP_WIDE;
        pk->a0 = FPVOS_BURST_ORDER_SHIFT | (uint32_t)mhz;
        pk->a1 = (uint32_t)(int32_t)lround((shift ? atoi(shift) : fpvos_width_shift(mhz)) * JOIN_TICKS_PER_US);
        __atomic_store_n(&c->shifts, c->shifts + 1u, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&c->a_mu);
        c->last_pkt_us = now;
        return 1;
    }
    if (c->wide_req) {
        pk->op = S2_DUPLEX_OP_WIDE;
        pk->a0 = (uint32_t)c->wide_req - 1u;
        if (pk->a0 && c->comb_ants == 4) pk->a0 |= getenv("FPVOS_JOIN_PROBE_PACKED") ? S2_WIDE_PACKED : S2_WIDE_QUAD;
        const char *lpf = getenv("FPVOS_JOIN_LPF");
        pk->a1 = lpf ? (uint32_t)strtoul(lpf, NULL, 0) : 0u;
        c->wide_req = 0;
        pthread_mutex_unlock(&c->a_mu);
        c->last_pkt_us = now;
        return 1;
    }
    if (c->gain_req) {
        c->gain_req = 0;
        pk->op = S2_DUPLEX_OP_RXGAIN;
        pk->a0 = c->gain_bench;
        pk->a1 = c->gain_down;
        pthread_mutex_unlock(&c->a_mu);
        c->last_pkt_us = now;
        return 1;
    }
    if (c->anchor_req) {
        c->anchor_req = 0;
        pk->op = S2_DUPLEX_OP_ANCHOR;
        pk->a0 = c->anchor_tx;
        pk->a1 = c->anchor_frac;
        pthread_mutex_unlock(&c->a_mu);
        c->last_pkt_us = now;
        return 1;
    }
    pthread_mutex_unlock(&c->a_mu);
    return join_order_cb(c, pk);
}

/* The highest --tx-gain= this board accepts */
#define JOIN_TX_GAIN_MAX (TG_S2DSP_BOARD_N3 ? TG_S2DSP_TX_SAFE_GAIN_MAX : AR8030_S2_TX_GAIN_SAFE_MAX)

/* Predicted on-air reply start (linear ticks, Q8 frac) for the TDD cycle nearest `near_lin`
 * (dir = 0) or the first one at/after it (dir = 1). Caller holds rx_mu. */
static int join_predict(const join_ctx *c, uint32_t near_lin, int dir, uint32_t *tx, uint32_t *frac) {
    const ar8030_rhythm_tracker *rt = fpvos_rx_rhythm(c->rx);
    if (c->free_run && (!rt || !rt->locked)) { /* synthetic anchor: fire wherever asked, never re-anchor */
        *tx = near_lin % JOIN_WRAP;
        *frac = 0u;
        return 0;
    }
    if (!rt || !rt->locked || rt->cycle_ticks <= 0.0) return -1;
    int64_t near64;
    if (fpvos_rx_unwrap_now(c->rx, near_lin % (uint32_t)JOIN_WRAP, &near64) != 0) return -1;
    double x = (double)near64;
    double ul_off = c->ul_us * JOIN_TICKS_PER_US;
    double kf = (x - ul_off - (double)rt->t_anchor - rt->intercept) / rt->cycle_ticks;
    double k = dir ? ceil(kf) : floor(kf + 0.5);
    double p = (double)rt->t_anchor + rt->intercept + rt->cycle_ticks * k + ul_off;
    double pi = floor(p);
    int64_t lin = ((int64_t)pi % JOIN_WRAP + JOIN_WRAP) % JOIN_WRAP;
    *tx = (uint32_t)lin;
    *frac = (uint32_t)((p - pi) * 256.0) & 0xffu;
    return 0;
}

static void join_fill_args(int argc, char **argv, int *ok, const char **assets, int *bind, uint8_t *ch,
                           uint8_t *gain, int *live, uint32_t *ant, double *carrier_hz,
                           int32_t *lat, double *ul_us, uint32_t *slots, uint32_t *secs,
                           ar8030_s2_rfc_tx_fe_opts *fe, fpvos_rate *rate) {
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (!strncmp(a, "--assets=", 9)) *assets = a + 9;
        else if (!strcmp(a, "--bind")) *bind = 1;
        else if (!strncmp(a, "--then=", 7)) { /* handled by cmd_join */ }
        else if (!strncmp(a, "--channel=", 10)) {
            int v = atoi(a + 10);
            if (v >= 0 && v < (int)OPEN8030_CHANNEL_COUNT) *ch = (uint8_t)v;
            else *ok = 0;
        } else if (!strncmp(a, "--tx-gain=", 10)) {
            unsigned long g = strtoul(a + 10, NULL, 0);
            if (g > 0xffu || !ar8030_s2_tx_gain_is_safe((uint8_t)g)) {
                fprintf(stderr, "join: unsafe --tx-gain=0x%lx rejected (allowed 0x%02x..0x%02x)\n",
                        g, AR8030_S2_TX_GAIN_SAFE_MIN, JOIN_TX_GAIN_MAX);
                *ok = 0;
            } else {
                *gain = (uint8_t)g;
            }
        } else if (!strcmp(a, "--live-tx")) *live = 1;
        else if (!strncmp(a, "--ant=", 6)) {
            if (!strcmp(a + 6, "auto")) *ant = 0xffu;
            else if (atoi(a + 6) >= 0 && atoi(a + 6) < 4) *ant = (uint32_t)atoi(a + 6);
            else *ok = 0;
        } else if (!strncmp(a, "--carrier-hz=", 13)) *carrier_hz = atof(a + 13);
        else if (!strncmp(a, "--latency=", 10)) *lat = (int32_t)strtol(a + 10, NULL, 0);
        else if (!strncmp(a, "--ul-us=", 8)) *ul_us = atof(a + 8);
        else if (!strncmp(a, "--slots=", 8)) {
            char *e = NULL;
            slots[0] = (uint32_t)strtoul(a + 8, &e, 0);
            if (e && *e == ',') slots[1] = (uint32_t)strtoul(e + 1, NULL, 0);
            else *ok = 0;
        } else if (!strncmp(a, "--seconds=", 10)) *secs = (uint32_t)strtoul(a + 10, NULL, 0);
        else if (!strncmp(a, "--mcs=", 6)) {
            if (fpvos_rate_parse(rate, a + 6) != 0) {
                fprintf(stderr, "join: --mcs=-1|0|3|5|6|8|10|auto[:MAX]\n");
                *ok = 0;
            }
        }
        else if (!strncmp(a, "--fem2=", 7)) {
            unsigned t2 = 0, r2 = 0;
            if (sscanf(a + 7, "%x:%x", &t2, &r2) == 2 && t2 <= 0xffu && r2 <= 0xffu) {
                fe->fem_bank2_en = 1u; fe->fem_bank2_tx = (uint8_t)t2; fe->fem_bank2_rx = (uint8_t)r2;
            }
        }
        else if (!strcmp(a, "--rx-off")) fe->rx_off = TG_S2DSP_BOARD_N3 ? 2u : 1u;   /* ant 2/3 */
        else if (!strcmp(a, "--no-rx-mute")) { /* ant 0/1; on the N3 they are on the chip that transmits */
            fe->rx_mute = 0u;
            if (TG_S2DSP_BOARD_N3) fe->rx_off = 0u;
        }
        else if (i == 2 && !strcmp(a, "--session")) { /* handled by cmd_join */ }
        else if (!strcmp(a, "--free-run") || !strcmp(a, "--no-seek") || !strcmp(a, "--no-both") || !strncmp(a, "--width=", 8) || !strncmp(a, "--video=", 8) || !strcmp(a, "--free-panel") ||
                 !strcmp(a, "--quad") || !strncmp(a, "--air-power=", 12)) { /* handled by cmd_join */ }
        else {
            fprintf(stderr, "join: unknown option %s\n", a);
            *ok = 0;
        }
    }
}

typedef struct {
    join_ctx          *c;
    volatile int       stop;
    uint64_t           t0;      /* run start */
    uint32_t           idle_s, last_dec;
    int                clip_told;
    uint32_t           ramp_ms, ramp_from; /* FPVOS_GAIN_RAMP; where it began, 0: not yet */
    uint32_t           gain_changes;      /* as in the last log line */
    uint64_t           ramp_t0, halves, passes;
    uint8_t            falls;         /* c->falls at the last look */
    uint32_t           notes;         /* of fpvos_rx_order_notes(), told so far */
    uint32_t           correct[2];    /* the bridge's count of correction jobs at the last status */
    uint16_t           requests;      /* the modem's count of them at the last look */
    int                fell_from;     /* the modem left it at fell_at, and it still comes; 0: none */
    uint64_t           fell_at;
    uint32_t           good, seen;    /* pictures at the last look: without an error, shown */
    uint64_t           peak_n, peak_sum, halves_n, passes_sum;
    uint64_t           last_vbytes, last_key, last_ask;
    uint64_t           video_t0; /* the last time video came, or was asked for */
    uint64_t           last_coded[2]; /* blocks, failed blocks */
    uint64_t           last_lk;
    uint64_t           last_osd, osd_bytes, osd_blocks, osd_bad; /* at the last values for DJI's OSD */
    uint32_t           hud_pictures;                               /* pictures shown then */
    uint64_t           hud_us;                                     /* at the HUD's last numbers */
    int                hud_kbps, hud_quality, hud_fps;             /* of the last whole second */
    ar8030_picture_mode mode_told;    /* what the log says last */
    uint64_t           mode_t;        /* last request for another, and how many */
    uint32_t           mode_asks;
    uint32_t           video_asks;  /* in a row, without any video */
    uint64_t           up_t0, up_us; /* the link-up sequence: since when, and its last frame */
    int                rate_asked;   /* for --video's rate, once */
    uint64_t           enc_us;       /* at the last log line of the air unit's times */
} join_ctl;

#define MODE_EVERY_US 4000000u        /* the camera starts anew */
#define MODE_ASKS     3u              /* then it does not have it */

/* The settings report comes every few seconds: so long the configuration waits for it, then stock's values go */
#define JOIN_UP_REPORT_US 3000000u

/* The link-up sequence of fpvos_link.h: what it says is what the air unit last reported, what was chosen here over that */
static void join_up(join_ctx *c, join_ctl *k, uint64_t now) {
    if (!k->up_t0) k->up_t0 = now;
    if (k->up_us && now - k->up_us < FPVOS_LINK_UP_US) return;
    pthread_mutex_lock(&c->rx_mu);
    const ar8030_air_report r = fpvos_rx_osd(c->rx)->air;
    pthread_mutex_unlock(&c->rx_mu);
    pthread_mutex_lock(&c->au_mu);
    const ar8030_picture_mode seen = c->mode_seen;
    pthread_mutex_unlock(&c->au_mu);
    ar8030_config cfg;
    ar8030_config_default(&cfg);
    unsigned mw = (unsigned)fpvos_setting_air().power;
    pthread_mutex_lock(&c->menu_mu);
    const int32_t *want = c->menu.want;
#define CHOSEN(id, field) if (want[id] != FPVOS_MENU_UNSET) cfg.field = (__typeof__(cfg.field))want[id]
    CHOSEN(FPVOS_SET_SCENE, scene);
    CHOSEN(FPVOS_SET_EV, ev_x10);
    CHOSEN(FPVOS_SET_WB, awb);
    CHOSEN(FPVOS_SET_SAT, saturation);
    CHOSEN(FPVOS_SET_CONTRAST, contrast);
    CHOSEN(FPVOS_SET_SHARP, sharpness);
    CHOSEN(FPVOS_SET_FOCUS, focus);
    CHOSEN(FPVOS_SET_ROTATE, angle);
    CHOSEN(FPVOS_SET_ANTIFLICKER, flicker);
    CHOSEN(FPVOS_SET_STRATEGY, strategy);
#undef CHOSEN
    if (want[FPVOS_SET_PWR] != FPVOS_MENU_UNSET) mw = (unsigned)want[FPVOS_SET_PWR];
    pthread_mutex_unlock(&c->menu_mu);
    ar8030_config_reported(&cfg, &r);
    if (!mw) mw = r.power;
    /* watts are a GT Pro's alone: one chosen on it is not sent to another unit */
    if (mw >= 1000u && ar8030_air_prj(&r) != AR8030_PRJ_GT_PRO) mw = mw % 5u == 1u ? 501u : 500u;
    cfg.power_mw = (uint16_t)mw;
    ar8030_picture_mode m = c->mode;
    if (!m.width && r.have_settings) m = (ar8030_picture_mode){ r.width, r.height, r.fps };
    if (!m.width) m = seen;
    cfg.width = (uint16_t)m.width, cfg.height = (uint16_t)m.height, cfg.fps = (uint8_t)m.fps;
    const int known = mw && m.width && m.height && m.fps && (r.have_settings || now - k->up_t0 >= JOIN_UP_REPORT_US);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    pthread_mutex_lock(&c->s_mu);
    const uint8_t sent = fpvos_link_up(&c->link, mw, known ? &cfg : NULL, (uint32_t)ts.tv_sec, (uint32_t)(ts.tv_nsec / 1000));
    const unsigned step = c->link.up_step;
    pthread_mutex_unlock(&c->s_mu);
    if (!sent) return;
    k->up_us = k->video_t0 = now;
    printf("join: link up: frame %u of %u, command 0x%02x\n", step, FPVOS_LINK_UP_STEPS, sent);
    if (sent == AR8030_CMD_CONFIG)
        printf("join: link up: config %ux%u@%u + %ux%u@%u, %u mW, %s settings; it reports %ux%u@%u + %ux%u@%u\n", cfg.width, cfg.height,
               cfg.fps, cfg.width1, cfg.height1, cfg.fps1, cfg.power_mw, r.have_settings ? "its own" : "our", r.width, r.height, r.fps,
               r.width1, r.height1, r.fps1);
}

/* "100" is asked for as 120 */
static int join_same_rate(unsigned a, unsigned b) { return a == b || ((a == 100u || a == 120u) && (b == 100u || b == 120u)); }

/* --video: ask for that size as long as pictures of another come, and once for that rate */
static void join_mode(join_ctx *c, join_ctl *k, uint64_t now) {
    if (c->mode_anew) c->mode_anew = 0, k->mode_asks = 0u, k->rate_asked = 0;
    pthread_mutex_lock(&c->au_mu);
    const ar8030_picture_mode is = c->mode_seen;
    pthread_mutex_unlock(&c->au_mu);
    if (!is.width) return;
    if (memcmp(&is, &k->mode_told, sizeof is) != 0) printf("join: video: %ux%u at %u\n", is.width, is.height, is.fps);
    k->mode_told = is;
    if (k->up_us && now - k->up_us < MODE_EVERY_US) return; /* the configuration has the mode: the camera starts anew */
    if (is.width == c->mode.width && is.height == c->mode.height && is.fps && !join_same_rate(is.fps, c->mode.fps) && !k->rate_asked) {
        k->rate_asked = 1;
        pthread_mutex_lock(&c->s_mu);
        fpvos_link_ask_mode(&c->link, c->mode.width, c->mode.height, c->mode.fps);
        pthread_mutex_unlock(&c->s_mu);
        printf("join: video: %u pictures a second, asking for %u\n", is.fps, c->mode.fps);
        return;
    }
    if (c->session && (is.width != c->mode.width || is.height != c->mode.height) && k->mode_asks >= MODE_ASKS && now - k->mode_t >= MODE_EVERY_US) {
        printf("join: video: the air unit does not have it\n"); /* nothing would be shown: its own then */
        c->no_mode = 1;
        join_video_again(c, "no such resolution", FPVOS_END_NO_MODE);
        return;
    }
    if ((is.width == c->mode.width && is.height == c->mode.height) || k->mode_asks >= MODE_ASKS || (k->mode_asks && now - k->mode_t < MODE_EVERY_US)) return;
    k->mode_t = now;
    k->mode_asks++;
    pthread_mutex_lock(&c->s_mu);
    fpvos_link_ask_mode(&c->link, c->mode.width, c->mode.height, c->mode.fps);
    pthread_mutex_unlock(&c->s_mu);
    printf("join: video: asking for %ux%u at %u (%u)\n", c->mode.width, c->mode.height, c->mode.fps, k->mode_asks);
}

/* The air unit's encoder can be gone for good, with the link as it was (2026-12-25, at 94 C, and probably often before): starting the video
 * only ends its pause. For a size of picture, also for the one it has, it starts camera and encoder anew. */
#define JOIN_CAMERA_ASKS  3u
#define JOIN_CAMERA_EVERY 8u
static void join_camera(join_ctx *c, join_ctl *k) {
    if (++k->video_asks % JOIN_CAMERA_EVERY != JOIN_CAMERA_ASKS) return;
    pthread_mutex_lock(&c->rx_mu);
    const int gone = fpvos_rx_osd(c->rx)->air.encoder == 0 && !fpvos_rx_osd(c->rx)->air.paused;
    pthread_mutex_unlock(&c->rx_mu);
    pthread_mutex_lock(&c->au_mu);
    const ar8030_picture_mode m = c->mode_seen;
    pthread_mutex_unlock(&c->au_mu);
    if (!gone || !m.width) return;
    pthread_mutex_lock(&c->s_mu);
    fpvos_link_ask_mode(&c->link, m.width, m.height, m.fps);
    pthread_mutex_unlock(&c->s_mu);
    printf("join: its encoder does not run: having it start the camera anew, %ux%u at %u\n", m.width, m.height, m.fps);
}

/* The air unit's last report, for the log: temperature, power set, power measured, low power; its encoder, reads of that without a
 * picture, packets not sent (both only count up, 8 and 4 bits); how many reports so far (about 4 a second) */
static void join_air_text(const ar8030_air_report *a, char *out, size_t cap) {
    char temp[16] = "?";
    if (a->count && a->temp_c != AR8030_NO_TEMP) snprintf(temp, sizeof temp, "%dC", a->temp_c);
    snprintf(out, cap, "%s/%umW/%.1fdBm/%s/%s/e%u/s%u/n%llu", temp, a->power, (double)a->dbm, a->low_power < 0 ? "?" : a->low_power ? "low" : "full",
             a->encoder < 0 ? "?" : a->paused ? "paused" : a->encoder ? "video" : "stopped", a->no_picture, a->not_sent, (unsigned long long)a->count);
}

/* what the air unit says it can do, once and on a change: the menu may offer only that */
static void join_modes(const ar8030_air_report *a) {
    static char seen[sizeof a->modes];
    static int now = -1, most = -1; /* why "Strips" is offered or not, and whether the air unit took it */
    if (a->have_info && (a->strips_now != now || a->strips != most)) {
        now = a->strips_now, most = a->strips;
        if (most) printf("join: strips: the air unit reports %d now, up to %d\n", now, most);
        else printf("join: strips: the air unit's report has none\n");
    }
    static int camlock_said;
    if (a->have_info && !camlock_said) {
        camlock_said = 1;
        printf("join: camera lock: the air unit (version %s) %s%s\n", a->version[0] ? a->version : "?",
               a->camlock[0] ? "holds its camera to our timing, up to fps " : "does not offer it", a->camlock);
    }
    if (!a->modes[0] || !strcmp(seen, a->modes)) return;
    memcpy(seen, a->modes, sizeof seen);
    printf("[join] the air unit's video modes: %s\n", seen);
}

static void join_status(join_ctx *c, const char *tone, const char *detail, const char *shortv, int level) {
    char name[48];
    snprintf(name, sizeof name, "CH %d  \xc2\xb7  %u MHz", fpvos_ch_number(c->channel), open8030_channel_freq_khz(c->channel) / 1000u);
    if (c->session) fpvos_session_status(tone, name, detail, shortv, level);
}

/* Control thread (runs while the USB thread is inside stream_duplex): keep the L1C anchor
 * on the RX rhythm, repeat the handshake if it did not take, and print a 1 s status line. */
static void *join_ctl_worker(void *arg) {
    join_ctl *k = (join_ctl *)arg;
    k->ramp_ms = getenv("FPVOS_GAIN_RAMP") ? (uint32_t)strtoul(getenv("FPVOS_GAIN_RAMP"), NULL, 0) : 0u;
    k->ramp_t0 = join_now_us();
    const char *fade = getenv("FPVOS_FADE");
    const uint64_t fade_us = fade ? strtoull(fade, NULL, 0) * 1000u : 0u, fade_t0 = join_now_us();
    const uint64_t fade_from = fade && strchr(fade, ':') ? strtoull(strchr(fade, ':') + 1, NULL, 0) * 1000000u : 3000000u;
    const char *gap = getenv("FPVOS_GAP"), *gap_ms = gap ? strchr(gap, ':') : NULL, *gap_s = gap_ms ? strchr(gap_ms + 1, ':') : NULL;
    const uint64_t gap_us = gap_ms ? strtoull(gap_ms + 1, NULL, 0) * 1000u : 0u, gap_from = gap_s ? strtoull(gap_s + 1, NULL, 0) * 1000000u : 9000000u;
    const uint32_t gap_n = gap && !strncmp(gap, "blind", 5u) ? (uint32_t)strtoul(gap + 5, NULL, 10) & 0xffu : 0u;
    /* bench: fpvos_again.h off, fpvos_sway off, fpvos_bend.h off */
    const char *hurt = getenv("FPVOS_HURT"); /* 0, 1: that half of every 61st burst counts as unreadable, 2: both */
    const uint32_t without = (getenv("FPVOS_NO_AGAIN") ? FPVOS_RXGAIN_NO_AGAIN : 0u) | (getenv("FPVOS_NO_SWAY") ? FPVOS_RXGAIN_NO_SWAY : 0u) |
                             (getenv("FPVOS_NO_BEND") ? FPVOS_RXGAIN_NO_BEND : 0u) |
                             (getenv("FPVOS_NO_CP_MRC") ? FPVOS_RXGAIN_NO_CP_MRC : 0u) |
                             (getenv("FPVOS_NO_IRC") ? FPVOS_RXGAIN_NO_IRC : 0u) |
                             (!hurt ? 0u : hurt[0] == '0' ? FPVOS_RXGAIN_HURT0 : hurt[0] == '1' ? FPVOS_RXGAIN_HURT1 : FPVOS_RXGAIN_HURT0 | FPVOS_RXGAIN_HURT1);
    int faded = 0, gapped = 0;
    join_ctx *c = k->c;
    if (without) {
        pthread_mutex_lock(&c->a_mu);
        c->gain_bench = without;
        c->gain_req = 1;
        pthread_mutex_unlock(&c->a_mu);
    }
    uint64_t t_status = join_now_us(), t_anchor = t_status;
    k->last_osd = k->video_t0 = t_status;
    k->falls = __atomic_load_n(&c->falls, __ATOMIC_RELAXED);
    {
        fpvos_rx_stats st; /* this thread starts anew every epoch, the counters go on */
        pthread_mutex_lock(&c->rx_mu);
        fpvos_rx_get_stats(c->rx, &st);
        pthread_mutex_unlock(&c->rx_mu);
        k->osd_bytes = st.video_bytes;
        for (int i = 0; i < FPVOS_RATE_STATS; i++) { k->osd_blocks += st.coded_blocks[i]; k->osd_bad += st.coded_bad[i]; }
    }
    while (!k->stop && !g_stop && !c->halt) {
        usleep(50000);
        uint64_t now = join_now_us();
        if (c->session) join_menu_act(c), join_bind_tick(c);
        if (c->ring_path && c->ring_on) {
            char stop[512];
            snprintf(stop, sizeof stop, "%s.stop", c->ring_path);
            if (access(stop, F_OK) == 0) join_ring_flush(c, "stop file");
        }
        if (c->secs && now - k->t0 >= (uint64_t)c->secs * 1000000u) {
            g_stop = 1; /* --seconds elapsed: end the duplex stream now, not at the epoch boundary */
            break;
        }
        join_peek_write(c);
        s2_sched_tlm t = c->tlm;
        /* (a wider signal begins at another time and cannot be read: the replies keep to what was, until the link is lost and
         * the signal back at 5 MHz) */
        pthread_mutex_lock(&c->s_mu);
        const int blind = c->probe_width && !c->link.login && (c->probe == PROBE_UP || c->probe == PROBE_BACK);
        pthread_mutex_unlock(&c->s_mu);
        const double late = blind && now - c->probe_t0 >= PROBE_WIDTH_US &&
                            (c->probe == PROBE_UP || now - c->probe_back < PROBE_WIDTH_US) ? PROBE_LATE_US : 0.0;
        const int moved = late != c->probe_late;
        if (moved) printf("join: probe: replies %.0f us later from now on\n", late);
        if (moved && c->probe_width >= 20) {
            pthread_mutex_lock(&c->a_mu);
            c->wide_req = late == 0.0 ? 1 : c->probe_width == 40 ? 3 : 2;
            pthread_mutex_unlock(&c->a_mu);
        }
        /* When the replies are due: from our rhythm until the modem follows the bursts, then it times them itself (ap_fpvos.c) */
        const int ours = !(c->track & S2_FIQ_TRACK_REPLIES);
        if (c->tlm_valid && t.enabled && (moved || (ours && !blind && now - t_anchor >= 1000000u))) {
            t_anchor = now;
            c->ul_us += late - c->probe_late;
            c->probe_late = late;
            uint32_t tx = 0u, fr = 0u;
            pthread_mutex_lock(&c->rx_mu);
            const ar8030_rhythm_tracker *rt = fpvos_rx_rhythm(c->rx);
            double cyc = rt ? rt->cycle_ticks : 0.0;
            int64_t near64 = 0;
            int ok = join_predict(c, t.next_tx, 0, &tx, &fr) == 0;
            /* only from a fresh rhythm: then any error is real, however large, and is corrected */
            ok = ok && rt && fpvos_rx_unwrap_now(c->rx, t.next_tx, &near64) == 0 &&
                 (moved || near64 - rt->last_tick64 < (int64_t)(200000.0 * JOIN_TICKS_PER_US));
            pthread_mutex_unlock(&c->rx_mu);
            int64_t d = ((int64_t)tx - (int64_t)t.next_tx + JOIN_WRAP) % JOIN_WRAP;
            if (d >= JOIN_WRAP / 2) d -= JOIN_WRAP;
            double dd = (double)d + ((double)fr - (double)t.next_frac) / 256.0;
            if (ok && cyc > 0.0) c->ul_meas_us = c->ul_us - dd / JOIN_TICKS_PER_US;
            /* Once the bridge follows the bursts it needs one more to know when the replies are due, and times them itself */
            const int hand_over = ours && c->track >= 40u;
            if (ok && (fabs(dd) > 0.5 * JOIN_TICKS_PER_US || hand_over)) {
                if (fabs(dd) > 50.0 * JOIN_TICKS_PER_US)
                    printf("join: reply timing was %+.0f us off, corrected\n", -dd / JOIN_TICKS_PER_US);
                pthread_mutex_lock(&c->a_mu);
                c->anchor_tx = tx;
                c->anchor_frac = fpvos_sched_anchor_word(fr, (uint32_t)llround(cyc * 256.0));
                c->anchor_req = 1;
                pthread_mutex_unlock(&c->a_mu);
            }
        }

        uint32_t aus = __atomic_load_n(&c->video_aus, __ATOMIC_RELAXED);
        pthread_mutex_lock(&c->s_mu);
        const int login = c->link.login || !c->link.have_air;
        const uint32_t logins = c->link.logins;
        const int unpaired = c->pairing && !c->link.links;
        pthread_mutex_unlock(&c->s_mu);

        if (c->rate.on) {
            fpvos_rx_stats rs;
            pthread_mutex_lock(&c->rx_mu);
            fpvos_rx_get_stats(c->rx, &rs);
            pthread_mutex_unlock(&c->rx_mu);
            /* The modem chooses the rate, here is what it says of it */
            const int was = c->rate.target;
            const uint32_t report = __atomic_load_n(&c->rate_report, __ATOMIC_RELAXED);
            const uint8_t falls = __atomic_load_n(&c->falls, __ATOMIC_RELAXED);
            c->rate.target = (int)(report & 0xfu) - 1;
            c->rate.received = report >> 24 & 1u ? (int)(report >> 4 & 0xfu) - 1 : c->probe_rate.received; /* (its policy is off for a probe) */
            if ((uint16_t)((report >> 8) - k->requests) < 0x8000u) c->rate.requests += (uint16_t)((report >> 8) - k->requests); /* (else it began anew) */
            k->requests = (uint16_t)(report >> 8);
            if (falls != k->falls) {
                if (was > 0) {
                    printf("join: rate: the modem has left MCS %d\n", k_fpvos_rate[was].mcs);
                    k->fell_from = was;
                    k->fell_at = now;
                }
                k->falls = falls;
            }
            if (c->width) join_width(c, now, &rs, !login);
            const int probes = c->probe && !login && join_probe(c, now, &rs);
            pthread_mutex_lock(&c->s_mu);
            /* the menu's limit only lowers, and only what is chosen automatically */
            const int limit = c->rate.automatic && c->max_mcs ? fpvos_rate_index(c->max_mcs) : -1;
            const int most = limit >= 0 && limit < c->rate.max ? limit : c->rate.max;
            c->policy_want = (int)(FPVOS_POLICY(!probes, c->rate.automatic, most, 0) | FPVOS_POLICY_PROFILE(c->profile));
            pthread_mutex_unlock(&c->s_mu);
            if (k->fell_from && c->rate.received != k->fell_from) {
                printf("join: rate: receiving MCS %d %u ms later\n", c->rate.received >= 0 ? k_fpvos_rate[c->rate.received].mcs : -99,
                       (unsigned)((now - k->fell_at) / 1000u));
                k->fell_from = 0;
            }
            if (c->rate.target != was && c->rate.target >= 0)
                printf("join: rate: MCS %d wanted, receiving MCS %d\n", k_fpvos_rate[c->rate.target].mcs,
                       c->rate.received >= 0 ? k_fpvos_rate[c->rate.received].mcs : -99);
        }

        join_gap_report(c);
        join_fall_report(c);
        /* FPVOS_GAP=blind|mute|shift:MS[:S] (bench): from S on every 4 s for that long; blindN: every second, N bursts each time. What
         * it does is in fpvos_rx_gain.h */
        const int gap_now = gap_us && now - fade_t0 >= gap_from && (now - fade_t0 - gap_from) % (gap_n ? 1000000u : 4000000u) < gap_us;
        if (gap_now != gapped) {
            gapped = gap_now;
            pthread_mutex_lock(&c->a_mu);
            c->gain_bench = without | (gap_now ? gap[0] == 'b' ? FPVOS_RXGAIN_BLIND | gap_n : gap[0] == 'm' ? FPVOS_RXGAIN_MUTE : FPVOS_RXGAIN_SHIFT : 0u);
            c->gain_req = 1;
            pthread_mutex_unlock(&c->a_mu);
            printf("join: bench: %s %s, %u replies so far\n", gap, gap_now ? "begins" : "ends", t.fires);
        }
        /* FPVOS_FADE=MS[:S] (bench): from S on every 3 s nothing is received for that long, the gain being as low as it goes */
        const int fade_now = fade_us && now - fade_t0 >= fade_from && (now - fade_t0) % 3000000u < fade_us;
        if (fade_now != faded && c->gain_ant < 2u) {
            fpvos_rx_stats fs;
            pthread_mutex_lock(&c->rx_mu);
            fpvos_rx_get_stats(c->rx, &fs);
            pthread_mutex_unlock(&c->rx_mu);
            faded = fade_now;
            pthread_mutex_lock(&c->a_mu);
            c->gain_down = faded ? 43u : S2_RXGAIN_AUTO;
            c->gain_req = 1;
            pthread_mutex_unlock(&c->a_mu);
            printf("join: fade %s: bursts=%llu searching=%llu fires=%u replies %s\n", faded ? "begins" : "ends", (unsigned long long)fs.bursts_locked,
                   (unsigned long long)fs.slots_seek, t.fires, t.enabled ? "on" : "muted");
        }
        /* FPVOS_GAIN_RAMP=MS (bench): from 9 s on, 2 dB further down every MS, to the lowest gain; 1 s there, then as usual */
        if (k->ramp_ms && c->gain_ant < 2u && now - k->ramp_t0 >= 9000000u) {
            if (!k->ramp_from) k->ramp_from = 1u + (c->gain_tlm[0] >> 24 & 0x7fu);
            const uint32_t want = k->ramp_from - 1u + (uint32_t)((now - k->ramp_t0 - 9000000u) / 1000u) / k->ramp_ms;
            const uint32_t down = want <= 43u ? want : want <= 43u + 1000u / k->ramp_ms ? 43u : S2_RXGAIN_AUTO;
            if (down != c->gain_down) {
                fpvos_rx_stats rs;
                pthread_mutex_lock(&c->rx_mu);
                fpvos_rx_get_stats(c->rx, &rs);
                pthread_mutex_unlock(&c->rx_mu);
                printf("join: ramp: %d steps, before: %.1f passes, receiving MCS %d\n", down == S2_RXGAIN_AUTO ? -1 : (int)down,
                       rs.halves > k->halves ? (double)(rs.passes - k->passes) / (double)(rs.halves - k->halves) : -1.0,
                       c->rate.received >= 0 ? k_fpvos_rate[c->rate.received].mcs : -99);
                k->halves = rs.halves;
                k->passes = rs.passes;
                pthread_mutex_lock(&c->a_mu);
                c->gain_down = down;
                c->gain_req = 1;
                pthread_mutex_unlock(&c->a_mu);
            }
        }

        /* The keyframe asked for at the login can get lost, and with intra refresh no other follows: ask while video
         * arrives without a picture. Also ask for the one that join_on_au() waits for. */
        pthread_mutex_lock(&c->au_mu);
        const int wait_key = c->au_wait_key != 0u;
        pthread_mutex_unlock(&c->au_mu);
        if (wait_key && !login && now - k->last_ask >= JOIN_KEY_EVERY_US) {
            k->last_ask = now;
            pthread_mutex_lock(&c->s_mu);
            c->key_runs++;
            fpvos_link_ask_keyframe(&c->link);
            pthread_mutex_unlock(&c->s_mu);
            printf("join: the decoder fell behind: asking for a keyframe (%u)\n", c->key_runs);
        }
        join_key(c, now);
        /* The modem asks by itself for what it sees: a gap that is over, a narrower link (fpvos_reply_loop.h) */
        const uint32_t keys = __atomic_load_n(&c->keys_report, __ATOMIC_RELAXED);
        if ((keys ^ c->keys_was) & 0xffu) {
            const uint32_t n = (keys - c->keys_was) & 0xffu;
            k->last_ask = now;
            pthread_mutex_lock(&c->s_mu);
            c->key_runs += n;
            if (c->key.broken) c->key.asked = now, c->key.asks++; /* (not once more for the same from here) */
            pthread_mutex_unlock(&c->s_mu);
            printf("join: some was lost: the modem has asked for a keyframe (%u); blocks mended %u, given up %u, damaged copies let be %u\n",
                   c->key_runs, keys >> 8 & 0xffu, keys >> 16 & 0xffu, keys >> 24);
        }
        c->keys_was = keys;
        if (login) k->up_t0 = 0u;
        else join_up(c, k, now);
        if (c->mode.width && !login) join_mode(c, k, now);
        if (!login && now - k->enc_us >= 5000000u) {
            k->enc_us = now;
            pthread_mutex_lock(&c->rx_mu);
            const ar8030_air_times *t = fpvos_rx_air_times(c->rx);
            const unsigned enc = t ? t->encoded_us : 0u, sent = t ? t->sent_us : 0u;
            pthread_mutex_unlock(&c->rx_mu);
            if (sent) printf("join: video: %.1f ms from capture to encoded, %.1f ms to the radio\n", enc / 1e3, sent / 1e3);
        }
        if (login) k->video_t0 = now;
        if (!login && now - k->last_key >= JOIN_KEY_EVERY_US) {
            fpvos_rx_stats ks;
            pthread_mutex_lock(&c->rx_mu);
            fpvos_rx_get_stats(c->rx, &ks);
            pthread_mutex_unlock(&c->rx_mu);
            uint64_t vb = ks.video_bytes - k->last_vbytes;
            /* After one with an error the decoder shows the others too, but each refers to it */
            uint32_t good = 0u, seen = 0u, given = 0u, err = 0u;
            if (c->vout) fpvos_video_stats(c->vout, &good, &seen, &given, &err);
            const int spoilt = seen - k->seen >= 5u && good == k->good;
            k->good = good;
            k->seen = seen;
            k->last_vbytes = ks.video_bytes;
            k->last_key = now;
            if (vb >= JOIN_KEY_MIN_BYTES) k->video_t0 = now, k->video_asks = 0u;
            if (now - k->video_t0 >= JOIN_VIDEO_EVERY_US) { /* all replies with the command can get lost */
                k->video_t0 = now;
                pthread_mutex_lock(&c->s_mu);
                fpvos_link_ask_video(&c->link);
                pthread_mutex_unlock(&c->s_mu);
                printf("join: linked but no video: asking for it again\n");
                join_camera(c, k);
            }
            /* a picture may have come since `now` was read */
            if ((spoilt && now - k->last_ask >= JOIN_KEY_EVERY_US / 2u) || (vb >= JOIN_KEY_MIN_BYTES &&
                (int64_t)(now - __atomic_load_n(&c->last_video_us, __ATOMIC_RELAXED)) >= (int64_t)JOIN_KEY_EVERY_US)) {
                k->last_ask = now;
                pthread_mutex_lock(&c->s_mu);
                c->key_runs++;
                fpvos_link_ask_keyframe(&c->link);
                pthread_mutex_unlock(&c->s_mu);
                printf("join: %s: asking for a keyframe (%u)\n", spoilt ? "pictures with errors" : "video but no picture", c->key_runs);
            }
        }

        if (c->session) join_lead_tick(c, !login && !unpaired);

        if (c->session && now - k->hud_us >= JOIN_HUD_VALUES_US) {
            k->hud_us = now;
            join_hud_values(c, !login && !unpaired, k->hud_kbps, k->hud_quality, k->hud_fps);
        }

        if (now - t_status >= 1000000u) {
            t_status = now;
            fpvos_rx_stats st;
            pthread_mutex_lock(&c->rx_mu);
            fpvos_rx_get_stats(c->rx, &st);
            char notes[1200];
            const size_t noted = fpvos_rx_order_notes(c->rx, &k->notes, notes, sizeof notes);
            pthread_mutex_unlock(&c->rx_mu);
            if (noted) printf("join: blocks (number/half):%s\n", notes);
            join_ring_when_bad(c, &st, k->last_coded);
            /* Never keep transmitting blind: stop once no bursts arrive on the air unit's rhythm.
             * Decoded blocks are not required (the air unit may send something we cannot read). Our
             * own leakage can look like bursts, but not on rhythm, so demand a tight lock. */
            if (c->heard_us == 0u || (st.bursts_locked != c->heard_n && st.rhythm_locked && st.rms_us < 5.0)) {
                c->heard_n = st.bursts_locked;
                c->heard_us = now;
            } else if ((c->live_tx || c->session) && !c->free_run && now - c->heard_us > JOIN_LOST_US) { /* receive only too */
                printf("join: air unit lost for %u s, stopping%s\n", (unsigned)(JOIN_LOST_US / 1000000u), c->live_tx ? " TX" : "");
                fflush(stdout);
                if (c->session) join_relink(c, unpaired ? RELINK_BIND : RELINK_LOST); /* it goes on pairing until it was taken */
                else c->end = unpaired ? FPVOS_END_NO_AIR_UNIT : FPVOS_END_LOST, g_stop = 1;
                break;
            }
            /* FPVOS_JOIN_DUMP=FILE: bursts on rhythm but nothing decoded for ~2 s -> record 80 ms, up to 3 times.
             * With --free-run or FPVOS_JOIN_DUMP_NOW: record once, to compare our own TX leakage with the
             * intended replies (and, with an air unit, with its burst). */
            uint32_t dec = c->beacons + c->mac_pkts + aus;
            k->idle_s = (dec == k->last_dec && st.bursts_locked != k->last_lk) ? k->idle_s + 1u : 0u;
            k->last_dec = dec;
            k->last_lk = st.bursts_locked;
            int own = c->free_run || getenv("FPVOS_JOIN_DUMP_NOW") != NULL;
            if (own && t.fires > 50u && c->dump_cnt == 0u) k->idle_s = 2u;
            if (k->idle_s >= 2u && c->dump_path && c->dump_left == 0u && c->dump_cnt < 3u) {
                c->dump_cnt++;
                k->idle_s = 0u;
                printf("join: %s: recording to %s\n", own ? "own TX" : "bursts on rhythm but nothing decoded",
                       c->dump_path);
                __atomic_store_n(&c->dump_left, 80u, __ATOMIC_RELEASE);
            }
            uint64_t blocks = 0u, bad = 0u;
            for (int i = 0; i < FPVOS_RATE_STATS; i++) { blocks += st.coded_blocks[i]; bad += st.coded_bad[i]; }
            const double secs = (double)(now - k->last_osd) / 1e6;
            const int kbps = (int)((double)(st.video_bytes - k->osd_bytes) * 8e-3 / secs + 0.5);
            const int quality = fpvos_rate_quality(blocks - k->osd_blocks, bad - k->osd_bad);
            k->last_osd = now;
            k->osd_bytes = st.video_bytes;
            k->osd_blocks = blocks;
            k->osd_bad = bad;
            /* a session shows DJI's UI all the time, without its O4 parts (preload/stock_osd.c): its menus work */
            const int osd = fpvos_osd_link_tick(&c->osd, kbps, quality);
            /* with a HUD its thread says when DJI's UI shows: else DJI's battery is over it */
            if (!__atomic_load_n(&c->hud_on, __ATOMIC_ACQUIRE)) fpvos_video_show_ui(c->vout, osd || c->session);
            if (c->session) {
                const int level = (quality + 24) / 25;
                if (level != c->level && now - c->level_us >= JOIN_LEVEL_US) {
                    c->level = level;
                    c->level_us = now;
                }
                if (aus != c->aus_seen) c->aus_seen = aus, c->aus_us = now;
                char what[80];
                const int stopped = aus && now - c->aus_us >= JOIN_NO_VIDEO_US;
                int n = snprintf(what, sizeof what, "%s", stopped ? "No video from air unit" : c->pairing ? "Paired, video" : "Video");
                if (st.air.count && st.air.temp_c != AR8030_NO_TEMP) snprintf(what + n, sizeof what - (size_t)n, ", %d \xc2\xb0""C", st.air.temp_c);
                if (aus) join_status(c, stopped ? "amber" : "green", what, stopped ? "No video" : "Video", c->level);
                else if (unpaired) join_status(c, "amber", JOIN_PRESS, "Pairing", -1);
                else join_status(c, "amber", "Linking", "Linking", -1);
                fpvos_session_log_cap();
                join_print_load(now);
                join_width_setting(c);
                join_rate_setting(c);
                join_air(c, !login && !unpaired, now);
                join_menu(c, !login && !unpaired);
                if (!g_stop && !c->halt) join_place(c, !login && !unpaired);
                join_menu_tick(c, !login && !unpaired);
                uint32_t pictures = 0u;
                if (c->vout) fpvos_video_stats(c->vout, NULL, &pictures, NULL, NULL);
                k->hud_kbps = kbps, k->hud_quality = quality;
                k->hud_fps = (int)((double)(pictures - k->hud_pictures) / secs + 0.5);
                k->hud_pictures = pictures;
            } else if (getenv("FPVOS_AIR")) { /* bench: the settings' width and power also without a session */
                join_width_setting(c);
                join_rate_setting(c);
                join_air(c, 1, now);
            }
            join_power(c, &st);
            uint32_t shown = 0u, verr = 0u;
            if (c->vout) fpvos_video_stats(c->vout, NULL, &shown, NULL, &verr);
            char gstr[96], sstr[40], astr[96];
            join_air_text(&st.air, astr, sizeof astr);
            if (c->comb_ants == 4) {
                snprintf(gstr, sizeof gstr, "-%u/-%u/-%u/-%u",
                         2u * (c->gain_tlm[0] >> 24 & 0x7fu), 2u * (c->gain_tlm[1] >> 24 & 0x7fu),
                         2u * (c->gain_tlm[2] >> 24 & 0x7fu), 2u * (c->gain_tlm[3] >> 24 & 0x7fu));
                snprintf(sstr, sizeof sstr, "%u/%u/%u/%u%s%x",
                         (c->comb_tlm & 0xffffu) * 100u >> 15, (c->comb_tlm >> 16) * 100u >> 15,
                         (c->comb_tlm2 & 0xffffu) * 100u >> 15, (c->comb_tlm2 >> 16) * 100u >> 15,
                         c->comb_excl ? " excl=" : "", c->comb_excl);
                if (!c->comb_excl) sstr[strlen(sstr) - 1] = '\0';
            } else {
                snprintf(gstr, sizeof gstr, "-%u/-%u",
                         2u * (c->gain_tlm[0] >> 24 & 0x7fu), 2u * (c->gain_tlm[1] >> 24 & 0x7fu));
                snprintf(sstr, sizeof sstr, "%u/%u",
                         (c->comb_tlm & 0xffffu) * 100u >> 15, (c->comb_tlm >> 16) * 100u >> 15);
            }
            const uint32_t changes = c->gain_changes; /* each antenna's level in dB, and the changes since the last line */
            for (int a = 0; a < (c->comb_ants == 4 ? 4 : 2); a++)
                snprintf(gstr + strlen(gstr), sizeof gstr - strlen(gstr), "%s%u", a ? "/" : " level=", c->gain_tlm[a] >> 8 & 0xffu);
            snprintf(gstr + strlen(gstr), sizeof gstr - strlen(gstr), " changes=%u", changes - k->gain_changes);
            k->gain_changes = changes;
            printf("join: t=%3llus %s seq=%u | fire=%u miss=%u late=%u wd=%u wait=%u slots=%u/%u | "
                   "ul=%.1f au=%u bcn=%u peer=%08x mac=%u %s T=%.2fus rms=%.2fus ovf=%u logins=%u bursts=%llu/%llu miss=%llu vbytes=%llu shown=%u vdrop=%u verr=%u peak=%.0f gain=%s sum=%s bad=%llu/%llu,%llu/%llu,%llu/%llu,%llu/%llu,%llu/%llu passes=%.1f base=%llu/%llu,%llu/%llu gaps=%llu late=%llu again=%llu mended=%llu bins=%llu words=%llu/%llu track=%u%s link=%dkbps/%d%% ask=%u falls=%u air=%s\n",
                   (unsigned long long)((now - k->t0) / 1000000u), login ? "LOGIN" : "LINK",
                   t.consume_seq, t.fires, t.misses, t.late, t.wd_trips, t.last_wait,
                   t.slot_state[0], t.slot_state[1], c->ul_meas_us, aus, c->beacons, c->ap_peer, c->mac_pkts,
                   st.rhythm_locked ? "LOCK" : "unlk", st.cycle_us, st.rms_us, c->rxq_ovf, logins,
                   (unsigned long long)st.bursts_locked, (unsigned long long)st.bursts_detected,
                   (unsigned long long)st.bursts_missing, (unsigned long long)st.video_bytes, shown, c->au_drops, verr,
                   st.bursts_locked > k->peak_n ? (double)(st.peak_sum - k->peak_sum) / (double)(st.bursts_locked - k->peak_n) : 0.0,
                   gstr, sstr,
                   (unsigned long long)st.coded_bad[0], (unsigned long long)st.coded_blocks[0],
                   (unsigned long long)st.coded_bad[1], (unsigned long long)st.coded_blocks[1],
                   (unsigned long long)st.coded_bad[2], (unsigned long long)st.coded_blocks[2],
                   (unsigned long long)st.coded_bad[3], (unsigned long long)st.coded_blocks[3],
                   (unsigned long long)st.coded_bad[4], (unsigned long long)st.coded_blocks[4],
                   st.halves > k->halves_n ? (double)(st.passes - k->passes_sum) / (double)(st.halves - k->halves_n) : 0.0,
                   (unsigned long long)st.coded_bad[5], (unsigned long long)st.coded_blocks[5],
                   (unsigned long long)st.coded_bad[6], (unsigned long long)st.coded_blocks[6],
                   (unsigned long long)st.mac_missing, (unsigned long long)st.mac_late, (unsigned long long)st.mac_resent, (unsigned long long)st.mac_mended,
                   (unsigned long long)st.slots_bins, (unsigned long long)st.slots_words, (unsigned long long)st.slots_ok,
                   c->track & ~S2_FIQ_TRACK_REPLIES, c->track & S2_FIQ_TRACK_REPLIES ? "+replies" : "",
                   kbps, quality, c->rate.requests, k->falls, astr);
            join_latency_status(c);
            if (st.slots_wide) {
                uint32_t h[16];
                memcpy(h, c->burst_head, sizeof h);
                const uint32_t now0 = c->correct[0], now1 = c->correct[1];
                const uint32_t jobs = ((now1 >> 20) - (k->correct[1] >> 20)) & 0xfffu; /* (in this second) */
                printf("join: wide: %u MHz %u dB over the noise slots=%llu halves=%llu taken=%u missed=%u finds=%u again=%u late=%+.2f carrier=%+.1f Hz place=%u lag=%u power=%u/%u over=%x state=%u longest=%u us, correction jobs %u of %.0f us and %.2f passes\n", h[6] & 0xffu, h[15] >> 24,
                       (unsigned long long)st.slots_wide, (unsigned long long)st.halves_wide, h[5], h[9] & 0xffffu, h[9] >> 16 & 0xffu, h[9] >> 24, (int32_t)h[10] / 16.0,
                       (int32_t)h[8] / 4294967296.0 * 11.2e6 * ((h[6] & 0xffu) == 40u ? 4.0 : (h[6] & 0xffu) == 20u ? 2.0 : 1.0) + 480062.5,
                       h[11] & 0xfffffu, h[11] >> 20, h[12], h[13], h[14] & 0xffffffu, h[14] >> 24 & 15u, (unsigned)((h[15] & 0xffffffu) / 123u),
                       jobs, jobs ? (now0 - k->correct[0]) / 122.88 / jobs : 0.0, jobs ? (double)(((now1 & 0xfffffu) - (k->correct[1] & 0xfffffu)) & 0xfffffu) / jobs : 0.0);
                const uint32_t bend = c->burst_bend; /* fpvos_bend.h */
                if ((h[6] & 0xffu) >= 20u) printf("join: wide: peaks squashed by %.2f%s, phase within a symbol %s\n", (int16_t)bend / 4096.0, bend >> 16 & 1u ? " (corrected)" : "",
                                                  bend >> 24 ? "corrected" : "left as it is");
                const uint32_t hu = c->hurt[0], took = c->hurt[1];
                if (hu) printf("join: bench: made unreadable and come again: first halves %u, %u (%.1f blocks later), second halves %u, %u (%.1f)\n", hu & 0xffu, hu >> 8 & 0xffu,
                               hu >> 8 & 0xffu ? (double)(took & 0xffffu) / (hu >> 8 & 0xffu) : 0.0, hu >> 16 & 0xffu, hu >> 24, hu >> 24 ? (double)(took >> 16) / (hu >> 24) : 0.0);
                k->correct[0] = now0;
                k->correct[1] = now1;
            }
            k->peak_n = st.bursts_locked;
            k->peak_sum = st.peak_sum;
            k->halves_n = st.halves;
            k->passes_sum = st.passes;
            if (!k->clip_told && st.bursts_locked > 100u && st.bursts_clipped * 2u > st.bursts_locked) {
                k->clip_told = 1;
                const uint32_t d0 = c->gain_tlm[0] >> 24 & 0x7fu, d1 = c->gain_tlm[1] >> 24 & 0x7fu;
                const int at_floor = (d0 >= FPVOS_GAIN_MAX_DOWN || d1 >= FPVOS_GAIN_MAX_DOWN);
                const char *hint = c->gain_ant >= 2u ? "try --ant=1"
                                 : at_floor ? "RFIC at max attenuation: increase antenna separation"
                                 : "the gain control should have prevented it";
                printf("join: warning: the receiver is overdriven (%llu of %llu bursts clipped, gain=-%u/-%u dB): %s\n",
                       (unsigned long long)st.bursts_clipped, (unsigned long long)st.bursts_locked,
                       2u * d0, 2u * d1, hint);
            }
            fflush(stdout);
        }
    }
    if (g_stop) c->halt = 1; /* also with no blocks coming */
    return NULL;
}

/* A few rounds in which the modem looks for the air unit by itself, if its symbols 0 are known. 1: it follows the bursts, and
 * will find them again after a loss. Else the receiver is back at samples; -1: they are not known. */
static int join_seek(join_ctx *c, uint32_t sel, int tries, int *err, uint32_t *slots) {
    const uint64_t t0 = join_now_us();
    fpvos_rx_stats was, st;
    int found = 0;
    pthread_mutex_lock(&c->rx_mu);
    const int known = fpvos_rx_takes_resampled(c->rx) && fpvos_rx_use_search(c->rx, 1);
    if (known) fpvos_rx_use_bins(c->rx, FPVOS_RX_WORDS);
    fpvos_rx_get_stats(c->rx, &was);
    pthread_mutex_unlock(&c->rx_mu);
    if (!known) {
        printf("join: this air unit is not known yet, starting from samples\n");
        return -1;
    }
    for (int i = 0; !found && !g_stop && !c->halt && i < tries; i++) {
        uint32_t got = 0u;
        *err = s2_bridge_stream_duplex(sel | S2_STREAM_F_DDC, JOIN_SEEK_FRAMES, join_lock_cb, c, join_order_cb, c, &c->halt, &got, 3000);
        *slots += got;
        if (*err != 0) break;
        usleep(5000);
        pthread_mutex_lock(&c->rx_mu);
        fpvos_rx_get_stats(c->rx, &st);
        found = fpvos_rx_rhythm(c->rx)->locked && st.bursts_locked > was.bursts_locked;
        fpvos_rx_use_bins(c->rx, FPVOS_RX_WORDS); /* every stream needs its order */
        pthread_mutex_unlock(&c->rx_mu);
    }
    pthread_mutex_lock(&c->rx_mu);
    fpvos_rx_get_stats(c->rx, &st);
    if (!found) (void)fpvos_rx_use_search(c->rx, 0), fpvos_rx_use_bins(c->rx, FPVOS_RX_SAMPLES);
    pthread_mutex_unlock(&c->rx_mu);
    printf("join: the modem %s after %.0f ms: %llu blocks of searching, %llu with data, %llu bursts\n", found ? "has the air unit" : "found nothing",
           (double)(join_now_us() - t0) / 1000.0, (unsigned long long)(st.slots_seek - was.slots_seek),
           (unsigned long long)(st.slots_words - was.slots_words), (unsigned long long)(st.bursts_locked - was.bursts_locked));
    return found;
}

/* The link is on this channel from now on. s_mu is held, or nothing runs yet. */
static void join_on_channel(join_ctx *c, uint8_t channel) {
    c->channel = c->link.channel = channel; /* join_place() keeps it: no file is written on this thread */
}

/* Between streams: listen on another channel */
static int join_tune(join_ctx *c, int channel) {
    s2_rx_stats st;
    if (s2_bridge_tune_5g((uint32_t)fpvos_ch_mhz(channel), 0x104u, &st, 5000) != 0) return -1;
    pthread_mutex_lock(&c->s_mu);
    join_on_channel(c, (uint8_t)channel);
    c->on_air = 0u; /* said before that */
    pthread_mutex_unlock(&c->s_mu);
    return 0;
}

/* AUTO: how loud each channel is, before the link. The gain settles first; then the radio's own measure of a millisecond now and then. */
#define LEVEL_SETTLE_US 90000u
#define LEVEL_EVERY_US  8000u
#define LEVEL_TIMES     16
static int join_float_cmp(const void *a, const void *b) {
    const float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}
static void join_levels(join_ctx *c) {
    const int from = c->channel;
    c->levels.known = 0;
    for (int i = 0; i < FPVOS_NCH && !g_stop; i++) {
        float p[LEVEL_TIMES], sum = 0.0f, low = 0.0f;
        int n = 0;
        if (join_tune(c, FPVOS_CH[i].index) != 0) return;
        usleep(LEVEL_SETTLE_US);
        for (int k = 0; k < LEVEL_TIMES; k++) {
            struct fpvos_l1c_mbox mb;
            usleep(LEVEL_EVERY_US);
            if (s2_bridge_read_shm((uint32_t)TG_S2DSP_L1C_DTCM_GLOBAL, &mb, sizeof mb, 1000) != 0) return;
            if (mb.rx_power[0] == 0u || mb.rx_power[1] == 0u) continue; /* it is just being measured */
            p[n] = 1e-3f;
            for (int a = 0; a < 2; a++) {
                const float by = powf(10.0f, 0.2f * (float)mb.gain_idx[a]); /* 2 dB less gain a step */
                p[n] += (float)mb.rx_power[a] * by;
            }
            sum += p[n++];
        }
        if (n < LEVEL_TIMES / 2) {
            (void)join_tune(c, from);
            return;
        }
        qsort(p, (size_t)n, sizeof *p, join_float_cmp);
        for (int k = 0; k < n / 4; k++) low += p[k];
        c->levels.mean[i] = 10.0f * log10f(sum / (float)n);
        c->levels.low[i] = 10.0f * log10f(low / (float)(n / 4));
    }
    if (join_tune(c, from) != 0 || g_stop) return;
    c->levels.known = 1;
    printf("join: channel: how loud, on average / when quiet:");
    for (int i = 0; i < FPVOS_NCH; i++) printf(" %d MHz %.1f/%.1f dB%s", FPVOS_CH[i].mhz, (double)c->levels.mean[i], (double)c->levels.low[i], i + 1 < FPVOS_NCH ? "," : "\n");
}

/* Everything about the last link is forgotten: as when the program starts. What the goggles themselves show, record and
 * have set stays. Nothing streams, and the receiver has nothing queued. */
static void join_run_reset(join_ctx *c, const join_ctx *fresh) {
#define AS_NEW(f) memcpy(&c->f, &fresh->f, sizeof c->f)
    pthread_mutex_lock(&c->s_mu);
    AS_NEW(refused); AS_NEW(key); AS_NEW(rate); AS_NEW(probe_rate); AS_NEW(max_mcs); AS_NEW(profile);
    AS_NEW(tlm); AS_NEW(tlm_valid); AS_NEW(track); AS_NEW(next_seq); AS_NEW(slot_for); AS_NEW(air_id); AS_NEW(burst_for); AS_NEW(burst_row);
    AS_NEW(say_step); AS_NEW(say_at); AS_NEW(say_no); AS_NEW(say_done); AS_NEW(say_again); AS_NEW(say_kind); AS_NEW(say_count);
    AS_NEW(say_msg); AS_NEW(say_one); AS_NEW(say_us); AS_NEW(say_t0); AS_NEW(say_login); AS_NEW(say_rates); AS_NEW(say_pwrs);
    AS_NEW(policy_want); AS_NEW(say_policy); AS_NEW(rate_report); AS_NEW(say_asks); AS_NEW(widths_want); AS_NEW(say_widths);
    AS_NEW(air_most); AS_NEW(say_most); AS_NEW(air_fixed); AS_NEW(say_fixed); AS_NEW(air_said); AS_NEW(say_said);
    AS_NEW(pwr_report); AS_NEW(pwr_was); AS_NEW(pwr_halves); AS_NEW(pwr_passes);
    AS_NEW(width_report); AS_NEW(width_was); AS_NEW(width_since); AS_NEW(width_halves); AS_NEW(width_passes); AS_NEW(width_narrow); AS_NEW(width_seek);
    AS_NEW(keys_report); AS_NEW(keys_was); AS_NEW(say_key); AS_NEW(shifts); AS_NEW(falls); AS_NEW(packet); AS_NEW(last_pkt_us);
    AS_NEW(air); AS_NEW(burst_head); AS_NEW(burst_bend); AS_NEW(burst_us); AS_NEW(gap); AS_NEW(falls_kept); AS_NEW(falls_due);
    AS_NEW(heard_n); AS_NEW(heard_us); AS_NEW(on_air); AS_NEW(hops); AS_NEW(ap_peer); AS_NEW(place); AS_NEW(move_ch); AS_NEW(move_wait);
    AS_NEW(then_wait); AS_NEW(lead_sent); AS_NEW(lead_holding); AS_NEW(strips_asked_us); AS_NEW(ul_meas_us);
    pthread_mutex_unlock(&c->s_mu);
    pthread_mutex_lock(&c->a_mu);
    AS_NEW(anchor_req); AS_NEW(wide_req); AS_NEW(gain_req);
    c->order_tail = c->order_head;
    pthread_mutex_unlock(&c->a_mu);
#undef AS_NEW
    pthread_mutex_lock(&c->menu_mu);
    const int rec_s = c->hud_data.rec_s; /* a recording goes on */
    c->menu_linked = 0;
    memset(&c->menu_air, 0, sizeof c->menu_air);
    c->menu_air.temp_c = AR8030_NO_TEMP;
    c->menu_air.low_power = c->menu_air.camera_off = c->menu_air.low_setting = -1;
    c->fc_armed = -1;
    memset(&c->osd_screen, 0, sizeof c->osd_screen);
    c->osd_seq++;
    c->hud_data = fpvos_hud_none();
    c->hud_data.channel = c->channel, c->hud_data.width_mhz = 5, c->hud_data.rec_s = rec_s;
    pthread_mutex_unlock(&c->menu_mu);
    pthread_mutex_lock(&c->au_mu); /* the decoder keeps its last picture until a keyframe of the new link */
    c->au_anew = 1;
    c->au_wait_key = 0u;
    memset(&c->mode_seen, 0, sizeof c->mode_seen);
    pthread_mutex_unlock(&c->au_mu);
}

/* A setting that takes the video anew was changed while there was no air unit */
static int join_video_anew(join_ctx *c) {
    const ar8030_picture_mode want = fpvos_setting_video();
    pthread_mutex_lock(&c->menu_mu);
    const int anew = (c->picture && c->menu.want[FPVOS_SET_PICTURE] != c->picture) || join_strips_kept(c) != c->strips;
    pthread_mutex_unlock(&c->menu_mu);
    return anew || memcmp(&want, &c->video_set, sizeof want);
}

/* The receiver, and the probe for an air unit in pairing mode */
static int join_receivers(join_ctx *c, const fpvos_rx_config *cfg, const fpvos_rx_config *probe, int own_dsp) {
    static uint32_t maps[FPVOS_MAPS_WORDS];
    c->rx = fpvos_rx_create(cfg);
    if (!c->rx) return -1;
    if (own_dsp) {
        fpvos_rx_maps(c->rx, maps);
        fpvos_rx_use_maps(c->rx, s2_bridge_dsp_maps(maps, FPVOS_MAPS_WORDS));
    }
    c->rx_bind = fpvos_rx_create(probe);
    return 0;
}

/* join: as the menu starts it, but at 5 MHz unless --width= says so, and without transmitting unless --live-tx does. The options
 * are in the usage text below.
 * Without --live-tx (DRYRUN) the scheduler splices a benign no-op RFC program and never enables
 * TXDFE or the RFIC TX chain; slots are still refilled so the whole timing/refill path runs. */
int cmd_join(int argc, char **argv) {
    const char *assets = NULL;
    int bind = 0, live = 0, ok = 1;
    uint8_t ch = (uint8_t)TG_FPVOS_OPEN8030_DEFAULT_CHANNEL;
    uint8_t gain = AR8030_S2_TX_GAIN_SAFE_MIN;
    uint32_t ant = 1u, secs = 0u;
    int32_t lat = (int32_t)TG_S2DSP_L1C_LITE_RFC_LATENCY_TICKS;
    uint32_t slots[2] = { S2_TX_SLOT0, S2_TX_SLOT1 };
    ar8030_s2_rfc_tx_fe_opts fe;
    memset(&fe, 0, sizeof fe);
    /* The external 5.8 GHz amplifiers: antenna 0 transmits, then all receive (contract) */
    fpvos_join_tx_defaults(&fe, &gain, TG_S2DSP_BOARD_N3);
    join_ctx *c = calloc(1, sizeof *c);
    if (!c) return 1;
    c->carrier_hz = JOIN_CARRIER_HZ;
    c->say_policy = c->say_key = c->say_widths = c->widths_want = c->say_most = -1;
    (void)fpvos_rate_parse(&c->probe_rate, "6");
    c->tx_rms = 500.0f;
    c->ul_us = 3285.0; /* on air some 20 us later: the latency was calibrated on leakage (docs/status.md) */
    (void)fpvos_rate_parse(&c->rate, "auto"); /* --mcs= is for the bench */
    join_fill_args(argc, argv, &ok, &assets, &bind, &ch, &gain, &live, &ant, &c->carrier_hz, &lat, &c->ul_us, slots, &secs, &fe, &c->rate);
    /* The ring holds antennas 0 and 1, and the DSP is started on it only: --ant=auto means both. Antennas 2 and 3 alone are
     * not received: the DSP would be given antenna 0. */
    if (ant == 0xffu) ant = 1u;
    if (ant >= 2u) {
        fprintf(stderr, "join: --ant=2 and 3 alone are not received; --quad uses all four\n");
        ok = 0;
    }
    /* Receive from the radio's IQ dump ring. */
    uint32_t stream_f = ant < 4u ? S2_STREAM_F_RING : 0u;
#if TG_S2DSP_BOARD_N3
    if (fe.fem_bank2_en) {
        fprintf(stderr, "join: the amplifier options for GPIO bank 2 are for the Goggles 3\n");
        ok = 0;
    }
#endif
    if (!fpvos_tx_gain_allowed(gain, TG_S2DSP_BOARD_N3)) {
        fprintf(stderr, "join: --tx-gain above 0x%02x is not allowed on these goggles (contract.json: tx_safe_gain_max)\n",
                (unsigned)TG_S2DSP_TX_SAFE_GAIN_MAX);
        ok = 0;
    }
    if (live && !TG_S2DSP_TX_LIVE) {
        fprintf(stderr, "join: transmitting is not enabled on these goggles (contract.json: tx_live)\n");
        ok = 0;
    }
    int comb_ants = 2;
    c->seek = !bind; /* what is known is the air unit from before */
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--free-run")) c->free_run = 1;
        else if (!strcmp(argv[i], "--no-seek")) c->seek = 0;
        else if (!strncmp(argv[i], "--width=", 8)) {
            const int automatic = !strncmp(argv[i] + 8, "auto:", 5), most = fpvos_width_parse(argv[i] + (automatic ? 13 : 8));
            fpvos_width_init(&c->widths, most, !automatic);
            c->width = most == 5 && automatic ? 20 : most; /* the setting can change */
            if (!most) ok = 0;
        }
        else if (!strncmp(argv[i], "--video=", 8)) {
            ar8030_picture_mode *m = &c->mode;
            if (sscanf(argv[i] + 8, "%ux%u@%u", &m->width, &m->height, &m->fps) != 3 || m->width < 320u || m->width > 1920u || m->width % 2u ||
                m->height < 240u || m->height > 1080u || m->height % 2u || m->fps < 1u || m->fps > 255u) ok = 0;
        }
        else if (!strcmp(argv[i], "--free-panel")) c->free_panel = 1;
        else if (!strcmp(argv[i], "--no-both")) comb_ants = 1;
        else if (!strcmp(argv[i], "--quad")) comb_ants = 4;
        else if (!strncmp(argv[i], "--air-power=", 12)) { /* bench: with FPVOS_AIR=1, and the air unit set to "up to" a higher one */
            c->air_fixed = atoi(argv[i] + 12);
            if (c->air_fixed < 13 || c->air_fixed > 26) ok = 0;
        }
    }
    c->comb_ants = comb_ants;
    c->secs = secs;
    c->live_tx = live;
    c->session = argc > 2 && !strcmp(argv[2], "--session");
    c->data_dir = assets;
    if (c->session) {
        char path[320];
        join_menu_load(c);
#if TG_S2DSP_BOARD_N3
        c->free_panel = 1; /* locking the panel to the camera is unchecked there; a resolution can be chosen later too */
#endif
        c->video_set = fpvos_setting_video();
        c->no_mode = c->live_tx && c->video_set.width && !c->mode.width; /* the session left it out: the air unit does not have it */
        c->menu.source_default = fpvos_setting_source();
        c->strips = join_strips_kept(c);
        printf("join: strips: %d chosen, DVR source %s\n", c->strips,
               (c->menu.want[FPVOS_SET_SOURCE] != FPVOS_MENU_UNSET ? c->menu.want[FPVOS_SET_SOURCE] : c->menu.source_default) ? "screen" : "camera stream");
        char tried[320];
        if (join_strips_file(c, tried, sizeof tried) == 0 && access(tried, F_OK) == 0) join_strips_keep_log();
        if (join_strips_file(c, tried, sizeof tried) == 0 && join_strips_blocked(tried, c->strips)) {
            c->strips_blocked = 1;
            printf("join: strips: %d did not end well twice: whole pictures until another number is chosen\n", c->strips);
        }
        if (fpvos_run_file(path, sizeof path, TG_FPVOS_MOVE_FILE) == 0) (void)unlink(path); /* meant for an earlier one */
        if (fpvos_run_file(path, sizeof path, TG_FPVOS_ARMED_FILE) == 0) (void)unlink(path);
    }
    c->channel = ch;
    c->saved_ch = ch;
    c->ch_mode = fpvos_ch_chosen(c->data_dir);
    c->end = FPVOS_END_STOPPED;
    c->dump_path = getenv("FPVOS_JOIN_DUMP");
    c->ring_path = getenv("FPVOS_JOIN_RING");
    if (c->ring_path) {
        const char *rn = getenv("FPVOS_JOIN_RING_N");
        c->ring_n = rn ? (uint32_t)atoi(rn) : 600u; /* 64 KB each: the goggles have ~120 MB free */
        if (c->ring_n < 16u) c->ring_n = 16u;
        if (c->ring_n > 1000u) c->ring_n = 1000u;
        c->iqring = malloc((size_t)c->ring_n * S2_FIQ_SLOT_BYTES);
        const char *rb = getenv("FPVOS_JOIN_RING_BAD"), *pr = getenv("FPVOS_JOIN_PROBE");
        const char *pw = getenv("FPVOS_JOIN_PROBE_WIDTH");
        const int up = pr ? atoi(pr) : 0, wide = pw && (atoi(pw) == 10 || atoi(pw) == 20 || atoi(pw) == 40) ? atoi(pw) : 0;
        if (wide && (!stream_f || ant > 1u || (comb_ants == 4 && wide < 20))) {
            fprintf(stderr, "join: FPVOS_JOIN_PROBE_WIDTH needs --ant=0 or 1, and 20 or 40 with --quad\n");
            ok = 0;
        }
        if (pr && c->iqring && up > (wide ? -2 : 6) && up <= 11) {
            c->probe_width = wide;
            c->probe = PROBE_WAIT;
            c->probe_mcs = up;
            c->seek = 0; /* while the modem searches by itself, the DSP cannot be told to go back to samples */
            printf("join: ring: %u slots for %s with a probe of MCS %d at %d MHz\n", c->ring_n, c->ring_path, up, wide ? wide : 5);
        } else if (rb && c->iqring) {
            c->ring_bad = atoi(rb);
            c->ring_waits = 1;
            printf("join: ring: %u slots for %s once %d %% of the blocks fail\n", c->ring_n, c->ring_path, c->ring_bad);
        } else if (c->iqring) {
            c->ring_on = 1u;
            printf("join: ring: keeping the last %u FIQ slots (%u MB) for %s\n", c->ring_n,
                   (unsigned)(((size_t)c->ring_n * S2_FIQ_SLOT_BYTES) >> 20), c->ring_path);
        } else {
            c->ring_path = NULL;
        }
    }
    g_jp_on = getenv("FPVOS_JOIN_PROF") != NULL;

    if (c->free_run && live && (secs == 0u || secs > 3u)) {
        fprintf(stderr, "join: --free-run with --live-tx requires --seconds=1..3 (bench scheduler test)\n");
        ok = 0;
    }
    if (ant == 2u || ant == 3u) fe.rx_mute = 0u; /* it is for ant 0 and 1 */
#if !TG_S2DSP_BOARD_N3
    if (comb_ants == 4) fe.rx_off = 1u; /* RFIC1 hosts ANT2/3 RX + 5.8 GHz TX: mute ANT2/3 during TX */
#endif
    const int muted = fpvos_join_reply_muted(&fe, ant, TG_S2DSP_BOARD_N3);
    if (comb_ants == 4 && stream_f && muted) stream_f |= S2_STREAM_F_QUAD;
    else if (comb_ants == 2 && stream_f && ant < 2u && muted) stream_f |= S2_STREAM_F_BOTH;
    if (c->width && !c->widths.fixed && c->probe) c->width = 0;
    if (c->width && (!stream_f || ant > 1u || comb_ants == 1 || !muted || (c->widths.fixed && !c->seek) || c->probe_width)) { /* else the search begins with the link: join_width_seek() */
        fprintf(stderr, "join: --width needs --ant=0 or 1, two or four antennas and the modem's search\n");
        ok = 0;
    }
    if (!ok || !assets || lat < -100000 || lat > 4 * 122880 || c->ul_us < 0.0 || c->ul_us > 20000.0) {
        fprintf(stderr, "usage: fpvos_view join --assets=DIR [--live-tx] [--bind] [--channel=N] [--seconds=N]\n"
                        "         [--mcs=-1|0|3|5|6|8|10|auto[:MAX]] [--width=5|10|20|40|auto:MAX] [--video=1280x720@90 [--free-panel]]\n"
                        "         [--ant=0|1|auto] [--no-both|--quad] [--no-seek] [--no-rx-mute] [--rx-off]\n"
                        "         [--tx-gain=0x00..0x%02x] [--fem2=TX:RX] [--ul-us=US] [--latency=TICKS] [--carrier-hz=HZ] [--slots=A,B]\n"
                        "         [--free-run]\n", JOIN_TX_GAIN_MAX);
        free(c);
        return 2;
    }
    c->slot_addr[0] = slots[0];
    c->slot_addr[1] = slots[1];
    c->slot_for = -1;

    uint8_t ground[4] = { 0 }, air[4] = { 0 };
    int have_ground = 0, have_air = 0;
    snprintf(c->pair_path, sizeof c->pair_path, "%s/pair", assets);
    join_pair_load(c, bind, ground, air, &have_ground, &have_air);
    if (!have_ground) {
        fprintf(stderr, "join: no address\n");
        free(c);
        return 1;
    }
    fpvos_link_init(&c->link, ground, ch, bind, (uint8_t)(join_now_us() >> 16));
    c->link.up_on = c->session;
    c->pairing = bind;
    if (c->session && bind) fpvos_bind_open(&c->bind, join_now_us());
    c->then_ch = -1;
    for (int i = 2; i < argc; i++)
        if (!strncmp(argv[i], "--then=", 7)) c->then_ch = atoi(argv[i] + 7);
    if (have_air && !bind) {
        memcpy(c->link.air, air, 4u);
        c->link.have_air = 1;
    }

    int rc = 1;
    (void)fpvos_osd_link_open(&c->osd, fpvos_run_root());
    pthread_mutex_init(&c->rx_mu, NULL);
    pthread_mutex_init(&c->q_mu, NULL);
    pthread_cond_init(&c->q_cv, NULL);
    pthread_mutex_init(&c->s_mu, NULL);
    pthread_mutex_init(&c->menu_mu, NULL);
    pthread_mutex_init(&c->motion_mu, NULL);
    pthread_mutex_init(&c->a_mu, NULL);
    pthread_mutex_init(&c->au_mu, NULL);
    char rec_request[320];
    if (c->session && fpvos_run_file(rec_request, sizeof rec_request, TG_FPVOS_STREAM_REC_FILE) == 0)
        c->srec = fpvos_srec_new(rec_request, TG_FPVOS_CARD_MEDIA_DIR, TG_FPVOS_CARD_MOUNT, TG_FPVOS_RECORD_MAX_BYTES);
    c->camera_start = join_camera_rec(c);
    pthread_cond_init(&c->au_cv, NULL);
    c->burst = calloc(1u, FPVOS_SLOT_MSG_AT);
    c->rxq = malloc((size_t)JOIN_RXQ_SLOTS * S2_FIQ_SLOT_BYTES);
    int mem_ok = c->burst && c->rxq;

    size_t ap_len = 0, l1c_len = 0, cp_len = 0;
    uint8_t *ap = mem_ok ? fpvos_load_ap_image(&ap_len) : NULL, *l1c = mem_ok ? fpvos_load_l1c_image(&l1c_len) : NULL;
    uint8_t *cp = (mem_ok && !getenv("FPVOS_NO_CP_MRC")) ? fpvos_load_cp_image(&cp_len) : NULL;
    int loaded = 0;
    pthread_t rx_thr, au_thr, hud_thr;
    int rx_thr_ok = 0, au_thr_ok = 0, hud_thr_ok = 0;

    join_ctx *fresh = c->session ? malloc(sizeof *fresh) : NULL; /* the link's part of it is put back for every new link */
    if (fresh) memcpy(fresh, c, sizeof *fresh);
    const s2_load_plan plan = {
        .ap = ap, .ap_len = ap_len,
        .l1c = l1c, .l1c_len = l1c_len,
        .cp = cp, .cp_len = cp_len,
    };
    fpvos_rx_config rcfg, bcfg;
    memset(&rcfg, 0, sizeof rcfg);
    memset(&bcfg, 0, sizeof bcfg);
    int own_dsp = 0;
    int parked = -1; /* the last air unit paired was lost before it was moved: to this channel */
    if (ap && l1c) loaded = (fpvos_radio_load(&plan, &g_stop) == 0);
    int tuned = 0;
    uint32_t freq_mhz = open8030_channel_freq_khz(ch) / 1000u;
    s2_rx_stats rst;
    memset(&rst, 0, sizeof rst);
    if ((tuned = loaded && s2_bridge_tune_5g(freq_mhz, 0x104u, &rst, 5000) == 0)) {
        /* AUTO: listen to the channels before there is a link to disturb */
        if (c->session && live && !bind && c->ch_mode == FPVOS_CH_AUTO && fpvos_ch_row(ch) >= 0) join_levels(c);
        own_dsp = fpvos_dsp_image_load() == 0;
        rcfg.workers = JOIN_RX_WORKERS;
        rcfg.worker_nice = JOIN_RX_NICE;
        rcfg.on_au = join_on_au;
        rcfg.on_strip = join_on_strip;
        if (getenv("FPVOS_VIDEO_SAVE")) rcfg.video_save = fopen(getenv("FPVOS_VIDEO_SAVE"), "wb");
        rcfg.on_beacon = join_on_beacon;
        rcfg.on_mac = join_on_mac;
        rcfg.on_osd = join_on_osd;
        rcfg.on_msp = join_on_msp;
        rcfg.on_damage = join_on_damage;
        rcfg.cb_ctx = c;
        c->picture = c->session ? (int)c->menu.want[FPVOS_SET_PICTURE] : 100;
        fpvos_video_picture_size(c->picture);
        c->vout = fpvos_video_open(FPVOS_CODEC_HEVC, c->mode.width ? (int)c->mode.width : 1920, c->mode.width ? (int)c->mode.height : 1080, 1);
        if (!c->vout) fprintf(stderr, "join: warning: VC8000D video_out unavailable\n");
        else c->au_run = au_thr_ok = pthread_create(&au_thr, NULL, join_au_worker, c) == 0;
        if (c->vout && c->mode.width && !c->free_panel && fpvos_video_follow(c->vout, c->mode.fps) != 0) printf("join: the panel cannot be locked to %u pictures a second\n", c->mode.fps);
        hud_thr_ok = join_hud_start(c, &hud_thr);
        if (c->session && !c->vout) c->end = FPVOS_END_SCREEN;
        /* An air unit in bind mode sends 2.5 MHz half-clock bursts (11,267.8 us cycle,
         * docs/architecture.md), which the 5 MHz receiver never locks to. Probe for them
         * on the same slots so a missing lock is reported as bind mode instead of "no air unit". */
        bcfg.mode_2m5 = 1;
        if (c->end == FPVOS_END_STOPPED && join_receivers(c, &rcfg, &bcfg, own_dsp) == 0 && c->link.have_air) join_use_air(c, c->link.air);
        if (c->width && (!own_dsp || fpvos_burst_image_load(c->width >= 20 ? 4 : c->width / 5) != 0)) c->width = 0;
        rx_thr_ok = c->rx && pthread_create(&rx_thr, NULL, join_rx_worker, c) == 0;
    }

again:;
    /* 1. Lock the TDD rhythm on the VTX downlink. */
    int locked = 0, bind_mode = 0, bind_told = 0;
    fpvos_rx_stats bst;
    memset(&bst, 0, sizeof bst);
    uint32_t lock_slots = 0u;
    const int lock_tries = c->session ? JOIN_LOCK_TRIES_SESSION : JOIN_LOCK_TRIES;
    if (c->session && tuned) {
        if (!__atomic_load_n(&c->hud_on, __ATOMIC_ACQUIRE)) fpvos_video_show_ui(c->vout, FPVOS_UI_SHOWN);
        if (bind) join_status(c, "amber", JOIN_PRESS, "Pairing", -1);
        else join_status(c, "amber", "Waiting for the air unit", "Waiting", -1);
    }
    int lock_err = 0;
    /* The modem finds the bursts itself, if this air unit is known. Else, or if it finds none: samples, as below. */
    const int seek = c->seek && rx_thr_ok && stream_f;
    int asked = seek ? join_seek(c, ant | stream_f, JOIN_SEEK_TRIES, &lock_err, &lock_slots) : -1;
    locked = asked > 0;
    /* ch is the last channel used: it stays unless Find Air Unit hears the air unit on another */
    int step = -1;               /* tries into a search, -1: none */
    for (int tries = 0; rx_thr_ok && !locked && !bind_mode && !g_stop && !c->halt && tries < lock_tries; tries++) {
        uint32_t got = 0u;
        if (c->session) join_menu_act(c), join_bind_tick(c); /* Find Air Unit and Bind, chosen while waiting */
        if (g_stop || c->halt) break;
        if (step < 0 && c->searching) {
            if (c->session && !bind && fpvos_ch_row(ch) >= 0) step = 0, tries = 0;
            else __atomic_store_n(&c->searching, 0, __ATOMIC_RELAXED);
        }
        if (step >= 0 && step % JOIN_SEARCH_TRIES == 0) {
            if (step == FPVOS_NCH * JOIN_SEARCH_TRIES) { /* once round: back on the last channel */
                step = -1;
                __atomic_store_n(&c->searching, 0, __ATOMIC_RELAXED);
                printf("join: search: no air unit on any channel\n");
                join_status(c, "amber", "Waiting for the air unit", "Waiting", -1);
            } else {
                ch = (uint8_t)fpvos_ch_next(ch);
                freq_mhz = open8030_channel_freq_khz(ch) / 1000u;
                if (s2_bridge_tune_5g(freq_mhz, 0x104u, &rst, 5000) != 0) {
                    lock_err = -1;
                    break;
                }
                c->channel = ch;
                pthread_mutex_lock(&c->rx_mu); /* nothing of the last channel's */
                fpvos_rx_flush(c->rx);
                fpvos_rx_flush(c->rx_bind);
                pthread_mutex_unlock(&c->rx_mu);
                printf("join: search: CH %d, %u MHz\n", fpvos_ch_number(ch), freq_mhz);
                char name[32];
                snprintf(name, sizeof name, "Searching CH %d", fpvos_ch_number(ch));
                join_status(c, "amber", name, "Searching", -1);
            }
        }
        if (step >= 0) step++;
        lock_err = s2_bridge_stream_fiq_cb(ant | stream_f, JOIN_LOCK_FRAMES, join_lock_cb, c, &c->halt, &got, 5000);
        lock_slots += got;
        if (lock_err != 0) break;
        while (!g_stop) { /* let the decoder drain */
            pthread_mutex_lock(&c->q_mu);
            int empty = (c->rxq_head == c->rxq_tail);
            pthread_mutex_unlock(&c->q_mu);
            if (empty) break;
            usleep(1000);
        }
        pthread_mutex_lock(&c->rx_mu);
        const ar8030_rhythm_tracker *rt = fpvos_rx_rhythm(c->rx);
        locked = rt && rt->locked;
        if (!locked && c->rx_bind) {
            fpvos_rx_get_stats(c->rx_bind, &bst);
            bind_mode = bst.rhythm_locked;
        }
        pthread_mutex_unlock(&c->rx_mu);
        if (bind_mode && c->session) { /* it goes over to 5 MHz by itself: go on listening */
            if (!bind_told) {
                printf("join: the air unit is in pairing mode (2.5 MHz bursts)\n");
                join_status(c, "amber", "The air unit is in pairing mode", "Pairing", -1);
            }
            bind_told = 1, bind_mode = 0;
        }
        /* Switched on after us? Then the modem can take over now. If not, once more from samples: the rhythm has aged. */
        if (locked && asked == 0) {
            asked = 1;
            locked = join_seek(c, ant | stream_f, JOIN_SEEK_AGAIN, &lock_err, &lock_slots) > 0;
            if (lock_err != 0) break;
            if (!locked) tries = 0;
        }
    }
    if (locked && step >= 0) printf("join: search: the air unit is on CH %d, %u MHz\n", fpvos_ch_number(ch), freq_mhz);
    if (locked && ch != TG_FPVOS_PAIRING_CHANNEL) parked = -1;
    if (locked && c->session && !bind && fpvos_ch_row(ch) >= 0) fpvos_ch_save(c->data_dir, c->saved_ch = ch); /* the last channel: where an air unit was heard */
    __atomic_store_n(&c->searching, 0, __ATOMIC_RELAXED);
    pthread_mutex_lock(&c->rx_mu); /* the probe is for the lock phase only */
    if (c->rx_bind) fpvos_rx_destroy(c->rx_bind);
    c->rx_bind = NULL;
    pthread_mutex_unlock(&c->rx_mu);
    if (bind_mode) {
        printf("join: air unit is in 2.5 MHz BIND MODE (half-clock bursts, T=%.1f us rms=%.2f us, %llu bursts)\n"
               "join: our replies are for the 5 MHz rhythm: not transmitting.\n"
               "join: take the air unit out of bind mode (or power-cycle it) and rerun.\n",
               bst.cycle_us, bst.rms_us, (unsigned long long)bst.bursts_locked);
        fflush(stdout);
    }
    printf("join: CH %u (%u MHz) %s gain=0x%02x, ground %02x%02x%02x%02x%s, rhythm %s\n",
           ch, freq_mhz, live ? "LIVE-TX Band-4" : "DRYRUN (RF OFF)", gain,
           ground[0], ground[1], ground[2], ground[3], bind ? ", pairing" : "",
           locked ? "LOCKED" : "NOT locked");
    if (!locked && !bind_mode && !g_stop && !c->halt) {
        fpvos_rx_stats ls;
        memset(&ls, 0, sizeof ls);
        if (c->rx) fpvos_rx_get_stats(c->rx, &ls);
        printf("join: no air unit heard: radio %s, receiver %s, stream %s, %u ms received, %llu bursts, strongest %d of 2047\n",
               loaded ? "loaded" : "NOT loaded", rx_thr_ok ? "running" : "NOT running", lock_err ? "BROKEN" : "ok", lock_slots,
               (unsigned long long)ls.bursts_detected, ls.peak_iq);
        if (loaded) s2_dsp_image_report();
    }
    fflush(stdout);

    /* 2. Configure the L1C scheduler. */
    int cfg_ok = 0;
    if (c->free_run && !locked) printf("join: --free-run: synthetic %.1f us cycle (DRYRUN scheduler test)\n", AR8030_TDD_CYCLE_5M_US);
    if (!bind_mode && !c->halt && (locked || c->free_run)) {
        double cyc = AR8030_TDD_CYCLE_5M_US * JOIN_TICKS_PER_US;
        pthread_mutex_lock(&c->rx_mu);
        if (locked) cyc = fpvos_rx_rhythm(c->rx)->cycle_ticks;
        pthread_mutex_unlock(&c->rx_mu);
        s2_sched_cfg sc;
        memset(&sc, 0, sizeof sc);
        sc.period_q8 = (uint32_t)llround(cyc * 256.0);
        sc.lat_total = (uint32_t)(lat + (int32_t)AR8030_S2_PRE_SLOT_ADVANCE);
        sc.burst_ticks = ar8030_s2_txdfe_burst_ticks_at(FPVOS_REPLY_OUT_SAMPLES, FPVOS_REPLY_TX_HZ);
        sc.slot_addr[0] = c->slot_addr[0];
        sc.slot_addr[1] = c->slot_addr[1];
        sc.slot_nsamp[0] = sc.slot_nsamp[1] = FPVOS_REPLY_OUT_SAMPLES;
        static const uint32_t k_noop_spi[2] = { 0x0780u, 0x7c00u };
        static const uint32_t k_noop_desc[7] = {
            0x383c0028u, 0x00000027u, 0x90000000u, 0x0000000au, 0x10000000u, 0x00000001u, 0x00000001u
        };
        ar8030_s2_rfc_tx_prog prog;
        uint32_t td[2][AR8030_S2_TXDFE_DESC_WORDS];
        if (live) {
            cfg_ok = ar8030_s2_build_rfc_tx_prog_ex(AR8030_S2_TX_5G_SPI_PORT, 1u, gain, 0x20u, sc.burst_ticks, &fe, &prog) == 0 &&
                     ar8030_s2_build_txdfe_desc(c->slot_addr[0], FPVOS_REPLY_OUT_SAMPLES, 0x50u, td[0]) == 0 &&
                     ar8030_s2_build_txdfe_desc(c->slot_addr[1], FPVOS_REPLY_OUT_SAMPLES, 0x51u, td[1]) == 0 &&
                     ar8030_s2_txdfe_rate(td[0], FPVOS_REPLY_TX_HZ) == 0 && ar8030_s2_txdfe_rate(td[1], FPVOS_REPLY_TX_HZ) == 0;
            sc.flags = S2_SCHED_F_LIVE | S2_SCHED_F_WAIT;
            sc.spi_words = prog.spi_words;
            sc.spi_cnt = prog.spi_count;
            sc.desc_words = prog.desc_words;
            sc.desc_cnt = prog.desc_count;
            sc.txdfe[0] = td[0];
            sc.txdfe[1] = td[1];
        } else {
            cfg_ok = 1;
            sc.flags = 0u; /* no TXDFE, no WAIT patch: the no-op program has no WAIT words */
            sc.spi_words = k_noop_spi;
            sc.spi_cnt = 2u;
            sc.desc_words = k_noop_desc;
            sc.desc_cnt = 7u;
        }
        s2_sched_tlm t;
        cfg_ok = cfg_ok && s2_bridge_sched_config(&sc, &t, 3000) == 0;
        printf("join: scheduler %s: T=%.3f us (q8=%u) lat_total=%u burst=%u slots=0x%08x/0x%08x ul=+%.1f us\n",
               cfg_ok ? "configured" : "CONFIG FAILED", cyc / JOIN_TICKS_PER_US, sc.period_q8,
               sc.lat_total, sc.burst_ticks, c->slot_addr[0], c->slot_addr[1], c->ul_us);
        fflush(stdout);
    }

    /* 3. Epoch loop: a reply in both slots, anchor, then duplex-stream; the modem makes the others. */
    uint64_t t_start = join_now_us();
    c->gain_ant = ant;
    c->gain_down = S2_RXGAIN_AUTO; /* 0 steps down would be the highest gain there is */
    c->gain_req = !c->free_run;
    printf("join: receive gain goes up below %u dB\n", fpvos_rx_gain_db(FPVOS_GAIN_LOW));
    int stream_ok = cfg_ok;
    uint32_t epoch_frames = S2_DUPLEX_CONTINUOUS;
    const char *ef = getenv("FPVOS_JOIN_EPOCH"); /* bench: short epochs to exercise the restart */
    if (ef && strtoul(ef, NULL, 0) >= 500u && strtoul(ef, NULL, 0) <= JOIN_EPOCH_FRAMES)
        epoch_frames = (uint32_t)strtoul(ef, NULL, 0);
    uint32_t epochs = 0u;
    while (cfg_ok && stream_ok && !g_stop && !c->halt) {
        for (int k = 0; k < 2 && stream_ok; k++) {
            uint32_t s = c->next_seq;
            join_first(c);
            stream_ok = s2_bridge_tx_stage_at(c->slot_addr[s & 1u], c->burst, FPVOS_SLOT_MSG_AT, 3000) == 0 &&
                        s2_bridge_sched_ready(s & 1u, s, NULL, 2000) == 0;
            c->next_seq++;
        }
        s2_tx_info txi;
        uint32_t atx = 0u, afr = 0u;
        int have_anchor = 0;
        if (stream_ok && s2_bridge_tx_info(&txi, 2000) == 0) {
            uint32_t now_lin = ar8030_bb28_to_ticks(txi.bb_now);
            uint32_t want = (uint32_t)(((int64_t)now_lin + (int64_t)(JOIN_ANCHOR_LEAD_US * JOIN_TICKS_PER_US)) % JOIN_WRAP);
            pthread_mutex_lock(&c->rx_mu);
            have_anchor = join_predict(c, want, 1, &atx, &afr) == 0;
            const ar8030_rhythm_tracker *rt = fpvos_rx_rhythm(c->rx);
            if (have_anchor && rt && rt->locked)
                afr = fpvos_sched_anchor_word(afr, (uint32_t)llround(rt->cycle_ticks * 256.0));
            pthread_mutex_unlock(&c->rx_mu);
        }
        s2_sched_tlm t;
        if (!have_anchor || s2_bridge_sched_start(atx, afr, c->next_seq - 2u, &t, 2000) != 0) {
            fprintf(stderr, "join: scheduler start failed (anchor=%d)\n", have_anchor);
            break;
        }
        c->tlm_valid = 0;
        c->say_no = c->say_done = 0u; /* the bridge begins anew, but keeps the messages */
        c->say_step = c->say_step == SAY_NEWS ? SAY_GO : SAY_STOP;
        c->say_policy = c->say_key = c->say_widths = c->say_most = c->say_fixed = -1;
        c->track = 0u;
        c->on_air = 0u;
        pthread_mutex_lock(&c->q_mu);
        c->rxq_live = 1;
        pthread_mutex_unlock(&c->q_mu);
        c->last_pkt_us = join_now_us();

        join_ctl ctl = { .c = c, .t0 = t_start };
        pthread_t ctl_thr;
        int ctl_ok = pthread_create(&ctl_thr, NULL, join_ctl_worker, &ctl) == 0;
        /* Whatever this thread does not fetch in time is lost: ahead of all ordinary threads. It sleeps in
         * poll() between slots. */
        struct sched_param rt = { .sched_priority = 2 };
        if (sched_setscheduler(0, SCHED_FIFO, &rt) != 0) (void)setpriority(PRIO_PROCESS, 0, -10);
        uint32_t got = 0u;
        /* Locked: let the DSP resample. The lock phase needs raw samples, it also looks for bind mode. */
        pthread_mutex_lock(&c->rx_mu);
        /* (10 MHz does not fit into 5.6 MS/s: all of it comes as the radio delivers it) */
        const uint32_t ddc_f = stream_f && !c->probe_width && fpvos_rx_takes_resampled(c->rx) ? S2_STREAM_F_DDC : 0u;
        c->use_bins = ddc_f ? FPVOS_RX_WORDS : FPVOS_RX_SAMPLES;
        fpvos_rx_use_bins(c->rx, c->use_bins);
        pthread_mutex_unlock(&c->rx_mu);
        const int stream_timeout_ms = (epoch_frames == S2_DUPLEX_CONTINUOUS)
                                    ? 5000
                                    : (int)(epoch_frames * 2u + 5000u);
        /* go along with the air unit; look for a lost one elsewhere only if it may have gone by our doing */
        c->hop_search = c->ch_mode != FPVOS_CH_FIXED;
        const uint32_t hop_f = fpvos_ch_row(c->channel) < 0 ? 0u : S2_STREAM_F_HOPS | (c->hop_search ? S2_STREAM_F_HOP_SEARCH : 0u);
        int sr = s2_bridge_stream_duplex(ant | stream_f | ddc_f | hop_f, epoch_frames, join_fiq_cb, c, join_pull_cb, c,
                                         &c->halt, &got, stream_timeout_ms);
        rt.sched_priority = 0;
        (void)sched_setscheduler(0, SCHED_OTHER, &rt);
        epochs++;
        ctl.stop = 1;
        if (ctl_ok) pthread_join(ctl_thr, NULL);
        if (sr != 0 && !g_stop && !c->halt) {
            fprintf(stderr, "join: duplex stream ended early (%u frames)\n", got);
            stream_ok = 0;
        }
        /* Another channel mode: the next stream has it, and the link stays. AUTO needs how loud the channels are first. */
        if (c->relink == RELINK_MODE && !g_stop && stream_ok && (c->ch_mode != FPVOS_CH_AUTO || c->levels.known)) c->relink = RELINK_NONE, c->halt = 0;
        if (secs && join_now_us() - t_start >= (uint64_t)secs * 1000000u) break;
    }

    s2_sched_tlm fin;
    memset(&fin, 0, sizeof fin);
    if (cfg_ok) {
        (void)s2_bridge_sched_stop(&fin, 2000);
        jp_report();
        const int kept = c->width ? s2_bridge_burst_check() : 0;
        if (c->width) printf("join: width: the image and its table %s\n", !kept ? "are as they were put there" : kept > 0 ? "have CHANGED" : "cannot be read: the modem does not answer");
        printf("join: done epochs=%u fires=%u done=%u misses=%u late=%u wd=%u orders=%u (%u again) video_au=%u rxq_ovf=%u (last_wait=%u hold=%u slots=%u/%u rej=%u)\n",
               epochs, fin.fires, fin.done, fin.misses, fin.late, fin.wd_trips, c->say_no, c->say_again,
               c->video_aus, c->rxq_ovf, fin.last_wait, fin.txdfe_hold, fin.slot_state[0], fin.slot_state[1],
               fin.duplex_rejects);
        s2_dsp_image_report();
        uint32_t flag_w = 0u, info[2] = { 0u, 0u }, irq_sts = 0u, txd[14] = { 0u }, rcmd_tail[3] = { 0u }, rsv[3] = { 0u };
        int ok_f = (s2_bridge_read_shm((uint32_t)TG_S2DSP_L1C_ASSERT_FLAG_SHM, &flag_w, 4u, 1000) == 0);
        int ok_i = (s2_bridge_read_shm((uint32_t)TG_S2DSP_L1C_ASSERT_INFO_SHM, info, sizeof info, 1000) == 0);
        int ok_q = (s2_bridge_read_shm((uint32_t)TG_S2DSP_TXDFE_IRQ_STS_MMIO, &irq_sts, 4u, 1000) == 0);
        int ok_d = (s2_bridge_read_shm((uint32_t)TG_S2DSP_TXDFE_5G_MMIO + 0x3cu, txd, sizeof txd, 1000) == 0);
        int ok_r = (s2_bridge_read_shm(0x733f83a0u, rcmd_tail, sizeof rcmd_tail, 1000) == 0);
        int ok_v = (s2_bridge_read_shm(0x733f8524u, rsv, sizeof rsv, 1000) == 0);
        uint32_t why[3] = { 0u };
        if (s2_bridge_read_shm(FPVOS_SCHED_BASE + (uint32_t)offsetof(struct fpvos_sched, miss_slot), why, sizeof why, 1000) == 0)
            printf("join: missed cycles: slot not ready=%u (still sending=%u) wrong reply=%u too late for the request=%u (last had %u ticks)\n",
                   why[0] & 0xffffu, why[0] >> 16, why[1], why[2] >> 16, (why[2] & 0xffffu) << 4);
        s2_l1c_stat ls;
        int ok_l = (s2_bridge_l1c_stat(&ls, 1000) == 0);
        if (1) {
            printf("join: diag assert(flag=%u file=0x%x line=0x%x) irq_sts=0x%08x",
                   ok_f ? (flag_w & 0xffu) : 99u, ok_i ? info[0] : 0u, ok_i ? info[1] : 0u,
                   ok_q ? irq_sts : 0u);
            if (ok_d) printf(" txdfe(fsm=0x%x pend=0x%08x db=%u r68=0x%x sts=%u tag=0x%02x)",
                             txd[0], txd[2], txd[10], txd[11], txd[12], txd[13] & 0xffu);
            if (ok_r) printf(" rfc(stock_mid=%u req=0x%08x end=%u last_bb=0x%08x)",
                             rcmd_tail[0], rcmd_tail[1], rcmd_tail[2], fin.last_bb28);
            if (ok_v) printf(" stall(en=0x%08x c44b=%u->%u)", rsv[0], rsv[1], rsv[2]);
            if (ok_l) printf(" l1c(rfc=%u idle=%u iq=%u ipc=%u c44b=%u msg=0x%x bad=%u cfg=0x%x d1c=0x%x b3=0x%x dcnt=%u samp=[%x %x %x %x] ap_ok=%u ap_err=0x%x)",
                             ls.rfc_calls, ls.rfc_idle_slots, ls.iq_frames, ls.ipc_calls, ls.c44b_calls,
                             ls.last_msg_id, ls.bad_banks, ls.rxdfe_cfg0, ls.rxdfe_desc1c, ls.last_banks[3],
                             ls.rfc_last_dcnt, ls.rfc_sample[0], ls.rfc_sample[1], ls.rfc_sample[2],
                             ls.rfc_sample[3], ls.ap_tx_ok, ls.ap_tx_err);
            printf("\n");
        }
        if (cp != NULL) {
            struct fpvos_cp_ctrl cpc;
            memset(&cpc, 0, sizeof cpc);
            if (s2_bridge_read_shm((uint32_t)TG_S2DSP_CP_CTRL_GLOBAL, &cpc, sizeof cpc, 1000) == 0 &&
                cpc.magic == FPVOS_CP_MRC_MAGIC) {
                printf("join: cp magic=0x%08x ver=%u rdy=%u hb=%u seq=%u/%u wgen=%u wslot=%u hdr=%u pil=%u cyc(hdr=%.1fus max=%.1fus pil=%.1fus) irc=%u last(sgn=%d rate=%d along=%d/%d pwr=%d sh=%u/%u/%u/%u) fault=(0x%08x,0x%08x)\n",
                       cpc.magic, cpc.version, cpc.ready, cpc.heartbeat, cpc.req_seq, cpc.ack_seq,
                       cpc.w_gen, cpc.w_slot, cpc.header_cnt, cpc.pilot_cnt,
                       cpc.last_header_cyc / 416.0, cpc.max_header_cyc / 416.0, cpc.last_pilot_cyc / 416.0,
                       cpc.irc_used_cnt, cpc.out_signs, cpc.out_rate, cpc.out_along, cpc.out_all,
                       cpc.out_power_sum, cpc.out_share_q8[0], cpc.out_share_q8[1],
                       cpc.out_share_q8[2], cpc.out_share_q8[3], cpc.fault_cfsr, cpc.fault_hfsr);
            }
        }
        rc = stream_ok || g_stop ? 0 : 1;
    }
    /* The link starts anew, and nothing else: the screen, the decoders, the HUD, its menu and the recorder go on. If that
     * fails, the program ends and the session starts it again. */
    int why = c->relink;
    if (!why && !locked && !lock_err) why = c->bind.state == FPVOS_BIND_RUNNING ? RELINK_BIND : RELINK_UNHEARD;
    if (why && !g_stop && au_thr_ok && join_video_anew(c)) join_video_again(c, "set anew while there was no air unit", FPVOS_END_SETTING);
    if (why && fresh && tuned && rx_thr_ok && !g_stop && c->end == FPVOS_END_STOPPED) {
        const int was_bind = bind;
        bind = c->bind.state == FPVOS_BIND_RUNNING;
        ch = c->channel;
        if (why == RELINK_BIND && !was_bind) {
            if (fpvos_ch_row(ch) < 0) ch = fpvos_ch_load(c->data_dir);
            c->then_ch = ch != TG_FPVOS_PAIRING_CHANNEL && fpvos_ch_row(ch) >= 0 ? ch : -1; /* they pair on one only */
            ch = TG_FPVOS_PAIRING_CHANNEL;
            parked = -1;
        } else if (why == RELINK_BACK) {
            ch = fpvos_ch_load(c->data_dir);
            c->then_ch = parked = -1;
        } else if (why == RELINK_LOST && ch == TG_FPVOS_PAIRING_CHANNEL && c->then_ch >= 0) {
            parked = c->then_ch;
        } else if (why == RELINK_UNHEARD && parked >= 0) { /* it may be on either */
            c->then_ch = ch == TG_FPVOS_PAIRING_CHANNEL ? -1 : parked;
            ch = (uint8_t)(ch == TG_FPVOS_PAIRING_CHANNEL ? parked : TG_FPVOS_PAIRING_CHANNEL);
        } else if (why == RELINK_WIDTH) {
            const int most = fpvos_setting_width();
            c->width = most == 5 ? 20 : most; /* the setting can change */
        }
        /* Bind and back while nothing was sent yet: the radio only changes its channel */
        const int reload = cfg_ok || (why != RELINK_BIND && why != RELINK_BACK);
        static const char *const k_why[] = { "", "pairing", "no longer pairing", "the air unit was lost", "no air unit heard", "another width", "another channel mode" };
        printf("join: the link starts anew: %s, CH %d%s\n", k_why[why], fpvos_ch_number(ch), reload ? "" : ", the radio stays");
        fflush(stdout);
        for (int empty = 0; !empty; ) { /* what is queued is of the last link */
            pthread_mutex_lock(&c->q_mu);
            empty = c->rxq_head == c->rxq_tail;
            if (empty) c->rxq_live = c->rxq_skip = 0;
            pthread_mutex_unlock(&c->q_mu);
            if (!empty) usleep(1000);
        }
        c->channel = ch;
        c->pairing = bind;
        join_run_reset(c, fresh);
        join_status(c, "amber", bind ? JOIN_PRESS : "Waiting for the air unit", bind ? "Pairing" : "Waiting", -1);
        int up = 1;
        if (reload) up = fpvos_radio_stock() == 0 && fpvos_radio_load(&plan, &g_stop) == 0;
        freq_mhz = open8030_channel_freq_khz(ch) / 1000u;
        up = up && s2_bridge_tune_5g(freq_mhz, 0x104u, &rst, 5000) == 0;
        if (up && reload) {
            if (live && !bind && c->ch_mode == FPVOS_CH_AUTO && !c->levels.known && fpvos_ch_row(ch) >= 0) join_levels(c);
            own_dsp = fpvos_dsp_image_load() == 0;
            if (c->width && (!own_dsp || fpvos_burst_image_load(c->width >= 20 ? 4 : c->width / 5) != 0)) c->width = 0;
        }
        if (up) {
            join_pair_load(c, bind, ground, air, &have_ground, &have_air);
            pthread_mutex_lock(&c->rx_mu);
            fpvos_rx_destroy(c->rx);
            if (c->rx_bind) fpvos_rx_destroy(c->rx_bind);
            c->rx = c->rx_bind = NULL;
            up = have_ground && join_receivers(c, &rcfg, &bcfg, own_dsp) == 0;
            pthread_mutex_lock(&c->s_mu);
            fpvos_link_init(&c->link, ground, ch, bind, (uint8_t)(join_now_us() >> 16));
            c->link.up_on = 1;
            if (have_air && !bind) {
                memcpy(c->link.air, air, 4u);
                c->link.have_air = 1;
            }
            fpvos_width_init(&c->widths, fpvos_setting_width(), 0);
            pthread_mutex_unlock(&c->s_mu);
            if (up && have_air && !bind) join_use_air(c, air);
            pthread_mutex_unlock(&c->rx_mu);
        }
        if (up && !g_stop) {
            c->seek = !bind;
            c->relink = RELINK_NONE;
            c->halt = 0;
            goto again;
        }
        if (!g_stop) c->end = FPVOS_END_RADIO;
    }
    if (c->end == FPVOS_END_STOPPED && !g_stop)
        c->end = !tuned ? FPVOS_END_RADIO : bind_mode ? FPVOS_END_PAIRING : lock_err || !rx_thr_ok ? FPVOS_END_STREAM
               : !locked ? FPVOS_END_NO_AIR_UNIT : FPVOS_END_STREAM;

    if (rx_thr_ok) {
        pthread_mutex_lock(&c->q_mu);
        c->rx_done = 1;
        pthread_cond_signal(&c->q_cv);
        pthread_mutex_unlock(&c->q_mu);
        pthread_join(rx_thr, NULL);
    }
    /* First of all the stock radio: nothing that can go wrong below may leave ours running. */
    fprintf(stderr, "fpvos_view: restoring stock O4 radio...\n");
    fprintf(stderr, "fpvos_view: stock O4 radio %s\n", fpvos_radio_stock() == 0 ? "is back" : "RESTORE FAILED: reboot the goggles");
    if (c->rx && getenv("FPVOS_JOIN_OSD")) { /* bench: the last OSD screen, for the air unit's temperature */
        const ar8030_osd_screen *o = &fpvos_rx_osd(c->rx)->screen;
        for (int r = 0; r < AR8030_OSD_ROWS; r++) {
            char line[AR8030_OSD_COLS + 1];
            int used = 0;
            for (int k = 0; k < AR8030_OSD_COLS; k++) {
                const uint8_t v = o->cell[r][k];
                line[k] = v > 32u && v < 127u ? (char)v : v == 32u || !v ? ' ' : '~';
                if (line[k] != ' ') used = k + 1;
            }
            if (used) printf("join: osd %2d: %.*s\n", r, used, line);
        }
    }
    /* the HUD's thread reads the recorder: it ends first */
    if (hud_thr_ok) {
        __atomic_store_n(&c->hud_done, 1, __ATOMIC_RELEASE);
        pthread_join(hud_thr, NULL);
    }
    if (c->rx) fpvos_rx_destroy(c->rx);
    fpvos_srec_free(c->srec); /* finishes the file */
    if (au_thr_ok) {
        pthread_mutex_lock(&c->au_mu);
        c->au_done = 1;
        pthread_cond_broadcast(&c->au_cv);
        while (!c->au_idle) pthread_cond_wait(&c->au_cv, &c->au_mu);
        pthread_mutex_unlock(&c->au_mu);
    }
    if (c->strips_marked == 1) join_strips_mark_off(c); /* ended as it should */
    fpvos_hud_close(c->hud);
    if (c->vout) {
        uint32_t dec = 0u, push = 0u, back = 0u, err = 0u;
        fpvos_video_stats(c->vout, &dec, &push, &back, &err);
        printf("join: pictures received=%u dropped=%u refused=%u decoded=%u shown=%u skipped=%u errors=%u\n",
               c->video_aus, c->au_drops, c->au_errs, dec, push - back, back, err);
        join_latency_take(c);
        if (c->lat.run.n) {
            join_print_latency("of the run", &c->lat.run, 99u);
            printf("\n");
        }
        fpvos_video_close(c->vout);
    }
    if (au_thr_ok) {
        pthread_mutex_lock(&c->au_mu);
        c->au_done = 2;
        pthread_cond_broadcast(&c->au_cv);
        pthread_mutex_unlock(&c->au_mu);
        pthread_join(au_thr, NULL);
    }
    fpvos_osd_link_close(&c->osd);
    for (uint32_t i = 0; i < JOIN_AUQ_ENTRIES; i++) free(c->auq[i].data);
    pthread_mutex_destroy(&c->au_mu);
    pthread_cond_destroy(&c->au_cv);
    if (c->dump_f) fclose(c->dump_f);
    if (c->iqring) {
        join_ring_flush(c, "exit");
        free(c->iqring);
    }
    free(ap);
    free(l1c);
    free(cp);

    free(c->burst);
    free(c->rxq);
    pthread_mutex_destroy(&c->rx_mu);
    pthread_mutex_destroy(&c->q_mu);
    pthread_cond_destroy(&c->q_cv);
    pthread_mutex_destroy(&c->s_mu);
    pthread_mutex_destroy(&c->menu_mu);
    pthread_mutex_destroy(&c->motion_mu);
    pthread_mutex_destroy(&c->a_mu);
    if (c->session) rc = c->end;
    free(fresh);
    free(c);
    return rc;
}
