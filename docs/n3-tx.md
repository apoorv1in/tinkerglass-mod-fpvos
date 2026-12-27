# N3 transmit: what the code assumes from the Goggles 3

Test builds with transmit on have since paired and shown video on one N3, at gain codes up to `0x15`; output power and
timing were **not measured**, so the rows below are still unsettled. Each one is a
Goggles 3 board fact in the upstream code (`76b21bb`; line numbers are of that commit and drift as the N3 port goes on).

## What the code does on the N3 now

- **Transmit is off**: `tx_live` in `contract.json` is 0 for `zv300`. The N3's radio image then holds no transmit driver,
  its AP refuses a live program, and `join` and `tx-cal` refuse `--live-tx`. A session on the N3 only receives.
- The board values come from `contract.json`: pins `fem_5g_tx` (`0x14`) and `fem_5g_rx` (`0x4b`), `txdfe_5g_lane` 0 with
  its two addresses (the lane is from DJI's antenna table, see "Chip and digital lane"), and both chips' ports. The antennas on the
  transmitting chip are muted with `rx_off`.
- `fpvos_sched_n3_safe()` (`include/fpvos_tx_sched.h`), run on the AP and again on the L1C before each burst, accepts
  only: transmit on, pins to `0x14`, that lane's gate and start, transmit off, a wait of 72 ticks for each of its SPI
  words, pins to `0x4b`; the pins on for no longer than a burst and that wait. Any other pin, bank, lane, chip or
  unknown word is rejected. A program that is not live may hold only
  waits and a bank select, so a dry run cannot move a pin.
- The L1C replaces the final `0x4b` with what the present gain wants, so an amplifier that was bypassed stays bypassed.
- A dry run of the scheduler needs an image built with `tx_live` 1, started without `--live-tx`.

All of it is tested on a PC only.

## Observing DJI's transmitter

**Do not run this beside an O4 link: it cannot work as written.** `tools/n3_tx_survey.c` needs OpenOFDM's radio
hook. OpenOFDM's loader (`view/load.c`, `radio_load`) stops DJI's radio service and resets the radio chip to put the
hook in, so DJI's link is gone, and its `radio_stock` notes that the service beside a hooked radio writes a blank
pairing over the current one. Do not start the service again while the hook is in. No other way to read the radio's
memory during a DJI link is known.

The rest of this section describes what the tool would read.

What it prints: pad routing (`0x400050d0`), GPIO banks (`0x5200c810`), TXDFE lanes, AFE TX gates and clocked AFE TX
lanes, and every distinct sequencer program seen in `0x5200d000` with its SPI words (`0x5200d800`). "DJI's program"
below means such a program that transmits.

Not known:

- that any program is caught: a burst lasts at most about 2 ms and the slots are rewritten all the time, so a
  snapshot can miss one or mix two. Believe what repeats;
- that DJI transmits through this sequencer (MDM_SEQ0) as the G3 code does. No TX program at all is itself a finding;
- that these reads have no side effects, and that a block without a clock answers. The address is printed before each
  read, so a hang shows where. Power-cycle after one;
- the RF chips' registers: reading them needs writes on their SPI bus, so the tool does not.

`view/n3_rf_survey.h` (OpenOFDM) does read the chips, by writing bank selects: not for use beside a live DJI link.

## Checked against an N3 reading (2026-12-24)

OpenOFDM's `rf_survey` readings of a tuned N3 under DJI's radio firmware (5658, 5769, 5880 MHz; not transmitting)
against what this code writes on the G3. There is no G3 reading to compare with, and DJI's `l1c.img` on the goggles is
encrypted (`IM*H`).

| Item | N3 reading, both chips | G3 code | Result |
|---|---|---|---|
| Banks 3 and 8, `42 43 44 46 47 4b` | `69 07 22 f3 0f 16` | the same | match |
| Banks 3 and 8, `40 41 45` | `36`/`38`, `00`/`01`, `00`/`01` | `64`, then `00` | differ; they change with the channel, so likely per-tune calibration |
| Bank 0 TX route `11`, `39` | `0b` | `0b` | match |
| Bank 0 TX enables `10`, `38` | `00` | `00` until a burst | match |
| FEM bank 1 `0x5200c814` while receiving | `4b` | `4b` | match (`08 \| 40 \| 01 \| 02`, the four LNA-on patterns) |
| Bank 2 `0x5200c818` idle | `02` | `02` | match |

This settles the receive-state values only; rows 45 and 46 below are confirmed for receive, not for transmit. Still
unknown: which chip and SPI port transmits, the TXDFE and AFE TX lanes, the pin pattern during a burst, gain codes and
timing. None of them shows in a reading without a transmission.

## Read from DJI's N3 L1C code (2026-12-24)

Disassembly of OpenOFDM's runtime dump `l1c_itcm_71000000.bin` (DJI firmware: keep it and any listing out of git).
All dumps are kept in `D:\Projects\FPV\n3\images` and must not be deleted (copied there 2026-12-24 from
`I:\OPENOFDM`: the L1C memory dumps, RF surveys, IQ captures and `iq_trim.txt`).
The routine that builds the transmit-on SPI words is at `0x71012d80`; its register table is at `0x20000f56` in DTCM.

| Item | N3 code | G3 builder (`service/ar8030_tx.c`) |
|---|---|---|
| 5.8 GHz chain 0 | `0780 7c00 160f 1007 [7c03 7291 7c00] 166b/167b` | the same, with a gain write `17xx` before `160f` |
| 5.8 GHz chain 1 | `3e0f 3807 [7c08 7291 7c00] 3e6b/3e7b` | the same, gain `3fxx` |
| Second variant (`72 91`, then `7b`) | taken when two config bytes are 1 and 2 | no option in the mod |

The same register table holds the gain registers `0x17` and `0x3f` for 5.8 GHz, as in the G3 builder. The
receiver-mute words of the G3 builder (`k_rx_mute_on`) are also DJI's, word for word (`0x71012ac0`).

### Timeline and pins (decompiled with Ghidra 11.1.2)

An earlier version of this section said that pins 22/23 are the transmit enables, that 12/14 must be low, and that `0x57`
must not be used on an N3. **All three were wrong**: those steps exist in the code but are switched off on this board.

DJI queues the steps of a slot from tables in DTCM (id, time in 122.88 MHz sequencer ticks from the slot edge, routine, check);
`0x7100df90` chooses them by direction: transmit `0x20001738` or `0x20001948`, its end `0x20001b08`; receive `0x20001328`
or `0x20001508`, its end `0x20001698`. A pin step is one pin, `0x20000000 | bank<<23 | bit<<17 | level<<16 | 1`, or a
whole bank, `0x28000000 | bank<<24 | value<<16 | 1`.

| Time (ticks) | µs | Transmit step |
|---|---|---|
| -2839 or -2218 | -23.1 or -18.0 | transmit-on SPI words |
| **-480** | **-3.9** | **amplifier pins on: whole bank 1 (`0x71011894`, table `0x71047340`)** |
| +200 | +1.6 | pins of an amplifier no longer wanted go low (only when the antenna changes) |
| end +500 | +4.1 | transmit-off SPI words (`0x71012c80`) |
| end +550 | +4.5 | bank 1 = `0x00` |

The unit is read from the code (the step times go unscaled into the sequencer's waits and into a converter that counts
122880 ticks a subframe), not measured. Our N3 program keeps DJI's order at the end: transmit off, then the pins.

Bank 1 (`0x5200c814`) at 5.8 GHz; the receive columns are from OpenOFDM's `N3-L1C-MAP.md`:

| Amplifier | Pins | Transmit | Receive | Receive, bypassed |
|---|---|---|---|---|
| A (antenna 0) | 10, 11, 12 | `0x14` | `0x08` | `0x18` |
| B (antenna 1) | 13, 14, 15 | `0xa0` | `0x40` | `0xc0` |
| antenna 2, 3 | 8, 9 | none: receive only | `0x01`, `0x02` | - |

- Both amplifiers at once: `0xb4`. All off: `0x00`.
- **The G3's `0x57` is `0x14` plus the other three receive amplifiers (`0x43`)**, so both boards drive amplifier A alike.
  DJI's N3 code writes `0x14` alone, with every receive amplifier off. Use `0x14` on the N3, then `0x4b` for receive.
- **Checked by running DJI's own routines in a PC emulator (2026-12-24)**, on the N3 dump with its live table pointer
  (`0x47340`; the core sees its ITCM at 0). The transmit routine (`0x11894`, step `c3`) gives bank 1 = `0x14` for
  antenna 0, `0xa0` for antenna 1 and `0xb4` for both. The receive routine (`0x13f54`, step `a2`) reads the same table
  and gives `0x4b` for all four antennas, the value read from the real goggles at 5658, 5769 and 5880 MHz. So the table
  and the band row are confirmed on hardware; `0x14` itself has not been measured during a transmission.
- The pin functions fit the control table of a comparable 5 GHz front end (CP85743-11: transmit 1/0/1, receive 0/1/0,
  bypass 0/1/1, off 0/0/0). The part on the N3 (marked `HGWF`) is not identified.
- Steps that are off here: 22/23, 16/17 and 11-15 (id `cd`-`d1`, `d4`, `d5`) need band code 6 or 7 and a board byte
  (`0x20038d78+0xcc`) that is 0; 12/14 (`d6`, `d7`) need byte `+0x135`, also 0. Ids `bf`-`c2` are empty routines.

### Chip and digital lane

- **RF chip: SPI port 1, as on the G3.** Only antennas 0 and 1 have transmit pins, and on the N3 they are on port 1.
  This is an inference from the wiring: DJI's own list is port 1, then port 0, and it sends transmit-on to both.
- So on the N3 the transmitting chip also receives antennas 0 and 1. `rx_mute` (which mutes the *other* chip) does not
  fit: use `rx_off`, or mute that chip itself.
- Gate and start words are the G3 builder's: gate `0x38800000 | lanes<<18`, start `0x30010000 | lanes<<18`, stop
  `0x30000000 | lanes<<18` (`0x71013ed0`, `0x710149e8`).
- The lanes' registers are `0x3000` apart: lane n at `0x52081000 + n*0x3000`, its ramp table at `+0x2f00`, its reset bit
  n + 1 (DJI's lane setup, `0x73018bd8`). It sets up all four lanes alike, so it does not tell which one is used. The AFE
  lanes being `0x100` apart from `0x48059400` is assumed from the G3's.
- **TXDFE lane: 0 for antenna 0 at 5.8 GHz.** DJI's antenna table, read from the L1C memory dump (context
  `0x20038d78`, TX entries at `+0x124`, sub-tables at `+0x11c`), gives each antenna a lane in bits 5-6 of its sub
  byte: above 3 GHz antenna 0 is lane 0 and antenna 1 lane 1 (below, lanes 2 and 3). That the slot's gate and start
  mask is filled from this table is inferred: the normal writer of that list was not traced, and the dump holds no
  transmit gate step. Not yet confirmed on air.

All of this is read from code and from one dump, not measured during a transmission. Two bursts of our
own with these settings (pins `0x14`, lane 0, port 1, gain 0x00) were heard on air on 2026-12-24, the second with the
intended waveform (n3-test-plan.md, step 5). That confirms chip and lane. It does not show that the amplifier is
fully on or that the power comes out of antenna 0: output power is unmeasured.

### Not determined

- The lane on air, see above.
- Gain codes used during a burst, and the largest safe one.
- Real output power: no code reading gives it.

## Open facts (looked up 2026-12-25; web sources and local logs, nothing measured)

### Only amplifiers A and B (PA0, PA1) transmit: **from DJI's code, not measured**

The N3 code has transmit pins for antennas 0 and 1 only; 2 and 3 are receive only ("Timeline and pins" above). Not
confirmed by a measurement or an outside source. The FCC 5 GHz grant is marked MIMO, which does not say how many or
which antennas transmit, and the filing's antenna datasheet was not readable (HTTP 403).

### Published power

| Figure | 5.8 GHz | Source |
|---|---|---|
| FCC grant, conducted, 5727.5-5847.2 MHz | 0.783 W (about 28.9 dBm), 24 Oct 2024 | <https://fccid.io/SS3-TKGSM24> (third-party copy of the FCC filing) |
| DJI's limit, EIRP, FCC | < 33 dBm (CE < 14, SRRC < 30) | <https://www.dji.com/goggles-n3/specs> |

- A third-party copy of the user guide, seen only as a search excerpt, gives < 30 dBm for FCC
  (<https://manuals.plus/dji/tkgsm24-goggles-n3-for-drone-manual>). Not reconciled with DJI's page.
- **Not read:** the FCC test reports (per chain, per bandwidth): fccid.io answered HTTP 403.
- These describe DJI's firmware. **They are not a safe gain or power limit for this code.**

### DJI's radio logs and state codes: **partly known**

- `/blackbox/flight*/sdrs/SDRUART-*.log` on an N3, as reported by another project
  (<https://github.com/nitinbngowda/OpenN3Display/issues/15>); not checked on these goggles. It is the radio chip's text
  output (`cp state`, `sdr state`, `ssfn`). `S2Whole-*.log` is binary telemetry. Copies from an O4 link check are in
  `D:\Projects\FPV\n3\images\logs\o4link-1224` (private: keep out of git).
- `cp state` / `sdr state`, from the AnalG3N project's findings (`findings/sdr/radio-control-and-telemetry.md`): 7/6
  linked, 8/6 passing, 2/4 unlinked. Our `SDRUART` copies show 7 and 6 throughout.
- The same project lists the CP state of DJI's auto-test reply (DUML `09/55 0002`) as `00` idle, `07` search, `0a` L1C
  error. There 7 means search, so the two may not be one numbering. **Unresolved; other codes unknown.**

### Registers not to write: **OpenDJI's own list not read**

The OpenDJI repository (<https://github.com/LAP87/OpenDJI>) could not be read in this pass. Code taken from its hook
(`tinkerglass-mod-analog`, `hook/hook.c`, `is_write_forbidden`) refuses writes to:

| Range | What |
|---|---|
| `0x52080000`-`0x5209ffff` | transmit blocks (TXDFETOP, TXDFE, TXSRP, TXBRP) |
| `0x50013150`-`0x5001315f` | CP and TX core release registers |

That is a receive-only rule, not a list of what damages hardware: this code's transmit path has to write TXDFE. Whether
OpenDJI names other registers is **unknown**.

## Assumptions

### Which chip and which digital path

| G3 assumption | Where | What settles it on N3 |
|---|---|---|
| The TX chip is on RFC SPI port 1 (and ant 0/1's chip on port 0) | `contract.json:108-109`, `include/ar8030_tx.h:93-104`, `dsp/m7/l1c/rfic.c:417-426` (emergency off), `rfic.c:632-638`, `service/fpvos_cmd_txcal.c:373` | Port bits of the SPI command in DJI's program that carries `10 07` / `38 07`. Read from code: port 1 on the N3 too, but there it is ant 0/1's chip ("Chip and digital lane" above) |
| TXDFE lane 2 at `0x52087000` | `contract.json:110-111`, `dsp/m7/l1c/txdfe.c:18`, `include/ar8030_tx.h:107-111`, `service/ar8030_tx.c:477` | Lane bits (18..21) of the `0x3880`/`0x3001` words in DJI's program; which `txdfe lane` dump changes while it transmits |
| TXDFE2 reset is bit 3 of `MDM_RST_BASE+0xd8/0xdc` | `dsp/m7/l1c/txdfe.c:114-117` | Follows from the lane; the reset bit itself is not observable by sampling. Confirmed in DJI's lane setup: bit n + 1 for lane n |
| AFE TX lane 2 at `0x48059600`, its DAC gate `0x480580a8` | `contract.json:115`, `txdfe.c:21,68-101`, `rfic.c:138-175` (cold boot) | `afe tx gate` words and which clocked `afe tx` lane is powered during bursts |
| TX sample buffers in `0x73100000..0x731ffff8`, the bank TXDFE2 can fetch | `contract.json:76`, `dsp/m7/ap_fpvos.c:130-133`, `include/fpvos_tx_sched.h:274` | Buffer address in the lane's descriptor ring in the TXDFE dump. A different lane may need a different bank |
| DAC rate 247 MHz | `service/ar8030_tx.c:614`, `include/ar8030_tx.h:330` | N3 AFE PLL setting as running under DJI; resampler word of DJI's TXDFE descriptor |

### Front end (the part that can damage hardware)

| G3 assumption | Where | What settles it on N3 |
|---|---|---|
| FEM bank 1 (`0x5200c814`) is `0x57` for TX chain 0, `0x4b` for all-RX | `service/fpvos_join.c:1589-1592,1020`, `service/fpvos_cmd_txcal.c:384-385,405`, `include/ar8030_tx.h:190-191` | GPIO words in DJI's program before and after the burst, and `pins` lines. Read from code: `0x4b` for receive is right, transmit is `0x14` alone ("Timeline and pins" above) |
| Bank 2 (`0x5200c818`) is `0x01` during TX, `0x02` idle | `service/fpvos_join.c:983,1614-1619`, `include/ar8030_tx.h:192-194` | Same |
| RX sets `0x4b` in bank 1 | `dsp/m7/l1c/rxdfe.c:281-291`, `rfic.c:612-623` | N3 RX port (not a TX item, but these writes also decide what the PA pins are during RX) |
| Restoring RX pins and writing `0` to bank 1 on stop are safe | `rfic.c:427-428,812-813`, `rxdfe.c:740` | N3 idle values in the first `gpio` dump under DJI |
| Power-up levels of the pins around the RF reset | `rfic.c:77-95` | N3 stock boot code; a linked-state dump does not show it |
| Pad routing `0x400050d0 = 0x00010060` | `rfic.c:77,618` | `pad routing` dump under DJI (all 68 words; the code sets one) |
| The pre-fire safety check needs no GPIO rule | `include/fpvos_tx_sched.h:208-267`, `include/fpvos_l1c_lite.h:538` | Not an observation: it validates SPI words only. Done for the N3: `fpvos_sched_n3_safe()` |

### RF chip programming

| G3 assumption | Where | What settles it on N3 |
|---|---|---|
| TX is chain 0 (`0x10=07`, gain in `0x17`), chain 1 is `0x38`/`0x3f` | `service/ar8030_tx.c:340-366,386-394`, `service/fpvos_join.c:888-896`, `service/fpvos_cmd_txcal.c:373,413-415` | Enables and gain registers in DJI's SPI words; which antennas DJI uses (it may alternate) |
| Output route `0x11`/`0x39 = 0x0b` | `service/ar8030_tx.c:345`, `rfic.c:591`, `fpvos_tx_sched.h:250` | SPI words if DJI writes it per burst; otherwise unobserved (set at DJI's boot) |
| TX tank and bias values of banks 3/8 | `rfic.c:586-592`, `fpvos_tx_sched.h:238` | Not visible in a linked-state capture. Stock N3 init, or a chip read while no link depends on the bus |
| Gain codes up to `0x15` are safe | `fpvos_tx_sched.h:206,246`, `include/ar8030_tx.h:59-60`; `contract.json` `tx_safe_gain_max` (21 = `0x15`) | DJI's `0x17`/`0x3f` values give a range in use, not a safe limit: the G3 figure says nothing about the N3 PA. Start at 0 and measure output power |
| Muting the other chip's RX (ant 0/1) and the TX chip's (ant 2/3) during a burst | `service/ar8030_tx.c:400-401,414`, `service/fpvos_join.c:1592,1693-1694` | `20 00`/`28 00` words and their port in DJI's program. The builder refuses to mute the TX port, so port and antenna mapping must be right together |

### Timing

| G3 assumption | Where | What settles it on N3 |
|---|---|---|
| `TXDFE_ADVANCE` 3348 ticks, pre-slot 5280 | `include/ar8030_tx.h:42-44`, `contract.json:72`, `service/ar8030_tx.c:180` | Wait words around the `0x3001` start in DJI's program; then on air against the air unit (it hears us or not) |
| RFC start latency and lite latency | `contract.json:73,165`, `service/fpvos_join.c:1585,1647,1903` | Same; software-path latency can only be measured with our own firmware, program-only (dry run) |
| Sequencer lead limits and drain margin | `dsp/m7/l1c/txdfe.c:34-35` | Dry run on N3 |
