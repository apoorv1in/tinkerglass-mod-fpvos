/* SPDX-License-Identifier: MIT */
/*
 * txdfe.c — Standalone Sparrow2 Band 4 5.8 GHz TDD TX driver:
 *   - TXDFE2 (0x52087000) cold-boot ring init + 2-descriptor payload/flush submit
 *   - AFE_TX2 (0x48059600) power-on/off sequencing
 *   - MDM_SEQ0 (0x52000800, RAM 0x5200d000, SPI 0x5200d800) timed burst trigger on BB_TIMER_0
 *   - Autonomous fpvos_sched (0x733f8500) + one-shot L1C_RFC_CMD (0x733f8200) execution
 *   - Hardware-enforced bench safety gates:
 *       1. Gain clamp 0x00..0x15 (fpvos_l1c_tx_safety_check -> fpvos_sched_spi_safe)
 *       2. Hard burst cap <= 2.000 ms (245,760 ticks @ 122.88 MHz)
 *       3. Unconditional both-chain TX-off at end of every SPI program + AFE_TX2 power-down
 *       4. 200 ms host heartbeat watchdog on BB_TIMER_0 -> scheduler off + AFE_TX2 off + SPI TX off
 */
#include "s2_cm7.h"
#include "../../../include/fpvos_l1c_lite.h"

#define TXDFETOP_MMIO       0x52080000u
/* "TXDFE2" and "AFE_TX2" name the lane this goggles transmits on: lane 2 on the Goggles 3, lane 0 on the N3 (contract). The
 * digital lanes are 0x3000 apart from 0x52081000, the analog ones 0x100 apart from 0x48059400. */
#define TXDFE_LANE          ((uint32_t)TG_S2DSP_TXDFE_5G_LANE)
#define TXDFE2_MMIO         ((uint32_t)TG_S2DSP_TXDFE_5G_MMIO)
#define TXDFE2_RAMP_LUT     (TXDFE2_MMIO + 0x2f00u) /* 64-tap raised-cosine TX ramp RAM */
_Static_assert(TG_S2DSP_TXDFE_5G_MMIO == 0x52081000 + TG_S2DSP_TXDFE_5G_LANE * 0x3000, "TXDFE lane and address disagree");
_Static_assert(TG_S2DSP_AFE_TX_5G_MMIO == 0x48059400 + TG_S2DSP_TXDFE_5G_LANE * 0x100, "TXDFE and AFE_TX lanes disagree");
#define TXDFE2_DOORBELL     (TXDFE2_MMIO + 0x64u)
#define AFE_TX2_MMIO        ((uint32_t)TG_S2DSP_AFE_TX_5G_MMIO)
#define MDM_SEQ0_SPI        0x5200d800u
#define TXDFE_RING_SLOTS    8u
#define TXDFE_DESC_WORDS    36u
#define TXDFE_STS_WORDS     12u

#define L1C_CTRL_SHM_ADDR   0x733f8100u
#define L1C_RFC_CMD_ADDR    0x733f8200u
#define L1C_TXDFE_DESC_ADDR 0x733f8400u
#define L1C_RFC_ARM_MAGIC   0x31434652u /* 'RFC1' */
#define L1C_STAT_MAGIC_W    0x43314c46u /* 'FL1C' */
#define TXDFE_TAIL_TICKS_V  8192u

#define TX_PRE_LEAD_MIN     3000u       /* >= 24.4 us before TX-on (covers AFE pre-warm + submit) */
#define TX_PRE_LEAD_MAX     90000u      /* <= 732 us before TX-on */
#define TX_DRAIN_MARGIN     6000u       /* ~48.8 us post-burst drain before AFE_TX2 power-down */

