# Goggles N3: test plan

The on-goggles work that remains, in the order to do it. Read [n3-debug.md](n3-debug.md) first; transmit facts are in
[n3-tx.md](n3-tx.md), the port's state in [n3.md](n3.md). None of these steps has been run unless it says so.

The table and results are as of 2026-12-25. Since then the gain limit was raised from 3 to `0x15`
(`tx_safe_gain_max`), and the installed mod has been used with transmit on ([n3.md](n3.md)).

**Every step needs the owner's OK before it starts**, each time, including repeats with a changed option. Do not go to
the next step until this one passes.

| Step | What | State on 2026-12-25 | Transmits | Can damage an amplifier | Replaces the P1's pairing |
|---|---|---|---|---|---|
| 1 | Receive, each antenna | Passed; antenna 3 weak | No | No transmission | No |
| 2 | DSP image | Ran; processor load not measured | No | No transmission | No |
| 3 | Picture check with a replay | Passed | No (radio untouched) | No | No |
| 4 | Scheduler dry run | See the step | No | Not intended | No |
| 5 | First weak burst | See the step | **Yes** | **YES** | No |
| 6 | Watchdog | Freeze passed; no kill while transmitting | **Yes** | **YES** | No |
| 7 | Pairing | Passed once, not 10 of 10 | **Yes** | **YES** | **YES** |
| 8 | 10 minute video | Not run; 2 minutes passed | **Yes** | **YES** | No (needs step 7) |
| 9 | Installed mod: exit and restore | Not run; installing writes `/vendor` | Only if the build has `tx_live` 1 | As step 8 then | No |

"`tx_live` 1" means changing `"tx_live": { "zv300": 0 }` in `contract.json` and packing again. The repository keeps 0;
the transmit runs so far used a separate test copy. Whether to change it is the owner's decision. A build made that way
also accepts `--live-tx`: from then on, leaving the option out is the only thing that keeps a `join` or `tx-cal` run
from transmitting.

## Always

- Antennas, or 50 ohm loads, on **all** antenna ports, from before power-on. Never transmit into an open port.
- No O4 aircraft powered, no Analog or OpenOFDM open. Do not install, flash or write `/system` or `/vendor`.
- Fan on the P1.
- Before each step the goggles are stock: `adb -d shell 'getprop init.svc.dji_sdrs_agent'` prints `running`, and the
  USB ID inside the goggles is `2ca3:1020` (command in [n3-debug.md](n3-debug.md)).
- Redact `ground <8 hex>` and `peer=<8 hex>` in any log that leaves the goggles: they come from chip serials.
- IQ captures go to `D:\Projects\FPV\n3\images` under new names. Nothing there is deleted or overwritten.

### Getting back to stock

1. A run that ends normally, or by `timeout` or Ctrl-C, restores by itself and prints
   `fpvos_view: stock O4 radio is back`.
2. If it was killed or the USB ID is not `2ca3:1020`: `adb -d shell "$T/bin/fpvos_view stock"`.
3. If it prints `RESTORE FAILED`, or the goggles do not respond: hold the power button to switch off, then start again.
   The radio firmware is only in RAM. Report it before anything else.

With the radio stopped mid-burst, step 3 is also how to be sure nothing is still transmitting.

## Set up (steps 1 to 8)

Pack for `zv300` ([n3.md](n3.md), "Build"). From the zip take `fpvos_view` and the `.bin` images (`unzip -l` shows
their paths) into a folder `fpvos_t/` with `bin/fpvos_view`, `assets/*.bin` and an empty `data/`. The binary looks for
`assets/` beside its `bin/`. In Git Bash:

```sh
export PATH="/d/Android/android-sdk/platform-tools:$PATH"; export MSYS_NO_PATHCONV=1
T=/data/local/tmp/fpvos_t
adb -d push fpvos_t /data/local/tmp/
adb -d shell "chmod 700 $T/bin/fpvos_view; $T/bin/fpvos_view self-test"
```

Runs that take the radio start under `nohup` with a `timeout`, so that losing USB does not skip the restore:

```sh
adb -d shell "cd $T && nohup timeout -k 15 60 bin/fpvos_view join ... > log.txt 2>&1; cat log.txt"
```

