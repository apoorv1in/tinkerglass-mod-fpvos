# N3: fpvOS menu, HUD, OSD and binding

Progress list. Last updated 2026-12-25.

Status: **Done** = written and checked as far as the note says. **Built** = compiles, not yet tried. **In progress**, **Pending**, **Needs OK** = a step on the
goggles that waits for your go-ahead.

**Blocker:** the normal N3 build has transmit off (`tx_live` 0 in `contract.json`). With it off, binding, live video and
every air-unit setting do nothing. They worked on the goggles only with a transmit test build.

## Menu logic

| Item | Status | Note |
|---|---|---|
| Tabs, rows, navigation, greyed-out reasons | Done | PC test passes |
| P1 power levels and camera capabilities from the air unit | Done | Menu and OSD tests pass |
| Keep choices on the goggles (`hud.conf`) | Built | Compiles for N3 and G3, not run on the goggles |

## Menu connected to the receiver

| Item | Status | Note |
|---|---|---|
| Send camera, encoder, power and standby settings | Built | Compiles, not tried on the goggles |
| Bind from the menu, "Pairing" state | Built | Restarts the session in pairing mode. Not tried |
| Channel change from the menu | Built | Not tried |
| Video mode and aspect change | Built | Restarts the session so the decoder matches. Not tried |
| HUD choices override tinkerglass width, power, standby | Built | N3 only in practice: the G3 has no HUD |

## Screen and buttons

| Item | Status | Note |
|---|---|---|
| HUD drawing and fonts | Built | In the N3 build; fonts are in `assets/`. PC preview pictures only, never on the goggles |
| Menu drawing in the HUD | Built | In the N3 build, never on the goggles |
| Second display layer for HUD and menu | Built | N3 only. Picture format taken from G3 code (tinkerglass `mods/pcdisplay`), not verified on the N3 |
| Joystick, OK and BACK, kept from DJI's UI while the menu is open | Built | During a session OK opens this menu, not DJI's. BACK is taken only while the menu is open. Menu closes after 10 s |
| Live values: link, bitrate, latency, channel, temperature, power | Built | `--` while there is no link |
| Flight controller OSD on and off from the menu | Built | Stays on DJI's UI layer, which has the OSD symbols; not drawn by the HUD. Never seen on the goggles |
| New files in `mod.json` | Done | Both packages build and hold the fonts |

## Checks and docs

| Item | Status | Note |
|---|---|---|
| PC tests, menu test included | Done | 28 jobs pass in about 43 s (`tools/test.py`), and the 8 tool tests |
| Builds for N3 and G3 | Done | Both packages build |
| Update `n3.md`, `status.md`, `n3-ui-plan.md` | Pending | |

## Menu tabs and main menu

| Item | Status | Note |
|---|---|---|
| Every fpvOS tab and row, greyed where not available | Built | Goggles: HUD, Display, DVR, Alerts, System. Air unit: Video, Radio, Serial, Info |
| fpvOS tile with the icon on the goggles' main menu | Built | Added by the preload; the manifest's entries only show inside tinkerglass. Not seen on the goggles yet |

## DVR (recording)

The goggles record what the display shows with their own recorder. The mod already starts it from the Record button in
the shortcut bar, on the N3 too, and stops it with the session. That has never been tried on the N3's screen.

| Item | Status | Note |
|---|---|---|
| Record from the shortcut bar during a session | Built | Try on the goggles: REC sign, a file on the card, closed at session end |
| Does the recording hold the video, the HUD and the OSD | Needs OK | Not known until a file is looked at |
| DVR tab in the menu with a Record row | Pending | The menu runs in the receiver, the recorder in DJI's UI program: needs a message between them |
| Record on Arm | Built | DVR tab. Starts on arming, stops 3 s after disarming; a recording made with Record is left alone. Arming is read from the air unit, which shows it only with "Low power while disarmed" on. Not tried on the goggles |
| REC sign and recording time in the HUD | Built | Not seen on the goggles |
| Center crosshair, HUD tab (off by default) | Built | PC picture only |
| VTX menu shows the air unit's own camera settings | Built | They are no longer re-sent from the goggles. Max bitrate, strips, max exposure and anti-flicker are not reported, so the saved ones are re-sent. Video mode and power as before. Not tried with the P1 |
| Space left and folder | Pending | |
| Warnings: card full or missing, recording failed | Pending | |
| What to do when the signal is lost | Pending | |
| Playback | Pending | DJI's own album may already play the files |