struct l1c_rfc_cmd_shm {
    volatile uint32_t arm_magic;      /* +0x00 */
    volatile uint32_t target_sf;      /* +0x04 */
    volatile uint32_t spi_cnt;        /* +0x08 */
    volatile uint32_t desc_cnt;       /* +0x0c */
    volatile uint32_t status;         /* +0x10 */
    volatile uint32_t exec_bb28;      /* +0x14 */
    volatile uint32_t txdfe_en;       /* +0x18 */
    volatile uint32_t txdfe_widx;     /* +0x1c */
    volatile uint32_t spi_words[64];  /* +0x20..+0x11f */
    volatile uint32_t desc_words[32]; /* +0x120..+0x19f */
    volatile uint32_t stock_mid;      /* +0x1a0: permanently 0 on standalone L1C! */
    volatile uint32_t req_bb28;       /* +0x1a4 */
    volatile uint32_t burst_end_lin;  /* +0x1a8 */
};

__attribute__((aligned(64)))
static uint32_t g_txdfe_cfg_ring[TXDFE_RING_SLOTS][TXDFE_DESC_WORDS];

__attribute__((aligned(64)))
static uint32_t g_txdfe_sts_ring[TXDFE_RING_SLOTS][TXDFE_STS_WORDS];

static uint32_t g_txdfe_widx;
static uint32_t g_tx_active;
static uint32_t g_tx_seen_in_ms;
static uint32_t g_tx_end_lin;
static uint32_t g_tx_slot;
static uint32_t g_tx_from_sched;
#if defined(S2_BOARD_N3)
static uint32_t g_tx_fault; /* N3: the amplifiers' pins did not come back. Nothing is scheduled until the image is loaded anew. */
#endif
static uint32_t g_tx_inited;

static void afe_tx2_power(uint32_t on)
{
    if (on) {
        S2_REG32(AFE_TX2_MMIO + 0x10u) = 1u;
        S2_REG32(AFE_TX2_MMIO + 0x00u) = 1u;
        S2_REG32(AFE_TX2_MMIO + 0x14u) = 1u;
        cm7_dsb();
        for (volatile uint32_t d = 0u; d < 1600u; d++) cm7_nop(); /* ~10 us DAC analog pre-warm */
        S2_REG32(AFE_TX2_MMIO + 0x04u) = 1u;
        S2_REG32(AFE_TX2_MMIO + 0x08u) = 1u;
        S2_REG32(AFE_TX2_MMIO + 0x0cu) = 1u;
        S2_REG32(AFE_TX2_MMIO + 0x80u) = 1u;
        S2_REG32(AFE_TX2_MMIO + 0x84u) = 1u;
        cm7_dsb();
    } else {
        S2_REG32(AFE_TX2_MMIO + 0x84u) = 0u;
        S2_REG32(AFE_TX2_MMIO + 0x80u) = 0u;
        S2_REG32(AFE_TX2_MMIO + 0x0cu) = 0u;
        S2_REG32(AFE_TX2_MMIO + 0x08u) = 0u;
        S2_REG32(AFE_TX2_MMIO + 0x04u) = 0u;
        cm7_dsb();
        S2_REG32(AFE_TX2_MMIO + 0x14u) = 0u;
        S2_REG32(AFE_TX2_MMIO + 0x00u) = 0u;
        S2_REG32(AFE_TX2_MMIO + 0x10u) = 0u;
        cm7_dsb();
    }
}

/* Cold-boot TXDFE2 (0x52087000) CFG/STS descriptor rings, ramp LUT, and AFE_TX2 clock gate.
 * Returns TXDFE2 ID register readback (0x52087000). */
