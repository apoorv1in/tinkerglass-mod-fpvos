/*
 * fpvos_link.h — what the next reply says: login, connected reports, commands and rate requests.
 *
 * The air unit's own packets decide it. Without a link it broadcasts itself and the grounds it serves; we answer with a
 * report of state 1. It then assigns slot 0 to our address, and from the first report of state 2 on it is linked. A report
 * of state 1 on a live link makes it drop the link, so that one is only sent while it says that it has none.
 *
 * Pure logic with no I/O or clock, for the host test. The caller locks.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FPVOS_LINK_H
#define FPVOS_LINK_H

#include <stdint.h>
#include <string.h>

#include "ar8030_osd.h"
#include "fpvos_reply.h"
#include "open8030_dev.h"
#include "open8030_mac.h"

#define FPVOS_LINK_POWER    14u   /* "slot value" of a real receiver's reports */
#define FPVOS_LINK_REPEAT   8u    /* replies a command goes into: one can get lost, and it is taken once by its number */
#define FPVOS_LINK_NO_MCS   (-9)
#define FPVOS_LINK_UP_STEPS 7u
#define FPVOS_LINK_UP_US    250000u /* between two of them: stock and kestrel-gnd spread them so */

typedef struct {
    uint8_t  ground[4], air[4];   /* our address and the air unit's */
    int      have_air;
    int      bind;                /* pair with any air unit in pairing mode; 0 once that one is done with it */
    uint8_t  channel;
    int      login;               /* the air unit has no link: report state 1 */
    uint32_t logins, links;       /* times it said so, times it took us */
    int      foreign;             /* it does not serve our address */
    uint8_t  seq, msg_no;
    uint32_t start_left, width_left, key_left, mode_left, power_left, low_left, list_left, move_left;
    uint8_t  start_no, key_no, mode_no, power_no, low_no, list_no, move_no, width;
    uint8_t  power[2], low;       /* asked for: mW, and low power while disarmed */
    uint8_t  mode[6];             /* the video mode asked for, as it is sent */
    uint8_t  freq[6];             /* the frequency to move to: 0, 0, u32 LE kHz */
    uint32_t set_left;            /* one more command, of the HUD's menu */
    uint8_t  set_no, set_cmd, set_len, set[9]; /* 9: the camera lock's */
    int      taken;               /* it has said that it took us, since it last had no link */
    int      up_on;               /* set the air unit up at each link-up, with fpvos_link_up(), instead of only asking for video */
    unsigned up_step;             /* of FPVOS_LINK_UP_STEPS */
    uint32_t up_left;
    uint8_t  up_no, up_cmd, up_len, up[AR8030_CONFIG_LEN + 12u]; /* the frame as it is sent */
    int      mcs;                 /* the rate last asked for */
    uint32_t mcs_left;            /* replies that still ask */
} fpvos_link;

static inline void fpvos_link_init(fpvos_link *l, const uint8_t ground[4], uint8_t channel, int bind, uint8_t first_msg) {
    memset(l, 0, sizeof *l);
    memcpy(l->ground, ground, 4u);
    l->channel = channel;
    l->bind = bind;
    l->msg_no = first_msg;        /* the air unit ignores a number it has just seen */
    l->mcs = FPVOS_LINK_NO_MCS;
}

static inline void fpvos_link_ask_keyframe(fpvos_link *l) {
    l->key_left = FPVOS_LINK_REPEAT;
    l->key_no = l->msg_no++;
}

/* The size and rate of the video. The air unit starts its camera anew for it each time, also for the one it has, and keeps it
 * over a restart; one it does not have becomes another. */
static inline void fpvos_link_ask_mode(fpvos_link *l, unsigned width, unsigned height, unsigned fps) {
    const uint8_t m[6] = { 0u, (uint8_t)width, (uint8_t)(width >> 8), (uint8_t)height, (uint8_t)(height >> 8), (uint8_t)fps };
    memcpy(l->mode, m, sizeof m);
    l->mode_left = FPVOS_LINK_REPEAT;
    l->mode_no = l->msg_no++;
}

/* Its power when armed, one of its levels in mW, and whether it sends at low power until then. It keeps both over a restart. */
static inline void fpvos_link_ask_power(fpvos_link *l, unsigned mw) {
    l->power[0] = (uint8_t)mw;
    l->power[1] = (uint8_t)(mw >> 8);
    l->power_left = FPVOS_LINK_REPEAT;
    l->power_no = l->msg_no++;
}