## On the goggles

| Item | Status | Note |
|---|---|---|
| HUD still picture: colours and orientation | Needs OK | The receive-only build is enough: start a session with no air unit. `FPVOS_HUD=0` turns the HUD off |
| Button directions, left and right especially | Needs OK | |
| Bind, then video with HUD and OSD | Needs OK | Needs a transmit build |
| Each menu setting against the P1 | Needs OK | Needs a transmit build |
| Decide whether the N3 build ships with transmit on | Your decision | |
| 10-minute video run | Needs OK | 2 minutes passed earlier |
| Other channels | Needs OK | |

## Done on the goggles earlier

Replay, receive, radio restore after a kill, pairing, four-antenna receive, and 2 minutes of live video.

## Further fpvOS items (added 2026-12-25)

They come after the menu and HUD above work on the goggles. A row stays hidden until it does something.

| Item | Status | Note |
|---|---|---|
| Max MCS | Pending | A cap on our own automatic rate choice |
| Link Profile (low latency, balanced, quality) | Pending | fpvOS does this in its radio firmware; here it has to be our own rate policy |
| Channel Hop | Pending | The air unit hops and our receiver has to follow. Whether that works with our radio firmware is not known |
| VRX radio firmware (stock or Open8030) | Pending | DJI's radio firmware cannot receive the P1, so there may be nothing to switch to but "back to O4" |
| Alerts tab: battery, link and recording warnings on the HUD | Pending | |
| System tab: clock, country, time zone, version, build, debug | Pending | Country decides the allowed channels |
| Serial tab: flight controller data received, frames, rate | Pending | |

## Upstream merged 2026-12-25

| Item | State |
|---|---|
| All four antennas in the menu's session (`--quad`), at 5 MHz with transmit off | Built, untested on the N3 |
| Four antennas on 10/20/40 MHz (needs transmit) | Not tried on the N3; upstream has not flown it |
| Radio commands not run twice, only the one USB device taken | Built, untested on the N3 |
| Goggles show the air unit's channel numbers (8 to 11) | Built |
| Find Air Unit in the HUD's Radio tab: the list's four channels, about 1 s each; only when chosen, else the last channel stays | Built, untested on the N3 |
| Bind keeps the goggles' channel: pairs on CH 11, then moves the air unit there after 5 s of link | Built, untested on the N3 |
| Bind and other menu actions carried out while waiting for the air unit (before: not until it was found) | Built, untested on the N3 |

## Added 2026-12-25

| Item | Status | Note |
|---|---|---|
| Radio distance on the HUD, without GPS | Pending, research | fpvOS gets it from the AR8030 baseband's time-of-flight ranging (kestrel-gnd `radio/ar8030_link_rf.cpp`; Open8030 `src/rf_device.c`): 1.5 m a count, less the radios' own delay. Our radio firmware does not measure it. Needs, in order: decode the air unit's downlink header (we only compare some of its bits to find the rate); find out the exchange, which the AR8030 does in hardware; send the two ranging numbers in our replies (we send "none"); calibrate at known distances |
| Log the raw ranging numbers | Pending | Possible only once the header is decoded |
| Bottom of the 720p picture shifts sideways | Built | A recording shows strips of an older picture from line 640 of the source. The stretcher now waits until those lines stop changing. Cause not proven: check the log line `pictures were not finished when the decoder gave them out`. Not tried on the goggles |