static uint32_t txdfe2_init(void)
{
    /* Enable the lane's TX DAC clock gate & cold-boot bias trims. */
    S2_REG32(AFE_BASE + 0x00a0u + 4u * TXDFE_LANE) = 1u;
    S2_REG32(AFE_TX2_MMIO + 0x90u) = 0u;
    S2_REG32(AFE_TX2_MMIO + 0x40u) = 0u;
    S2_REG32(AFE_TX2_MMIO + 0x44u) = 0u;
    S2_REG32(AFE_TX2_MMIO + 0x48u) = 0u;
    S2_REG32(AFE_TX2_MMIO + 0x18u) = 0u;
    for (uint32_t off = 0x20u; off <= 0x3cu; off += 4u) S2_REG32(AFE_TX2_MMIO + off) = 0x0006u;
    S2_REG32(AFE_TX2_MMIO + 0x94u) = 0u;
    S2_REG32(AFE_TX2_MMIO + 0x88u) = 0u;
    cm7_dsb();
    afe_tx2_power(0u);

    /* Pulse TXDFE2 lane reset (bit 0 = common, bit n + 1 = lane n) and clear TXDFETOP latches. */
    S2_REG32(MDM_RST_BASE + 0x00d8u) = (1u << (TXDFE_LANE + 1u)) | 1u;
    cm7_dsb();
    for (volatile uint32_t d = 0u; d < 128u; d++) cm7_nop();
    S2_REG32(MDM_RST_BASE + 0x00dcu) = (1u << (TXDFE_LANE + 1u)) | 1u;
    cm7_dsb();
    for (volatile uint32_t d = 0u; d < 128u; d++) cm7_nop();
    S2_REG32(TXDFETOP_MMIO + 0x14u) = 0x0fffffffu;
    S2_REG32(TXDFETOP_MMIO + 0x28u) = 0x0fffffffu;
    S2_REG32(TXDFETOP_MMIO + 0x3cu) = 0x0fffffffu;
    S2_REG32(TXDFETOP_MMIO + 0x10u) = 0x0fffffffu;
    S2_REG32(TXDFETOP_MMIO + 0x24u) = 0x0fffffffu;
    S2_REG32(TXDFETOP_MMIO + 0x38u) = 0x0fffffffu;

    for (uint32_t s = 0u; s < TXDFE_RING_SLOTS; s++) {
        for (uint32_t i = 0u; i < TXDFE_DESC_WORDS; i++) g_txdfe_cfg_ring[s][i] = 0u;
        for (uint32_t i = 0u; i < TXDFE_STS_WORDS; i++)  g_txdfe_sts_ring[s][i] = 0u;
    }

    uint32_t cfg_global = (uint32_t)(uintptr_t)g_txdfe_cfg_ring + DTCM_TO_GLOBAL;
    uint32_t sts_global = (uint32_t)(uintptr_t)g_txdfe_sts_ring + DTCM_TO_GLOBAL;

    S2_REG32(TXDFE2_MMIO + 0x50u) = 0u;
    cm7_dsb();
    S2_REG32(TXDFE2_MMIO + 0x54u) = cfg_global;
    S2_REG32(TXDFE2_MMIO + 0x58u) = TXDFE_RING_SLOTS;
    S2_REG32(TXDFE2_MMIO + 0x5cu) = sts_global;
    S2_REG32(TXDFE2_MMIO + 0x60u) = TXDFE_RING_SLOTS;
    S2_REG32(TXDFE2_MMIO + 0x68u) = 0u;
    S2_REG32(TXDFE2_MMIO + 0x6cu) = 0u;
    S2_REG32(TXDFE2_MMIO + 0x78u) = 0x80080080u;
    S2_REG32(TXDFE2_MMIO + 0x50u) = 1u;

    /* Populate TXDFE2 64-tap raised-cosine ramp RAM (zeroed on cold boot -> would mute ramp). */
    for (uint32_t i = 0u; i < 64u; i++) {
        S2_REG32(TXDFE2_RAMP_LUT + i * 4u) = fpvos_l1c_tx_ramp_tap(i);
    }
    cm7_dsb();
    cm7_isb();

    g_txdfe_widx = 0u;
    g_tx_active  = 0u;
    g_tx_inited  = 1u;
    return S2_REG32(TXDFE2_MMIO + 0x00u);
}

static uint32_t txdfe2_submit_ring(const volatile uint32_t *src)
{
    uint32_t s0 = g_txdfe_widx & (TXDFE_RING_SLOTS - 1u);
    uint32_t s1 = (g_txdfe_widx + 1u) & (TXDFE_RING_SLOTS - 1u);
    volatile uint32_t *d0 = g_txdfe_cfg_ring[s0];
    volatile uint32_t *d1 = g_txdfe_cfg_ring[s1];

    for (uint32_t i = 0u; i < TXDFE_DESC_WORDS; i++) d0[i] = src[i];
    fpvos_l1c_txdfe_build_flush(d0, d1);

    g_txdfe_widx = (g_txdfe_widx + 2u) & 0x7ffffu;
    cm7_isb();
    cm7_dsb();
    S2_REG32(TXDFE2_DOORBELL) = 2u;
    cm7_dsb();
    return s0;
}