In the commands below, `run N ...` stands for that line with a `timeout` of `N` seconds and `bin/fpvos_view ...`.
Every `join` needs `--assets=$T/data` (where the pairing file is kept).

When done: `adb -d shell "rm -rf $T"`. After step 7, `data/pair` holds the pairing; keep `T` until step 8 is over.

## Step 1: receive, each antenna

- Connect: the P1 on, on CH 11 (the mod's `--channel=15`, 5839 MHz), unlinked, a metre or more away.
- Touches: radio RAM and tuning. Nothing transmitted.

One run for each antenna, `A` = 0, 1:

```sh
run 60 join --assets=$T/data --channel=15 --ant=A --no-both --no-seek --seconds=10
```

As built now, `--ant=1` with `--no-both` decodes antenna 0 (the DSP takes the first antenna of the ring), and
`--ant=2` and `3` are refused: the ring holds antennas 0 and 1 (`--quad` uses all four). Antennas 0 and 1 added:
`--ant=1` without `--no-both`.

- Pass: `rhythm LOCKED` or `LOCK` in the `join: t=` lines, `bursts=` nearly all received, `bcn=` rising,
  `stock O4 radio is back`.
- Stop: no restore, a hang, or an antenna that hears nothing while the others do (check its cable, then stop and look
  at the port mapping before anything transmits).
- Known, 2026-12-24: the runs for antennas 0 and 1 gave about 94-98 % good words; both decoded antenna 0. The run
  "both" had no `--ant=`: antenna 0 without the DSP (`armed`, 0 blocks). The runs for 2 and 3 were antenna 0 at the
  highest gain (about 1 % good words). Antenna 1 has a share in the sum of a later run with both (`sum=22/27`).
  Antennas 2 and 3 alone were not received by those runs.
- All four, 2026-12-25: the same line with `--quad` in place of `--ant=A --no-both`, `tx_live` 0 build. 1635 of 1636
  bursts and 9015 of 9224 words good, no late DSP jobs (average 481 us, longest 638 us), stock restored. Gain as
  printed, antennas 0 to 3: -44/-42/-62/-26; share in the sum: 20/11/16/1. Antennas 0 to 2 receive; antenna 3 is far
  weaker in this one run (not yet known whether the antenna, the connector, its place or the code). The owner knows of a
  fault with one antenna; left aside for now.
- Repeated 2026-12-25 with the radio images of upstream 49aa97b and the N3 gain limit of 3: antenna 0, 1637 of 1637
  bursts and 9021 of 9226 words good; antennas 0 and 1 added, 1635 of 1636 and 9020 of 9224. Nothing transmitted, stock
  restored.

## Step 2: DSP image

Same as step 1, with the DSP files in `assets/`, antennas 0 and 1 (`--ant=1`, without `--no-both`). Nothing transmitted.

- Pass: no `could not stage the DSP image`, lock and bursts as in step 1, restore succeeds. Note the CPU load here and
  in step 1 (`top` in a second shell) to see what the DSP saves.
- Stop: a hang or a failed restore. Take the DSP files out again and report.

## Step 3: picture check with a replay

The radio is not touched. Look at the panel: the earlier run (415 of 415 decoded) was never seen by eye.

A replay opened at 1280x720 (the default) shows the picture in its own size in the middle: the 2D engine that enlarges it
on the Goggles 3 is switched off on the N3 ([n3.md](n3.md), "The menu, settings and video modes").

The file is one recorded with `FPVOS_VIDEO_SAVE=FILE` set for a `join` (Goggles 3, or later step 8), up to 16 MiB.

```sh
adb -d push video.rec $T/
adb -d shell "cd $T && timeout -k 5 60 bin/fpvos_view replay video.rec --width=1280 --height=720 --fps=60"
```

For a 1920x1080 recording give `--width=1920 --height=1080`.

For a single Annex-B HEVC picture use `--raw-hevc`; it repeats until the `timeout`.

- Pass: the right picture on the panel, `replay done (... errors=0)` with `decoded` equal to `submitted`, and the
  goggles' own screen returns. The exit code is 0 even with decode errors: read the counts.
- Stop: a black or corrupted picture, a hang, or the display not coming back (restart the goggles).
- Run 2026-12-25 with a 1920x1080 test picture and `--raw-hevc`: all frames decoded, no errors, and the picture was seen
  on the panel.

## Step 4: scheduler dry run, nothing transmitted

**Passed on 2026-12-24** (P1 on, 15 s): 2,631 replies scheduled, 25 skipped ("slot not ready", 0.9 %, cause not known),
`late=0`, `wd=0`, stock radio restored, nothing in the P1's gap on an ESP32-C5 beside the goggles.

With `tx_live` 0 the scheduler's transmit part is not in the image. Build with `tx_live` 1 and give **no `--live-tx`**. The log must say `DRYRUN (RF OFF)`; if it does not, stop the run.

The dry program holds only waits and an SPI bank select, and the AP and L1C refuse anything else, so the amplifier pins
cannot move. It does start the transmit lane's DAC block and TXDFE once when tuning: this is the first time transmit
code runs on the board.

- Connect: all ports loaded or with antennas; the P1 on.

```sh
run 60 join --assets=$T/data --channel=15 --ant=1 --ul-us=3285 --seconds=10
```

The air unit is needed: the radio makes replies only while it follows one that is its own. With `--free-run` and no air
unit, 2 replies were scheduled and 1,774 skipped. An air unit paired to another ground is ignored unless `$T/data/pair`
holds that ground's address (`ground <8 hex>`, serial-derived: do not print or share it); remove the file afterwards.

- Pass: `DRYRUN (RF OFF)`, `join: scheduler configured`, `fire=` rising, `miss=`, `late=`, `wd=` at or near 0,
  reception unchanged from step 1, nothing seen on an SDR at 5839 MHz, restore succeeds.
- Stop: any signal on the SDR, a `wd=` count, reception lost, a failed restore.

This tests the cadence only, not the moment a burst would start on air.

## Step 5: first weak burst

**This can destroy an amplifier.** No gain value is known to be safe for this board's amplifier, and no output power has
been measured. Ask the goggles' owner first.

**Tried once on 2026-12-24, nothing transmitted:** the L1C refused the program (`mbox status=0xe000002b`, `splices ok=0
err=1`) and the stock radio came back. Its N3 check compares the time the amplifier is on with the burst's length, and
the single-burst path worked that length out for 15.36 MS/s while the burst is sent at 5.6 MS/s: 24,576 ticks instead of
53,131. The length now comes from the descriptor's own rate (`fpvos_txdfe_play_ticks()`); the limit is unchanged. Images built before that refuse every single burst.

**Then two bursts on 2026-12-24** (antenna 0, gain 0x00, 1024 samples, CH 15), after the fix. Both: `splices ok=1 err=0`,
`mbox status=0x00000001`, stock radio restored. Heard by an ESP32-C5 next to the goggles (receive only).

- Second burst: the C5 caught its last 60 us. The magnitudes match the staged samples (made again on the PC) with
  r = 0.969, best at 122.6 us into the burst, ending at 182.6 of 182.9 us; at any other place r is at most 0.32. The
  signal then drops to the noise. The first 123 us fell into a pause of the C5. Magnitudes only: this does not show the
  carrier offset, whether I and Q are swapped, or the output power.
- After the first burst antenna 0 received the P1 as before: 9022/9225 words (9024/9228 before). Not repeated after
  the second.
- The C5 is the only witness. On the N3 `tx-cal` listens on antenna 0, muted during the burst, whatever `--ant-rx`
  says (2 and 3 are not captured), so its `onset` is no measurement: -385 us
  and +1117 us in the two runs. Do not use the `rfc_start_latency_ticks` it suggests.
- `mbox status=0xe000002c`: the pins had not gone back to receive at the end of the burst; everything was switched off.
  Stop there.
- 1024 samples hold only the fixed start of a reply (preamble and training), no header or data.

**100 bursts on 2026-12-25**, same settings, in groups of 16 (`tx-cal`'s limit) with the stock radio restored and checked
between groups: 100 of 100 `mbox status=0x00000001`, none late or missed. The C5 recorded 76 of them whole (the others
fell partly into its pauses): all 182 or 183 us long, r = 0.91 to 0.98 against the staged samples (median 0.96), noise right
after the end, no strong signal longer than 183 us. The level at the C5 moved between 37 and 86 of 255 and did not fall
over the run; why it moves is not known. A live `tx-cal` run now stops at the first fault.
Antenna 0 received the P1 as before afterwards: 9016/9222 words.

`--burst=1024` is 0.18 ms of signal; with the flush and tail the amplifier is on for about 0.46 ms.

- Connect: all ports loaded or with antennas. An SDR or spectrum analyser watching 5839 MHz at antenna 0, through an
  attenuator if cabled. P1 off. Local rules for 5.8 GHz apply.

First look at the program without transmitting (no `--live-tx`). This does not run the L1C's check of a live program:

```sh
run 60 tx-cal --assets=$T/data --channel=15 --ant-rx=2 --no-lock --shots=1 --burst=1024 --tx-gain=0x00 --dump-prog
```

`tx-cal` refuses options it does not know. Then one burst, the shortest, at the lowest
gain:

```sh
run 60 tx-cal --assets=$T/data --channel=15 --ant-rx=2 --no-lock --shots=1 --burst=1024 --tx-gain=0x00 --live-tx
```

`tx-cal` cannot listen to antenna 2 or 3 (it gets antenna 0, muted during the burst), so its `onset` and latency figures
mean nothing on the N3; only the SDR shows the burst. `--no-txdfe` and `--prog=` are refused by
the N3's check.

- Pass: one short signal on the SDR, no `splice failed`, no `STALL`, receive still works, restore
  succeeds, the amplifier not warm.
- Stop at once, and switch the goggles off: a signal that stays on, heat, `STALL`, or a much stronger signal than
  expected. No signal at all is a stop too: do **not** raise the gain to look for it; the lane may be wrong
  ([n3-tx.md](n3-tx.md)).
- After it: step 1 again for all four antennas, and check an O4 link if one is at hand.

Then, only with a new OK: 100 bursts at gain 0, `--burst=` left at its full reply length, as six runs of
`--shots=16 --gap-ms=1000` and one of `--shots=4`. Every burst must end on time on the SDR.

`tx-cal` says `NOT restored` if the restore failed. Check the USB ID as well.

## Step 6: watchdog

**Passed with transmitting off on 2026-12-25.** A `join` without `--live-tx` (build with `tx_live` 1) was frozen with
`kill -STOP` for 1 s: `wd=1`, 289 replies scheduled and none after, stock radio restored. A second dry run killed with
`kill -9` left the radio unrestored until `fpvos_view stock`, which brought it back. Not tested: the cut-off while
transmitting on the goggles. The N3 radio code now also ignores the AP re-enabling the scheduler while the host is silent.

Both repeated on 2026-12-25 with the radio images of upstream 49aa97b and the N3 gain limit of 3. Freeze (`tx_live` 1
build, P1 on): replies stopped, `wd=1`, stock radio restored, as before. Kill (`tx_live` 0 build): restored by
`fpvos_view stock`.

**Freeze with transmitting on: passed on 2026-12-25** (paired P1, `--tx-gain=0x00`, `join` frozen for 2 s with
`kill -STOP`): `wd=1`, the reply count stopped, stock radio restored. The evidence is the radio's own counters; no
independent RF recording (the ESP32-C5 heard nothing, not even the P1). `kill -9` while transmitting, as below, has not
been run.

- Connect: as step 5.

```sh
adb -d shell "cd $T && nohup timeout -k 15 60 bin/fpvos_view join --assets=$T/data --channel=15 --ant=1 --ul-us=3285 --free-run --live-tx --tx-gain=0x00 --seconds=3 > log.txt 2>&1 &"
```

The window is short (3 s of bursts after the load), so have the next command typed. While bursts show on the SDR: `adb -d shell 'kill -9 $(pidof fpvos_view)'` (only your own test run), then
`adb -d shell "$T/bin/fpvos_view stock"`. A `join` started by hand does not restore after `kill -9`.

- Pass: bursts stop within about 200 ms of the kill, before `stock` is run; then the radio comes back.
- Stop: bursts continue (switch the goggles off), or a failed restore.

## Step 7: pairing

**Needs a `tx_live` 1 build; transmits; replaces the P1's pairing.** The P1 keeps one ground: it forgets its present one, which
must be paired again afterwards. The owner must agree to that in particular.

- Connect: the P1 on, CH 11, fan on, a metre or more away. SDR optional.

```sh
run 90 join --assets=$T/data --channel=15 --bind --live-tx --tx-gain=0x00 --ant=1 --ul-us=3285 --seconds=20
```

Press the P1's pairing button after the run starts. The other way round, wait 8 s after its `pairing: start`.

- Pass: pairing reported, `data/pair` written, 10 of 10 starts. One success is not the gate.
- Stop: `no air unit heard` repeatedly. A higher `--tx-gain=` (up to 0x15) is a new decision each time: the Goggles 3's
  safe figure says nothing about this amplifier. Watch the output power and the heat.

**Passed on 2026-12-25** (20 s, `--tx-gain=0x00`, BETAFPV P1, binding button pressed as the run started): the air unit
took the goggles and live picture showed on the panel. 3,545 replies, `late=0`, `wd=0`; 1,173 pictures received and
decoded, 0 dropped, 0 errors; rate up to MCS 8 or more; latency median 38.6 ms (99 %: 163 ms, start-up included); stock
radio restored. No independent RF recording was made. Goggle temperature not measured.

## Step 8: 10 minute video

**Needs a `tx_live` 1 build; transmits.** Needs step 7. Use the lowest gain that paired.

```sh
run 660 join --assets=$T/data --channel=15 --live-tx --tx-gain=0x00 --ant=1 --ul-us=3285 --seconds=600
```

`--seconds` counts from the lock. A second run may add `--width=auto:20`. The run stops by itself 5 s after losing the
air unit.

- Pass: picture on the panel throughout; in `join: done` / `join: pictures`, at least 99 % complete pictures at MCS 6 or
  above, `errors=0`, no `wd=`; goggles not hot; `stock O4 radio is back`.
- Stop: heat, a growing `late=` or `wd=`, a picture that does not come back.

- 2 minutes of video, 2026-12-25 (`join --live-tx --tx-gain=0x00 --ant=1 --ul-us=3285 --seconds=120`): 7174 pictures
  received and decoded, none dropped, refused or wrong; 6538 shown, 636 skipped. Replies 21295, none missed or late,
  watchdog 0. Latency median 44.9 ms, 99% 62.4, worst 328 (in the first second). DSP no late jobs. The P1 reported
  41 to 55 C, level from about 60 s. Stock restored. The goggles' temperature was not measured.

## Step 9: installed mod, exit and restore

Installs the mod, so ask for that specifically ([n3-debug.md](n3-debug.md)). On the N3 an install is not temporary:
tinkerglass writes flat `/vendor/tg_*` files, which stay over a restart, and has no RAM try (tinkerglass `docs/mods.md`
and `docs/safety.md`, where uninstall is marked not tested on hardware).
None of this has been tried on an N3, including the Select Aircraft row, its tick and the armed-aircraft check. With a
`tx_live` 0 build it only receives; with `tx_live` 1 a session transmits.

A session has no stop row and does not end on BACK: end it in Select Aircraft. With `tx_live` 1, a linked session also
sets the air unit's power and low power as the mod's settings say ("Low power while disarmed" is on by default), and the
air unit keeps them over a restart. Note what it had before.

| Test | Pass |
|---|---|
| Start a session from the row or the channel list | The session starts; DJI's screen is usable; the FPVOS row has the tick |
| The channel list during a session | The status is at the top |
| BACK during a session | DJI's UI takes it; the session goes on |
| Another aircraft in Select Aircraft | The session ends; DJI's firmware is back within a few seconds |
| Mods > Pair fpvOS (`tx_live` 0) | "Pairing is not available"; no session starts or ends, the last channel stays |
| `kill -9` of the session's child | The session recovers by itself |
| `kill -9` of the supervisor and child | The guard restores DJI's firmware |
| Restart of the goggles during a session | Stock after the start |
| With Analog or OpenOFDM holding the radio | Refused, and Home says why |
| With an armed O4 aircraft (propellers off) | Refused; if the log says DJI's UI does not tell, treat the check as not working |

After every one: USB ID `2ca3:1020`, `dji_sdrs_agent` running, and at the end an O4 link with a picture. Stop at the
first failed restore.
