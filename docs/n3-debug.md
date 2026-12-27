# Goggles N3: enabling ADB and debugging over USB

For developers and agents working on the mod with a DJI Goggles N3 (`zv300`, `ro.product.device` =
`e3t_zv300`, firmware 01.00.0900). Observed on 2026-12-24 from a Windows 11 PC. Do not put serial
numbers, DJI files or dumps of the goggles into the repository.

## Safety rules

- Never write `/system` or `/vendor` by hand. Never use fastboot, `dd` or `flash` on the goggles'
  storage.
- Radio firmware goes into the radio chip's RAM only, and DJI's radio is restored afterwards.
- Do not run `./tg adb --scan`: it sends unknown commands to the goggles.
- Ask the owner before any step that touches the radio, installs something or restarts the goggles.

## Tools on the PC

| What | Needed |
|---|---|
| adb | 1.0.41 or newer (Android SDK `platform-tools`). An old 1.0.32 early in `PATH` lists **no device**, without an error |
| tinkerglass | a checkout that knows firmware 01.00.0900 (PR #285, branch `pr285`, `70677f4` here) |
| Driver for `tg adb` | WinUSB on *BULK Interface (Interface 4)*, set with Zadig: tinkerglass `docs/dev.md` |

In Git Bash, for every adb session:

```sh
export PATH="/d/Android/android-sdk/platform-tools:$PATH"   # adjust to your SDK
export MSYS_NO_PATHCONV=1                                   # keeps /data/... as written
adb version
```

`unset MSYS_NO_PATHCONV` before running `./tg` or the NDK compiler from the same shell.

## Enable ADB

1. Switch the goggles on, plug in USB and wait until they have booted.
2. Check whether it is already on: `adb devices -l`. A line with `product:e3t_zv300` means yes; stop here.
3. If not, free the USB interface (`adb kill-server`, close web pages that use the goggles).
4. In the tinkerglass checkout:

   ```sh
   ./tg adb
   ```

   It sends the firmware's known enable command and waits for ADB. If it says the firmware is not
   supported, first update the checkout. `--yes` goes on with an untested firmware: the owner decides that.
5. The goggles reconnect after about 5 s. Check `adb devices -l` again.

The web app (`./tg web`) can enable it too.

**After a restart** run step 2 first. If ADB is off, repeat from step 3. tinkerglass's USB mode keeps ADB
up without the enable command (`./tg status` shows the setup; `./tg dev usb on|off`, on by default for
boot start). Do not change that setting without the owner's consent.

| Problem | What to do |
|---|---|
| `adb devices` is empty, Device Manager shows `VID_2CA3` | old adb; `adb kill-server`, run the new one by full path |
| `./tg adb`: `LIBUSB_ERROR_ACCESS` | `adb kill-server`, close web pages that use the goggles, replug |
| `./tg adb` sees no DJI device | driver: `./tg doctor`, then tinkerglass `docs/dev.md` |
| `more than one device/emulator` (a phone on wireless ADB) | `adb -d ...` |
| `adb push` cannot find `/d/...` | with `MSYS_NO_PATHCONV=1` give `D:/...` or a relative path |
| Web app cannot connect | `adb kill-server`: only one program can hold the interface |

## What the USB shell can do

It is root (`u:r:su:s0`). SELinux permissions depend on how the goggles booted (tinkerglass
`docs/safety.md`, I8), so a refusal is not always a missing file.

- `ps` and `pidof` showed almost none of DJI's processes. That is no proof they are not running.
- `getprop init.svc.dji_glasses` reads `stopped` while the desktop is shown: tinkerglass starts
  `dji_glasses` itself.
- `getenforce` and `strace` were refused.

## Look at the goggles (read-only)

```sh
adb -d shell 'getprop init.svc.dji_sdrs_agent'        # running = DJI's radio service is up
adb -d shell 'for d in /sys/bus/usb/devices/*; do [ -f $d/idVendor ] && echo "$(cat $d/idVendor):$(cat $d/idProduct)"; done'
adb -d shell uptime
cd <tinkerglass> && ./tg status && ./tg doctor
./tg logs --mod=fpvos --since=session                 # once the mod is installed
<this repo>/tools/pull_logs.sh                        # the radio session's logs, into ../logs with IDs removed
```

The radio session writes `/data/tinkerglass/run/fpvos/fpvos.log`: a line a second on the link (bursts, misses,
pictures shown and dropped, decode errors, bitrate, latency), one every 10 s on load and goggles temperature, and the
size of the incoming picture. A file holds 1 MB at most; `.log.1` is its older part, `.log.prev` and `.log.prev.1`
are the session before. Four files, 4 MB at most.

| USB ID inside the goggles | The radio is |
|---|---|
| `2ca3:1020` | DJI's stock firmware |
| `2ca3:0040` | in its boot ROM, after a reset |
| `18d1:d00d` | in the boot loader (fastboot), being loaded |
| `1209:5332` | running our AP firmware |

## Build for the N3

```sh
cd <tinkerglass>
ANDROID_NDK_HOME=<ndk 28.2> ./tg dev pack --dir=<this repo> --platform=zv300
./tg dev check --dir=<this repo>
```

**The generated headers are put back to Goggles 3 values after packing** (`gen/tg_fpvos_contract.h` and
tinkerglass `device/sdk/tg_contract.h`). A file compiled by hand after a pack is a Goggles 3 build, with
Goggles 3 transmit code and pins. Never run such a binary on the N3. Before a manual compile, generate
the headers with `TG_PLATFORM=zv300` into a copy, and check:

```
#define TG_PLATFORM "zv300"
#define TG_S2DSP_BOARD_N3 1
#define TG_S2DSP_LK_QUIET_MS 3
```

A `_Static_assert(TG_S2DSP_BOARD_N3 == 1, "...")` in a test program catches the mistake.

## Run a program without installing

```sh
T=/data/local/tmp/mytest
adb -d shell "mkdir -m 700 $T"
adb -d push ./mytest $T/
adb -d shell "chmod 700 $T/mytest; cd $T && timeout -k 15 90 ./mytest > log.txt 2>&1; cat log.txt"
adb -d shell "rm -rf $T; ls -A /data/local/tmp"      # always; check nothing of yours is left
```

For anything that takes the radio:

- Run a script on the goggles with `nohup`, so that losing USB does not skip the restore.
- Give each step a `timeout`, and restore DJI's radio (`fpvos_view stock`, or
  `s2_radio_stock(1)`) after failures too.