static inline void fpvos_link_ask_low(fpvos_link *l, int on) {
    l->low = on != 0;
    l->low_left = FPVOS_LINK_REPEAT;
    l->low_no = l->msg_no++;
}

/* Moving the air unit to another frequency takes two commands, some 0.3 s or more apart: first the list of channels it may
 * use, here the one, then the move. It forgets the move when it restarts. */
static inline void fpvos_link_ask_list(fpvos_link *l, uint32_t khz) {
    memset(l->freq, 0, sizeof l->freq);
    for (int i = 0; i < 4; i++) l->freq[2 + i] = (uint8_t)(khz >> (8 * i));
    l->list_left = FPVOS_LINK_REPEAT;
    l->list_no = l->msg_no++;
}

static inline void fpvos_link_ask_move(fpvos_link *l) {
    l->move_left = FPVOS_LINK_REPEAT;
    l->move_no = l->msg_no++;
}

/* A camera, encoder or power setting of the HUD's menu. One at a time: ask again once set_left is 0. */
static inline void fpvos_link_ask_set(fpvos_link *l, uint8_t cmd, const uint8_t *data, unsigned len) {
    l->set_len = (uint8_t)(len < sizeof l->set ? len : sizeof l->set);
    memcpy(l->set, data, l->set_len);
    l->set_cmd = cmd;
    l->set_left = FPVOS_LINK_REPEAT;
    l->set_no = l->msg_no++;
}

/* The air unit holds its video back until told, and says nothing about a command it did not get. */
static inline void fpvos_link_ask_video(fpvos_link *l) {
    l->start_left = FPVOS_LINK_REPEAT;
    l->start_no = l->msg_no++;
    fpvos_link_ask_keyframe(l);
}

/* What stock sends at a link-up, as kestrel-gnd does: power, start video 0, configuration, keyframe, start video 0, power,
 * configuration. Call every FPVOS_LINK_UP_US; it queues the next one. mw: the air unit's power, 0: not known,
 * then its frames are left out. config: NULL while not known, then the sequence waits at its first one (it says the power
 * too, so it is not made without). Returns the command queued, 0: none. */
static inline uint8_t fpvos_link_up(fpvos_link *l, unsigned mw, const ar8030_config *config, uint32_t unix_s, uint32_t unix_us) {
    static const uint8_t cmds[FPVOS_LINK_UP_STEPS] = { AR8030_CMD_POWER, AR8030_CMD_START_VID, AR8030_CMD_CONFIG,
        AR8030_CMD_KEYFRAME, AR8030_CMD_START_VID, AR8030_CMD_POWER, AR8030_CMD_CONFIG };
    if (!l->up_on || !l->taken || l->login || l->up_left || l->up_step >= FPVOS_LINK_UP_STEPS) return 0u;
    if (cmds[l->up_step] == AR8030_CMD_POWER && !mw) l->up_step++;
    const uint8_t cmd = cmds[l->up_step];
    int n;
    if (cmd == AR8030_CMD_CONFIG) {
        if (!config) return 0u;
        n = ar8030_build_config(l->msg_no, config, unix_s, unix_us, l->up, sizeof l->up);
    } else {
        const uint8_t power[2] = { (uint8_t)mw, (uint8_t)(mw >> 8) }, on = 1u, off = 0u;
        n = ar8030_build_air_cmd(l->msg_no, cmd, cmd == AR8030_CMD_POWER ? power : cmd == AR8030_CMD_START_VID ? &off : &on,
                                 cmd == AR8030_CMD_POWER ? 2u : 1u, l->up, sizeof l->up);
    }
    if (n <= 0) return 0u;
    l->msg_no++;
    l->up_len = (uint8_t)n;
    l->up_cmd = cmd;
    l->up_left = FPVOS_LINK_REPEAT;
    l->up_step++;
    return cmd;
}

/* The width of the air unit's signal: 2 = 5 MHz, 3 = 10 MHz, 4 = 20 MHz. Its radio takes this from ours; kestrel-air's own command
 * for it (0x24) comes to nothing there, Open8030 refuses it from its host. */
