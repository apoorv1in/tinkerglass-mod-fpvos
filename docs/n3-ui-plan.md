# N3 flight UI: HUD, menus, navigation, theme

The plan the HUD and menu were started from, kept for reference. They have been
built since and then aligned with kestrel-gnd, so they differ from it: for what
is there now see [n3-todo.md](n3-todo.md). The screenshots are mockups drawn on
a PC over a made-up sky and ground, with invented readings. Open [n3-ui/screens.html](n3-ui/screens.html) to see them together.

The look follows fpvOS's ground station (`gehee/kestrel-gnd`, GPL-3.0). The
Chakra Petch font in `service/hud_font/` is under the OFL.

## 1. Screen layout

The picture is 1920x1080. The middle stays clear; readings sit in two panels in
the bottom corners, and the Betaflight OSD grid (53x20) covers the screen.

![Flight HUD](n3-ui/02-hud.png)

Each panel is drawn flat in a 1200x620 design grid and then projected:

| Step | Value |
|---|---|
| Slant in the panel's plane | 3.4 degrees, rising towards the centre |
| Turn about a vertical axis | 0.26 rad (15 degrees), outer end towards the eye |
| Vertical field of view | 0.785 rad, eye distance 3.2 |
| Overscan margin | 0.02 |
| Wedge outline, design units from the screen edge | -60, 156, 252, 300 |
| Wedge opacity at those points | 0.66, 0.34, 0.11, 0 |

The menus that unfold are flat, as in fpvOS: a third of the width, from 6 % down.

**Dynamic HUD** (HUD tab, OFF by default; SMALL, MEDIUM, EXTREME): the side panels move with the aircraft, at most
25, 49 or 147 pixels, on a spring. Not tried on the goggles yet.

The motion is ported from kestrel-gnd (`include/fpvos_motion.h`): the panels lag behind the aircraft's pitch and yaw and
spring back, level. The rates come from the air unit's camera IMU where it has one (air feature 0x04), else from the
flight controller's gyro (`MSP_RAW_IMU`), which needs a flight controller wired to the air unit. With neither, the
panels stay where they are. The camera's tilt on the airframe is not known and taken as 0.

### How the screen layer is drawn

The panels are a layer under everything else (`include/fpvos_layers.h`). A
change of the figures draws both layers again, at most ten times a second and,
where drawing is slow, no more than 40 % of a core allows (never less often
than five times a second). Moving the panels only puts the drawn layers
together again, up to 60 times a second, on its own thread. Only the spans of
the screen that changed are cleared and copied. The panels' grounds, most of a redraw, are kept until their
colour or place changes. The log line
`join: hud: drawn ...` gives the counts and times every 10 s.

Behind the idle screen, DJI's UI and a Picture Size under 100 % the layer is
drawn in one and the panels stay still, as under an open menu.

### What the panels show

| Panel | Line | Source |
|---|---|---|
| Left | state word: LINKED, SEARCHING, PAIRING | session |
| Left | link %, with a 20-segment bar | link quality |
| Left | channel, MHz, width | session |
| Right | Mbps, with a bar (full at 24) | received bytes |
| Right | delay ms, pictures per second | decoder |
| Right | air unit temperature, TX power setting | air unit reports |

Not shown: flight battery voltage, current and armed state. The air unit does
not send them to us as numbers. They appear only where the Betaflight OSD puts
them.

### Warnings

| Condition | What happens |
|---|---|
| link under 60 % | link figure and bar turn amber |
| link under 30 % | they turn red, red screen edge, LINK WEAK |
| air unit 70 C / 85 C | its line turns amber / red |

![Weak link](n3-ui/03-hud-warning.png)

fpvOS also warns when no picture has arrived for 400 ms. That is to be added.

### Before the first picture

![Searching](n3-ui/01-searching.png)

## 2. Menus

OK during flight names the two panels. Each unfolds into its own settings.

![The two panels](n3-ui/04-menu.png)

| Side | Tab | Row | Does | Exists in our code |
|---|---|---|---|---|
| Goggle | HUD | HUD | panels on or off | new, local |
| | | Betaflight OSD | grid on or off | new, local |
| | | HUD inset | panels in from the edges | new, local |
| | | Debug info | counters | new, local |
| | DISPLAY | Theme | one of five | new, local |
| | | HUD size | panel scale | new, local |
| | SYSTEM | Goggles, Delay, Pictures | read only | yes |
| | | Stop fpvOS | asks again, then back to O4 | yes (session stop) |
| Air unit | VIDEO | Video mode | resolution and frame rate | command yes, menu no |
| | | Max width | 5, 10, 20, 40 MHz | command yes, menu no |
| | RADIO | Channel | restarts the search | start option only |
| | | Air TX power | 25, 100, 200 mW or keep | command yes |
| | | Low power disarmed | on, off, keep | command yes |
| | | Pair air unit | starts pairing | yes |
| | INFO | Temperature, power, low power, link | read only | yes |