static uint32_t txdfe2_submit(const volatile uint32_t *src)
{
    if (!g_tx_inited) (void)txdfe2_init();
    afe_tx2_power(1u);
    return txdfe2_submit_ring(src);
}

#if defined(S2_BOARD_N3)
/* The N3 plays only a whole reply on its own lane, chip and amplifier pins, or a program that switches nothing. The
 * amplifiers then go back to what the present gain wants (on or bypassed), not to the host's fixed pattern. */
static int tx_n3_program(const uint32_t *spi, uint32_t sc, uint32_t *desc, uint32_t dc, int tx, uint32_t burst)
{
    if (!tx) return fpvos_sched_n3_quiet(spi, sc, desc, dc);
    if (!g_fem_rx_b1 || !fpvos_sched_n3_safe(spi, sc, desc, dc, TXDFE_LANE, TG_S2DSP_RFIC_TX_5G_SPI_PORT,
                                             TG_S2DSP_FEM_5G_TX, TG_S2DSP_FEM_5G_RX, burst)) return 0;
    for (uint32_t i = 0u; i < dc; i++) {
        if (desc[i] == FPVOS_SCHED_BANK1(TG_S2DSP_FEM_5G_RX)) desc[i] = FPVOS_SCHED_BANK1(g_fem_rx_b1);
    }
    return 1;
}
#endif

#if defined(S2_BOARD_N3)
static void seq0_halt(void)
{
    S2_REG32(MDM_SEQ0_CTRL + 0x10u) = 0u;
    S2_REG32(MDM_SEQ0_CTRL + 0x14u) = 0u;
    S2_REG32(MDM_SEQ0_CTRL + 0x18u) = 0u;
    S2_REG32(MDM_SEQ0_CTRL + 0x1cu) = 0u;
    cm7_dsb();
}
#endif

static void tx_force_safe_off(void)
{
#if defined(S2_BOARD_N3)
    /* A program still in its wait would turn the amplifier on after we turned it off. */
    if (g_rx_timer_started) seq0_halt();
#endif
    afe_tx2_power(0u);
    rfic_emergency_tx_off();
    g_tx_active = 0u;
    struct l1c_rfc_cmd_shm *cmd = (struct l1c_rfc_cmd_shm *)(uintptr_t)L1C_RFC_CMD_ADDR;
    cmd->txdfe_en = 0u;
    struct fpvos_sched *sc = (struct fpvos_sched *)(uintptr_t)FPVOS_SCHED_BASE;
    for (uint32_t k = 0u; k < 2u; k++) {
        if (sc->slot[k].state == FPVOS_SLOT_PLAYING) sc->slot[k].state = FPVOS_SLOT_FREE;
    }
    cm7_dsb();
}

/* Load SPI FIFO + sanitized RFC descriptors into MDM_SEQ0 and trigger immediately. */
static void seq0_load_and_fire(const uint32_t *spi, uint32_t sc,
                               const uint32_t *desc, uint32_t dc,
                               int patch_wait, uint32_t wait_ticks)
{
    S2_REG32(MDM_SEQ0_CTRL + 0x10u) = 0u;
    S2_REG32(MDM_SEQ0_CTRL + 0x18u) = 0u;
    S2_REG32(MDM_SEQ0_CTRL + 0x1cu) = 0u;
    S2_REG32(MDM_SEQ0_CTRL + 0x14u) = 0u;

    for (uint32_t i = 0u; i < sc; i++) S2_REG32(MDM_SEQ0_SPI + i * 4u) = spi[i];
    for (uint32_t i = 0u; i < dc; i++) S2_REG32(MDM_SEQ0_RAM + i * 4u) = desc[i];
    if (patch_wait && dc >= FPVOS_SCHED_WAIT_IDX + FPVOS_SCHED_WAIT_WORDS) {
        uint32_t ww[FPVOS_SCHED_WAIT_WORDS];
        fpvos_sched_split(wait_ticks, ww);
        for (uint32_t i = 0u; i < FPVOS_SCHED_WAIT_WORDS; i++) {
            S2_REG32(MDM_SEQ0_RAM + (FPVOS_SCHED_WAIT_IDX + i) * 4u) = ww[i];
        }
    }
    cm7_dsb();
    cm7_isb();

    S2_REG32(MDM_SEQ0_CTRL + 0x18u) = 0xffffffffu;
    S2_REG32(MDM_SEQ0_CTRL + 0x14u) = 0x00000010u;
    S2_REG32(MDM_SEQ0_CTRL + 0x10u) = 0x00000001u;
    cm7_dsb();
}

