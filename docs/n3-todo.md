# N3: fpvOS menu, HUD, OSD and binding

Progress list. Last updated 2026-12-27. What has run on the goggles is in [n3.md](n3.md).

Status: **Seen** = the owner reported it working on the goggles. **Built** = in the build and checked on the PC only.
**Open** = a known fault. **Pending** = not written.

The repository's N3 build has transmit off (`tx_live` 0). Binding, live video and every air-unit setting need a build
with it on.

The HUD, menu, idle screen and Stats screen follow fpvOS (kestrel-gnd, GPL-3.0); what is ported is listed in
[NOTICE](../NOTICE).

## Open faults

| Item | Note |
|---|---|
| Black screen on starting fpvOS | Four HUD fonts were missing from `mod.json`, so the HUD did not start (`hud: no fonts` in the log). Listed now; **not seen on the goggles since** |
| Up opened DJI's camera settings | Up is now kept from DJI's UI during a session; not tried |
| Goggles 3: HUD, menu and Stats | Built into the Goggles 3 zip too, and `dji_arhome` is stopped for a session; **never run on a Goggles 3** |
| 720p: rows near the bottom shift sideways or tear | A recording shows strips of an older picture from line 640 of the source. The video arrives that way. Setting the air unit up at link-up as kestrel-gnd does it did not remove it. Seen on the goggles: it is there with one stripe (whole pictures) and gone with two. 1080p shows none |
| Stripes: the goggles rebooted when the stripe decoders were opened after the whole-picture decoder had decoded (kernel panic in `vc_decoder`) | A session now has one kind only (`include/fpvos_strips_gate.h`), and camera stream recording means whole pictures. The fault in the driver is not found. **Not tried on the goggles** |
| Playing a recording back hangs the goggles | With DJI's recorder; the file plays on a PC, with frames missing |
| Recording stutters | With DJI's recorder. The camera stream recorder is the other choice, not tried in its last version |
| Recording on arming did not start | Arming is read from the air unit, which shows it only with "Low power while disarmed" on. Not confirmed fixed |

## Menu and receiver

| Item | Status | Note |
|---|---|---|
| Tabs, rows, greyed-out reasons, help text, value editing | Seen | |
| Menu opening animation faster | Built | |
| Choices kept on the goggles (`hud.conf`) | Built | |
| Camera, encoder, power and standby settings sent to the air unit; shown as the air unit reports them | Built | Max bitrate, strips, max exposure and anti-flicker are not reported, so the saved ones are sent |
| Pair from the menu, keeping the goggles' channel | Built | |
| Channel change and Find Air Unit | Built | Find Air Unit looks at four channels, only when chosen |
| Video mode and aspect change | Built | Restarts the session |
| Max MCS and Link Profile | Built | Our own rate rules ([architecture.md](architecture.md)) |

## Screen, sound and buttons

| Item | Status | Note |
|---|---|---|
| HUD on a second display layer | Seen | |
| Refresh Sync: the air unit's camera held to the screen's refresh | Seen | Locks on the goggles with a P1 ([n3.md](n3.md)). LEAD TIGHT: built, not run on the goggles |
| Flight controller OSD, FPVOS glyph style | Seen | |
| HUD styles (canopy, ARENA), Voltage, Clock, crosshair | Built | |
| UI Scaling, HUD Height, HUD Inset, Picture Size | Built | |
| Idle screen, No Signal setting, fade into the first picture | Built | |
| Stats screen, with the live picture in its box | Built | The 2D engine scales the picture into the box. Shrinking it, and moving the video layer while it runs, have never run on goggles |
| Buzzer tones | Built | Never heard. Not checked whether DJI already beeps for keys or recording |
| Alerts: air unit battery, recording, link edge, goggles battery, key press, pairing, startup | Built | The goggles battery warning goes by percent |
| Where You Fly: time zone and the country's channel rules | Built | |
| Debug line and CPU log | Built | |

## DVR

| Item | Status | Note |
|---|---|---|
| Record from the menu and the shortcut bar (DJI's recorder) | Seen | See the open faults |
| Record on Arm | Open | |
| Camera stream recorder: MP4 as received, with telemetry as a track inside | Built | No HUD or OSD in the picture. DJI's own player not checked |
| Space left, folder, "why it failed" in the HUD | Built | |

## Pending

| Item | Note |
|---|---|
| P1 radio frame of 8680 ticks (5.555 ms), 3 to a 60 fps picture | **To do.** Changes the P1's Open8030 radio firmware (reply slot `0xa10` 0x0da3 to 0x0d28), 20 MHz only. Stock and changed images and the diff are built, in `fpvos-n3-build/p1-radio/` outside the repository; neither has run. Left: the goggles follow either frame length; check what the P1 runs and how it loads; a test from RAM; measure. Estimated 1 to 3 ms, 4 to 6 ms with the bursts timed to the camera too. Stop if it gains under 2 ms |
| Lock the panel to the camera | The screen's clock is read and logged only. Writing it needs the owner's OK and a log from the goggles first; a wrong value could blank the screen until a restart |
| Transmit power and timing measured | Only DJI's nominal figures are known ([n3-tx.md](n3-tx.md)) |
| TX Power Mode AUTO | The goggles never ask the air unit to raise or lower its power |
| Channel Hop | Whether our radio firmware can follow is not known |
| VRX radio firmware (stock or Open8030) | DJI's radio firmware cannot receive the P1 |
| System tab: WiFi AP | |
| Serial tab | |
| Goggles battery type, cells, voltage offset | Needs a pack voltage reading on the N3 |
| Antenna weights per tone | Studied in `test/ar8030_burst_fade.c`, **not in the DSP**. With a still channel it gains about 4 dB at 10 % lost bursts; with movement, as written, it fails and is far worse than today's. It also needs 4 times the FFT work |
| Range test, 10 minute run, other channels | On the goggles |
| Radio distance on the HUD, without GPS | **Put off** (2026-12-27). fpvOS reads it from the AR8030 baseband's time-of-flight ranging (kestrel-gnd `radio/ar8030_link_rf.cpp`, one `BB_GET_DISTC_RESULT` call; Open8030 `src/rf_device.c`: 1.5 m a count, less the radios' own delay). The N3 has no AR8030, so our software has to do the chip's part. Open8030 only switches ranging on and reads the result; the exchange is hardware, and seems to use the header's control message (a real receiver puts two 24-bit numbers there; we send "none"). Steps: record the air unit's headers at known distances; find the downlink header's code (unknown, may not succeed); find its timing numbers; send ours back with exact timing; calibrate. Until then the HUD shows only the flight controller's GPS distance home |