The goggles' own transmit power is not in any menu. It stays locked.

![HUD settings](n3-ui/05-goggle-hud.png)
![Display settings](n3-ui/06-goggle-theme.png)
![System](n3-ui/10-goggle-system.png)
![Video, with a change waiting](n3-ui/07-air-video.png)
![Radio](n3-ui/08-air-radio.png)
![Air unit information](n3-ui/09-air-info.png)
![Pairing](n3-ui/11-pair.png)

Not carried over from fpvOS: DVR and gallery, WiFi, focus and image settings,
serial, firmware choice, "where you fly". Our receiver has nothing behind them.

Video modes reported for the P1: 1080p60/50, 720p100/90/60/50. Only the modes
we test go into the menu.

## 3. Navigation

The N3 has no BIND or record button. LEFT and RIGHT are not verified on it and
may be mirrored, so every action must be reachable with UP, DOWN, OK and BACK.

| Where | UP / DOWN | LEFT / RIGHT | OK | BACK | Hold BACK 1.5 s |
|---|---|---|---|---|---|
| Flying | - | - | open the panel choice | - | leave fpvOS |
| Panel choice | pick a side | pick a side | unfold it | close | leave fpvOS |
| Tab line | to the rows | change tab | next tab | close | leave fpvOS |
| Row | move | change tab | start changing | close | leave fpvOS |
| Changing | change value | - | apply | cancel | leave fpvOS |
| Pairing | - | - | - | cancel | leave fpvOS |

- HUD and DISPLAY values apply while you change them. Air unit values wait for
  OK and are marked `*` until then.
- A menu closes after 10 seconds without a key.
- Settings are kept in one file under `/data`, its path in `contract.json`.

## 4. Theme

Five palettes from fpvOS. KESTREL is the default.

| Name | Text | Data | Accent | Ground | Quiet | Warn | Critical |
|---|---|---|---|---|---|---|---|
| KESTREL | `ffffff` | `00e6ff` | `b3ff00` | `062033` | `8c9eb3` | `ffb826` | `ff4d40` |
| EMBER | `fff5e6` | `ffb021` | `ff6b1a` | `1a0e06` | `b3a18f` | `ffe838` | `ff2424` |
| ICE | `ffffff` | `8fd4ff` | `00e6ff` | `06182b` | `94a8bd` | `ffb826` | `ff4d40` |
| MONO | `ffffff` | `cfd9de` | `ffffff` | `101314` | `808a8f` | `ffb826` | `ff3b30` |
| VIOLET | `ffffff` | `7dc4ff` | `d46bff` | `17082b` | `9e94b8` | `ffc42e` | `ff3838` |

![KESTREL](n3-ui/theme-KESTREL.png)
![EMBER](n3-ui/theme-EMBER.png)
![ICE](n3-ui/theme-ICE.png)
![MONO](n3-ui/theme-MONO.png)
![VIOLET](n3-ui/theme-VIOLET.png)

## 5. How it is built

- All of it runs in `fpvos_view`, on a second display layer above the video. The
  video is not touched, and nothing is added to the `dji_glasses` preload.
- The layer is redrawn only when a shown value changes, at most 5 times a
  second.
- Nothing is installed and nothing is written to `/system` or `/vendor`.
- `service/fpvos_hud.c` draws the HUD today on a PC. It projects about a million
  pixels per redraw, so it should get a table of source positions computed once.

## 6. Steps

Each step that runs on the goggles needs your OK first.

| Step | Work | Passes when |
|---|---|---|
| 1 | Show a still test picture on a second display layer, no radio | it appears over the screen and goes away cleanly; O4 still works |
| 2 | HUD on that layer while linked | readings correct; delay and frame rate unchanged; CPU for drawing under 5 % of one core |
| 3 | Read the keys | all four keys seen; LEFT/RIGHT recorded; DJI's menu does not react underneath |
| 4 | Goggle menu and the settings file | settings survive a restart |
| 5 | Air unit menu | each change confirmed by the air unit; link recovers |
| 6 | Channel change and pairing from the menu | pairs without a PC |

The steps depend on step 1. If the display has no second layer for us, the
other route is DJI's OSD overlay, which needs the mod installed and writes to
`/vendor`.

## 7. Open questions

- Is a second display layer available on the N3 to our program?
- Can the keys be taken from DJI's menu without installing the mod?
- Do LEFT and RIGHT exist on the N3, and which way do they read?
- Betaflight's symbol glyphs need its own font; the mockup draws plain text.
- Channels other than 15 are untested.
- Recording is not part of this plan.