/* Called once per 1.000 ms BB_TIMER_0 subframe boundary (exact hardware 1 kHz tick). */
static void tx_on_1khz_tick(volatile struct fpvos_l1c_mbox *mb)
{
    volatile uint32_t *shm = (volatile uint32_t *)(uintptr_t)L1C_CTRL_SHM_ADDR;
    struct fpvos_sched *sc = (struct fpvos_sched *)(uintptr_t)FPVOS_SCHED_BASE;
    struct l1c_rfc_cmd_shm *cmd = (struct l1c_rfc_cmd_shm *)(uintptr_t)L1C_RFC_CMD_ADDR;

    shm[4] = L1C_STAT_MAGIC_W;
    shm[5]++; /* ipc_calls */
    shm[6]++; /* c44b_calls */
    shm[9] = bb_timer_read();
    shm[18]++; /* rfc_calls */
    if (!g_tx_active) shm[19]++; /* rfc_idle_slots */
    cmd->stock_mid = 0u; /* zero stock RFC contention on standalone L1C */

    /* Host heartbeat watchdog: > 200 ms without heartbeat change -> immediate safe TX shutdown. */
    if (sc->enable == FPVOS_SCHED_MAGIC) {
        uint32_t hb = sc->heartbeat;
        if (hb != sc->hb_seen) {
            sc->hb_seen = hb;
            sc->hb_age  = 0u;
        } else if (++sc->hb_age > FPVOS_SCHED_HB_MAX) {
            sc->enable = 0u;
            sc->wd_trips++;
            mb->tx_wd_trips++;
            tx_force_safe_off();
        }
    }
}

/* Complete an in-flight TX burst once BB_TIMER_0 passes g_tx_end_lin. */
static void tx_poll_completion(volatile struct fpvos_l1c_mbox *mb)
{
    if (!g_tx_active) return;
    uint32_t now_lin = fpvos_sched_lin(bb_timer_read());
    uint32_t rem = fpvos_sched_sub(g_tx_end_lin, now_lin);
    if (rem > 0u && rem < (FPVOS_SCHED_WRAP / 2u)) return;

    afe_tx2_power(0u);
#if defined(S2_BOARD_N3)
    /* The program's last act is to give the amplifiers' pins back. If they are not back it has stalled: stop it, all off. */
    if (S2_REG32(RF_GPIO_BANK1) != g_fem_rx_b1) {
        const uint32_t oneshot = !g_tx_from_sched;
        tx_force_safe_off();
        if (oneshot) ((struct l1c_rfc_cmd_shm *)(uintptr_t)L1C_RFC_CMD_ADDR)->status = 0xe000002cu;
        mb->tx_wd_trips++;
        if (!oneshot) { /* the AP sets enable again by itself: latch it */
            struct fpvos_sched *sc = (struct fpvos_sched *)(uintptr_t)FPVOS_SCHED_BASE;
            g_tx_fault = 1u;
            sc->enable = 0u;
            sc->wd_trips++; /* wd= in the join log */
        }
        return;
    }
#endif
    g_tx_active = 0u;
    struct l1c_rfc_cmd_shm *cmd = (struct l1c_rfc_cmd_shm *)(uintptr_t)L1C_RFC_CMD_ADDR;
    cmd->txdfe_en = 0u;
    if (g_tx_from_sched) {
        struct fpvos_sched *sc = (struct fpvos_sched *)(uintptr_t)FPVOS_SCHED_BASE;
        struct fpvos_sched_slot *sl = &sc->slot[g_tx_slot & 1u];
        if (sl->state == FPVOS_SLOT_PLAYING) {
            sl->state = FPVOS_SLOT_FREE;
            sc->done++;
        }
    }
    mb->tx_done++;
    cm7_dsb();
}