static inline void fpvos_link_ask_width(fpvos_link *l, uint8_t width) {
    l->width = width;
    l->width_left = FPVOS_LINK_REPEAT;
}

static inline void fpvos_link_ask_rate(fpvos_link *l, int mcs, uint32_t replies) {
    l->mcs = mcs;
    l->mcs_left = replies;
}

/* The air unit we were pairing with has left pairing mode, and with us: it offers its slot to our address, or gives it. */
static inline int fpvos_link_paired(const fpvos_link *l, const open8030_ap_full_ctrl *full, const uint8_t *b) {
    const unsigned slot = full->slot_records[0] & 7u;
    open8030_ap_ext ext;
    if (!l->have_air || memcmp(full->peer_id, l->air, 4u) != 0) return 0;
    if (slot == 5u) return (full->ext_bitmap & 1u) && full->length >= 43u && (b[32] & 1u) && !memcmp(b + 35, l->ground, 4u);
    return slot == 1u && open8030_parse_ap_ext(b + 28, (size_t)full->length - 28u, full->slot_records[0], &ext) == 0 &&
           open8030_ap_ext_allows_peer(&ext, l->ground);
}

/* A packet from the air unit. Returns 1 if this began a login, 2 if it took us, else 0. */
static inline int fpvos_link_heard(fpvos_link *l, const open8030_mac_packet *pkt) {
    open8030_ap_full_ctrl full;
    const uint8_t *b = pkt->outband;
    if (!b || open8030_parse_ap_full(b, pkt->outband_len, &full) != 0) return 0;
    const unsigned slot = full.slot_records[0] & 7u;
    const int pairing = (full.slot_records[0] & 8u) != 0;
    if (pairing != l->bind) {
        if (pairing || !fpvos_link_paired(l, &full, b)) return 0;
        l->bind = 0; /* from here on as with any paired one, or a lost link would never come back */
    }

    if (slot == 5u && (full.ext_bitmap & 1u) && full.length >= 43u && (b[32] & 1u) && !memcmp(b + 35, l->ground, 4u) &&
        l->have_air && !memcmp(full.peer_id, l->air, 4u)) {
        l->taken = 1;
        if (!l->login) return 0;
        l->login = 0;
        l->links++;
        if (l->up_on) l->up_step = 0u;
        else fpvos_link_ask_video(l);
        return 2;
    }
    if (slot != 1u) return 0;
    if (!pairing) {
        open8030_ap_ext ext;
        l->foreign = open8030_parse_ap_ext(b + 28, (size_t)full.length - 28u, full.slot_records[0], &ext) != 0 ||
                     !open8030_ap_ext_allows_peer(&ext, l->ground);
        if (l->foreign) return 0;
    }
    memcpy(l->air, full.peer_id, 4u);
    l->have_air = 1;
    if (l->login) return 0;
    l->login = 1;
    l->logins++;
    l->taken = 0;
    l->start_left = l->width_left = l->key_left = l->mode_left = l->power_left = l->low_left = l->mcs_left = l->list_left = l->move_left = l->set_left = l->up_left = 0u;
    l->up_step = 0u;
    l->mcs = FPVOS_LINK_NO_MCS;
    return 1;
}