- Before the next run check `2ca3:1020` is back and `dji_sdrs_agent` is running.
- Keep a linked air unit off and do not open other radio mods (Analog, OpenOFDM).

If the goggles stop responding: hold the power button to switch off and start them again. The radio
firmware is in RAM, so a restart loads DJI's. Report it before trying anything else.

## Radio load on the N3

On 2026-12-24, 10 of 10 volatile loads of our L1C and AP firmware worked (no channel tuned, no transmit): 2.3 s to
load, 2.5 to 2.8 s to bring DJI's radio back. The DSP image was not part of it.

## Channel numbers

The air unit (and fpvDROID) number 12 channels in order of frequency: CH 1 to 12 = 5475, 5510, 5545, 5580, 5620,
5660, 5695, 5740, 5770, 5805, 5839, 5878 MHz. The goggles show the same numbers; `--channel=` and the settings
file hold the firmware's table index. The P1's **CH 11 is index 15** (5839 MHz).

## Receive on the N3

On 2026-12-24, one 10 s run on 5839 MHz with a P1 (unlinked, paired to another ground), nothing transmitted:
rhythm locked, 1,673 of 1,673 bursts, about 370 beacons a second. Antennas 0 and 1, decoded on the goggles' CPU (the
DSP image was left out of the assets). `join` log lines hold the goggles' own link address, which comes from the chip
serial: redact `ground <8 hex>` before keeping a log.

```sh
fpvos_view join --assets=DIR --channel=15 --no-seek --seconds=10     # no --live-tx, no --bind
```

## Not yet checked on the N3

Antennas 2 and 3 alone, the DSP image, transmitting, pairing, and the picture from an fpvOS air unit.

Checked: an O4 air unit still linked and showed a picture on 2026-12-24, after our firmware had run on these goggles
(seen on the goggles by their owner).

See [status.md](status.md) for the Goggles 3, where the mod was developed.