/* Service one-shot L1C_RFC_CMD ('RFC1') for `fpvos_view tx-cal`. */
static void tx_poll_oneshot(volatile struct fpvos_l1c_mbox *mb)
{
    struct l1c_rfc_cmd_shm *cmd = (struct l1c_rfc_cmd_shm *)(uintptr_t)L1C_RFC_CMD_ADDR;
    volatile uint32_t *shm = (volatile uint32_t *)(uintptr_t)L1C_CTRL_SHM_ADDR;
    if (cmd->arm_magic != L1C_RFC_ARM_MAGIC || g_tx_active) return;

    uint32_t bb_now = bb_timer_read();
    uint32_t tgt = cmd->target_sf;
    if (tgt & 0x80000000u) {
        uint32_t cur_sf  = (bb_now >> 20) & 0x3ffu;
        uint32_t want_sf = tgt & 0x3ffu;
        uint32_t diff    = (cur_sf - want_sf) & 0x3ffu;
        if (diff > 1u && diff < 512u) {
            cmd->exec_bb28 = bb_now;
            cmd->status    = 0xe0000018u;
            cmd->arm_magic = 0u;
            shm[21]++; /* rfc_splices_err */
            cm7_dsb();
            return;
        }
        if (diff > 1u) return; /* wait for target subframe */
    }

    uint32_t scnt = cmd->spi_cnt, dcnt = cmd->desc_cnt;
    uint32_t spi_copy[64], desc_copy[32];
    if (scnt < 2u || scnt > 64u || dcnt < 5u || dcnt > 32u) {
        cmd->status    = 0xe0000001u;
        cmd->arm_magic = 0u;
        shm[21]++;
        cm7_dsb();
        return;
    }
    for (uint32_t i = 0u; i < scnt; i++) spi_copy[i] = cmd->spi_words[i];
    fpvos_l1c_rfc_prepare_standalone(cmd->desc_words, dcnt, desc_copy);

    int tx = (cmd->txdfe_en == 1u);
    uint32_t b_ticks = 0u;
    const volatile uint32_t *td = (const volatile uint32_t *)(uintptr_t)L1C_TXDFE_DESC_ADDR;
#if defined(S2_BOARD_N3)
    const uint32_t play = tx ? fpvos_txdfe_play_ticks(td[1], td[12]) : 0u; /* at the rate it is sent, not 15.36 MS/s */
    if (tx) b_ticks = play + TXDFE_TAIL_TICKS_V;
    if ((tx && play == 0u) || !tx_n3_program(spi_copy, scnt, desc_copy, dcnt, tx, b_ticks)) {
        cmd->status    = 0xe000002bu;
        cmd->arm_magic = 0u;
        shm[21]++;
        mb->tx_rejects++;
        cm7_dsb();
        return;
    }
#else
    if (tx) b_ticks = ((((td[1] >> 14) & 0x3ffu) + 1u) << 13) + TXDFE_TAIL_TICKS_V;
#endif
    if (tx) {
        if (!fpvos_l1c_tx_safety_check(spi_copy, scnt, dcnt, b_ticks)) {
            cmd->status    = 0xe000002au;
            cmd->arm_magic = 0u;
            shm[21]++;
            mb->tx_rejects++;
            cm7_dsb();
            return;
        }
        cmd->txdfe_widx = txdfe2_submit(td);
    }

    uint32_t exec_bb = bb_timer_read();
    seq0_load_and_fire(spi_copy, scnt, desc_copy, dcnt, 0, 0u);
    cmd->req_bb28  = exec_bb;
    cmd->exec_bb28 = exec_bb;
    cmd->status    = 1u;
    cmd->arm_magic = 0u;
    shm[20]++; /* rfc_splices_ok */
    shm[22] = exec_bb;
    mb->tx_fires++;

    if (tx) {
        uint32_t w_lead = 0u;
        for (uint32_t i = 0u; i < FPVOS_SCHED_WAIT_WORDS; i++) {
            uint32_t ww = desc_copy[FPVOS_SCHED_WAIT_IDX + i];
            if ((ww >> 16) == 0u) w_lead += ww;
        }
        uint32_t end_lin = fpvos_sched_lin(exec_bb) + w_lead + b_ticks + TX_DRAIN_MARGIN;
        while (end_lin >= FPVOS_SCHED_WRAP) end_lin -= FPVOS_SCHED_WRAP;
        cmd->burst_end_lin = end_lin;
        cmd->txdfe_en      = 3u;
        g_tx_end_lin       = end_lin;
        g_tx_from_sched    = 0u;
        g_tx_active        = 1u;
        g_tx_seen_in_ms    = 1u;
    }
    cm7_dsb();
}