/* The next reply's packet and header message. Returns the packet's length, 0: nothing to say yet. */
static inline size_t fpvos_link_next(fpvos_link *l, uint8_t *seq, uint8_t packet[FPVOS_REPLY_PACKET_MAX], uint8_t ctl[7]) {
    if (!l->have_air) return 0u;
    open8030_dev_report rep;
    memset(&rep, 0, sizeof rep);
    memcpy(rep.local_id, l->ground, 4u);
    rep.rx_channel = l->channel;
    rep.state = l->login ? 1u : 2u;
    rep.slot = l->login ? OPEN8030_SLOT_UNASSIGNED : 0u;
    rep.pairing = l->login && l->bind;
    rep.slot_value = FPVOS_LINK_POWER;

    uint8_t cmd[80];
    const uint8_t on = 1u;
    int n = 0;
    uint8_t port = OPEN8030_PORT_AIR_CMD;
    if (!l->login && l->up_left) {
        l->up_left--;
        memcpy(cmd, l->up, l->up_len);
        n = l->up_len;
    } else if (!l->login && l->start_left) {
        l->start_left--;
        n = ar8030_build_air_cmd(l->start_no, AR8030_CMD_START_VID, &on, 1u, cmd, sizeof cmd);
    } else if (!l->login && l->width_left) {
        l->width_left--;
        n = open8030_port0_encode(9u, &l->width, 1u, cmd, sizeof cmd);
        port = 0u;
    } else if (!l->login && l->mode_left) {
        l->mode_left--;
        n = ar8030_build_air_cmd(l->mode_no, AR8030_CMD_VIDEO_MODE, l->mode, sizeof l->mode, cmd, sizeof cmd);
    } else if (!l->login && l->key_left) {
        l->key_left--;
        n = ar8030_build_air_cmd(l->key_no, AR8030_CMD_KEYFRAME, &on, 1u, cmd, sizeof cmd);
    } else if (!l->login && l->power_left) {
        l->power_left--;
        n = ar8030_build_air_cmd(l->power_no, AR8030_CMD_POWER, l->power, sizeof l->power, cmd, sizeof cmd);
    } else if (!l->login && l->low_left) {
        l->low_left--;
        n = ar8030_build_air_cmd(l->low_no, AR8030_CMD_STANDBY, &l->low, 1u, cmd, sizeof cmd);
    } else if (!l->login && l->list_left) {
        l->list_left--;
        n = ar8030_build_air_cmd(l->list_no, AR8030_CMD_CHAN_LIST, l->freq + 2, 4u, cmd, sizeof cmd);
    } else if (!l->login && l->move_left) {
        l->move_left--;
        n = ar8030_build_air_cmd(l->move_no, AR8030_CMD_MOVE, l->freq, sizeof l->freq, cmd, sizeof cmd);
    } else if (!l->login && l->set_left) {
        l->set_left--;
        n = ar8030_build_air_cmd(l->set_no, l->set_cmd, l->set, l->set_len, cmd, sizeof cmd);
    }
    *seq = l->seq++;
    const int len = open8030_encode_dev_packet(*seq, &rep, port, cmd, n > 0 ? (size_t)n : 0u, packet,
                                               FPVOS_REPLY_PACKET_MAX);

    /* As a real receiver does: the request in some replies in a row, then what it was in every other one */
    if (!l->login && l->mcs_left) {
        l->mcs_left--;
        fpvos_reply_ctl_rate(ctl, l->mcs, 1);
    } else if (!l->login && l->mcs != FPVOS_LINK_NO_MCS && (*seq & 1u)) {
        fpvos_reply_ctl_rate(ctl, l->mcs, 0);
    } else {
        fpvos_reply_ctl_none(ctl);
    }
    return len > 0 ? (size_t)len : 0u;
}

/* The next reply for the DSP, with this packet number. 0, or -1: nothing to say yet. */
static inline int fpvos_link_message(fpvos_link *l, uint8_t seq, double carrier_hz, float rms,
                                     uint32_t msg[FPVOS_SLOT_MSG_WORDS * FPVOS_SLOT_SYMBOLS]) {
    uint8_t packet[FPVOS_REPLY_PACKET_MAX], ctl[7], bits[FPVOS_REPLY_SYMBOLS * FPVOS_REPLY_TONES];
    l->seq = seq;
    const size_t len = fpvos_link_next(l, &seq, packet, ctl);
    if (!len || fpvos_reply_bits(seq, ctl, packet, len, bits) != 0) return -1;
    fpvos_reply_message(bits, carrier_hz, rms, msg);
    return 0;
}

/* Is there a command that has not been said often enough? The modem says only what it is told to: without this it never goes out. */
static inline int fpvos_link_commands(const fpvos_link *l) {
    return l->up_left || l->start_left || l->width_left || l->mode_left || l->key_left || l->power_left || l->low_left || l->list_left || l->move_left || l->set_left;
}

/* The same without what is only said some times: what the modem goes on saying by itself */
static inline fpvos_link fpvos_link_always(const fpvos_link *l) {
    fpvos_link a = *l;
    a.start_left = a.width_left = a.key_left = a.mode_left = a.power_left = a.low_left = a.list_left = a.move_left = a.set_left = a.up_left = a.mcs_left = 0u;
    return a;
}

#endif /* FPVOS_LINK_H */