/* Autonomous one-reply-per-TDD-cycle scheduler (struct fpvos_sched @ 0x733f8500). */
static void tx_poll_sched(volatile struct fpvos_l1c_mbox *mb, volatile struct fpvos_l1c_hop *hop)
{
    struct fpvos_sched *sc = (struct fpvos_sched *)(uintptr_t)FPVOS_SCHED_BASE;
    struct l1c_rfc_cmd_shm *cmd = (struct l1c_rfc_cmd_shm *)(uintptr_t)L1C_RFC_CMD_ADDR;
    if (sc->enable != FPVOS_SCHED_MAGIC || g_tx_active || cmd->arm_magic == L1C_RFC_ARM_MAGIC) return;
#if defined(S2_BOARD_N3)
    /* The watchdog has tripped and the host is still silent: the AP, which enables us by itself, does not count. */
    if (sc->hb_age > FPVOS_SCHED_HB_MAX || g_tx_fault) return;
#endif

    if (sc->anchor_gen != sc->cur_gen) {
        sc->next_tx   = sc->anchor_tx;
        sc->next_frac = sc->anchor_frac;
        sc->cur_gen   = sc->anchor_gen;
    }

    uint32_t pipe_lead = fpvos_l1c_sched_pipe_lead(sc->lat_total);
    uint32_t now_lin = fpvos_sched_lin(bb_timer_read());
    uint32_t tx = sc->next_tx, frac = sc->next_frac;
    uint32_t rem = 0u;

    for (uint32_t n = 0u; n < 4u; n++) {
        rem = fpvos_sched_sub(tx, now_lin + pipe_lead);
        if (rem >= TX_PRE_LEAD_MIN && rem < (FPVOS_SCHED_WRAP / 2u)) break;
        sc->late++;
        fpvos_sched_advance(&tx, &frac, sc->period_q8);
    }

    if (rem >= (FPVOS_SCHED_WRAP / 2u) || rem > TX_PRE_LEAD_MAX) {
        sc->next_tx   = tx;
        sc->next_frac = frac;
        return;
    }

    /* The radio is to be on another channel before this one would be out: none this time */
    if (hop->seq != hop->done && fpvos_l1c_hop_cuts(hop->at, tx, sc->burst_ticks)) {
        hop->skipped++;
        fpvos_sched_advance(&tx, &frac, sc->period_q8);
        sc->next_tx   = tx;
        sc->next_frac = frac;
        cm7_dsb();
        return;
    }

    uint32_t seq = sc->consume_seq;
    uint32_t k   = seq & 1u;
    struct fpvos_sched_slot *sl = &sc->slot[k];
    if (sl->state != FPVOS_SLOT_READY || sl->seq != seq) {
        /* Give AP until 16,000 ticks (~130 us) before TX-on to finish synthesizing the slot. */
        if (rem > 16000u) {
            sc->next_tx   = tx;
            sc->next_frac = frac;
            return;
        }
        sc->misses++;
        if (sl->state != FPVOS_SLOT_READY) {
            sc->miss_slot += (sl->state == FPVOS_SLOT_PLAYING) ? 0x10001u : 1u;
        } else {
            sc->miss_seq++;
        }
        fpvos_sched_advance(&tx, &frac, sc->period_q8);
        sc->next_tx   = tx;
        sc->next_frac = frac;
        cm7_dsb();
        return;
    }

    uint32_t scnt = cmd->spi_cnt, dcnt = cmd->desc_cnt;
    uint32_t live = sc->flags & FPVOS_SCHED_F_LIVE;
    uint32_t spi_copy[64], desc_copy[32];
    if (scnt < 2u || scnt > 64u || dcnt < 5u || dcnt > 32u) {
        sc->enable = 0u;
        mb->tx_rejects++;
        return;
    }
    for (uint32_t i = 0u; i < scnt; i++) spi_copy[i] = cmd->spi_words[i];
    fpvos_l1c_rfc_prepare_standalone(cmd->desc_words, dcnt, desc_copy);

#if defined(S2_BOARD_N3)
    if (!tx_n3_program(spi_copy, scnt, desc_copy, dcnt, live != 0u, sc->burst_ticks)) {
        sc->enable = 0u;
        mb->tx_rejects++;
        tx_force_safe_off();
        return;
    }
#endif
    if (live && !fpvos_l1c_tx_safety_check(spi_copy, scnt, dcnt, sc->burst_ticks)) {
        sc->enable = 0u;
        mb->tx_rejects++;
        tx_force_safe_off();
        return;
    }

    if (live) {
        if (!g_tx_inited) (void)txdfe2_init();
        afe_tx2_power(1u);
    }

    /* Sample live BB_TIMER_0 right after AFE pre-warm, and only ring TXDFE2 doorbell
     * once wait is verified in-bounds so we never leave orphan descriptors in TXDFE2. */
    uint32_t fire_bb  = bb_timer_read();
    uint32_t fire_lin = fpvos_sched_lin(fire_bb);
    uint32_t w = fpvos_sched_sub(tx, fire_lin + pipe_lead);
    if (w < FPVOS_SCHED_WAIT_MIN || w > FPVOS_SCHED_WAIT_MAX) {
        if (live) afe_tx2_power(0u);
        sc->late++;
        fpvos_sched_advance(&tx, &frac, sc->period_q8);
        sc->next_tx   = tx;
        sc->next_frac = frac;
        cm7_dsb();
        return;
    }

    if (live) {
        cmd->txdfe_widx = txdfe2_submit_ring(sc->txdfe[k]);
    }

    int patch_w = (sc->flags & FPVOS_SCHED_F_WAIT) ? 1 : 0;
    seq0_load_and_fire(spi_copy, scnt, desc_copy, dcnt, patch_w, w);

    sl->state       = live ? FPVOS_SLOT_PLAYING : FPVOS_SLOT_FREE;
    sc->last_slot   = k;
    sc->last_wait   = w;
    sc->last_bb28   = fire_bb;
    sc->consume_seq = seq + 1u;
    sc->fires++;
    mb->tx_fires++;

    if (live) {
        uint32_t end_lin = tx + sc->burst_ticks + TX_DRAIN_MARGIN;
        while (end_lin >= FPVOS_SCHED_WRAP) end_lin -= FPVOS_SCHED_WRAP;
        cmd->req_bb28      = fire_bb;
        cmd->burst_end_lin = end_lin;
        cmd->txdfe_en      = 3u;
        g_tx_end_lin       = end_lin;
        g_tx_slot          = k;
        g_tx_from_sched    = 1u;
        g_tx_active        = 1u;
        g_tx_seen_in_ms    = 1u;
    } else {
        sc->done++;
        mb->tx_done++;
    }

    fpvos_sched_advance(&tx, &frac, sc->period_q8);
    sc->next_tx   = tx;
    sc->next_frac = frac;
    cm7_dsb();
}
