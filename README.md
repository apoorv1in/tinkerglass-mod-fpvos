# fpvOS (`fpvos`)

> [!IMPORTANT]
> **This repository has been merged into [bkleiner/tinkerglass-mod-fpvos](https://github.com/bkleiner/tinkerglass-mod-fpvos).**
> All future changes and releases will be there. Please use that repository.

A standalone [tinkerglass](https://github.com/tinkerglass-org/tinkerglass) mod for
the **DJI Goggles 3 (`zv902`, firmware `01.00.1600`)** to receive
[fpvOS](https://github.com/gehee/fpvOS) / [Open8030](https://github.com/gehee/Open8030)
digital FPV links directly on the goggles' **Sparrow2 (C5) CEVA-XC DSP**.

> [!WARNING]
> **Early alpha.** The goggles pair and link with one air unit (BETAFPV P1 AIO running
> fpvOS kestrel-air) and show its live video, on the bench and on a few short flights.
> Other air units, long runs and range are untested.
> The mod needs no files besides itself: every table is in the source, and pairing
> writes the one file it keeps. See [docs/status.md](docs/status.md).

**Goggles N3 (`zv300`, firmware `01.00.0900`):** ported, with fpvOS's HUD, menu and Stats screen. Transmit is switched
off in this repository (`tx_live` in `contract.json`), so a build from it only receives: no pairing, link or live video.
Test builds with transmit on have paired with a BETAFPV P1 and shown its live video. Output power has not been measured,
and there are open faults: see [docs/n3.md](docs/n3.md).

## Flight video

[![DJI Goggles N3 with the fpvOS mod and a P1 air unit](https://i.ytimg.com/vi/cQoZdxgAP0s/hqdefault.jpg)](https://youtu.be/cQoZdxgAP0s)

[DJI Goggles N3 with the Tinkerglass fpvOS mod, P1 air unit (work in progress)](https://youtu.be/cQoZdxgAP0s), by
DoTheDIY.

## Architecture at a glance

```text
fpvOS / AR8030 air unit (5 GHz OFDM, 5 to 40 MHz)
   ))) Sparrow2 RF front-end (4x RX, TX for the replies)
     ──► L1C (M7): runs the RF, timed TX, fills the IQ ring
     ──► our CEVA-XC DSP image: finds the air unit, combines antennas, FFT, equalizer, LDPC,
         and makes the symbols of our replies
     ──► AP (M7): follows the bursts, runs the replies, chooses rate and width
           ──USB bulk──► fpvos_view (Goggles 3 Linux)
                           ├── packets from the corrected bits, Open8030 MAC
                           ├── session supervisor, pairing
                           └── VC8000D HEVC → video plane, OSD in DJI's UI
```

## Developing locally

Requires an upstream [tinkerglass](https://github.com/tinkerglass-org/tinkerglass)
checkout (`main`, Node ≥ 24, `pnpm`, Android NDK r25+).

```sh
# 1. Host unit tests (Linux or WSL), the list of .github/workflows/ci.yml
python3 tools/test.py --all

# 2. Pack a standalone schema-3 release archive from a tinkerglass checkout
cd /path/to/tinkerglass
./tg dev pack --dir=/path/to/tinkerglass-mod-fpvos

# 3. Or develop via mods-external/
ln -s /path/to/tinkerglass-mod-fpvos mods-external/fpvos
./tg dev build
./tg dev push fpvos            # RAM-only install; power-cycle undoes it
./tg logs -f --mod fpvos
```

## Safety

- **Zero writes to `/system` or `/vendor`.** Our AP, L1C and DSP firmware is loaded
  into volatile radio RAM only; exiting fpvOS or power-cycling
  restores DJI's stock O4 radio firmware.
- **No proprietary blobs.** No DJI firmware dumps, keys, decompiled code, or
  Artosyn vendor binaries are committed to this repository.

## Documentation

- [Architecture and air interface](docs/architecture.md)
- [Status, how to run it, open items](docs/status.md)
- [Goggles N3: what works, differences, limits](docs/n3.md)
- [Goggles N3: HUD and menu progress, open faults, what is left](docs/n3-todo.md)
- [Goggles N3: test plan](docs/n3-test-plan.md)
- [Goggles N3: transmit, known and unknown](docs/n3-tx.md)
- [Goggles N3: enabling ADB and debugging over USB](docs/n3-debug.md)
- [Sparrow2 DSP & M7 staging notes](dsp/README.md)
- [Agent & contributor rules](AGENTS.md)

## Credits

This port is based on [tinkerglass-mod-fpvos](https://github.com/bkleiner/tinkerglass-mod-fpvos). It builds on these
projects:

| Project | What comes from it | License |
|---|---|---|
| [fpvOS](https://github.com/gehee/fpvOS) and kestrel-gnd | Ground and air architecture; the HUD, ARENA style and link warning; the menu; the Stats screen; the idle screen; buzzer events; time zones and channel rules; the air unit's configuration at link-up; the recorder's telemetry track; the FPVOS OSD glyphs; the icon's wordmark | GPL-3.0 |
| [Open8030](https://github.com/gehee/Open8030) | Wireless protocol documentation and codecs | MIT |
| [fpvDROID](https://github.com/apoorv1in/fpvDROID) | AR8030 PHY, LDPC decoder, H.265 record framing, OSD and command codecs | GPL-2.0-or-later |
| [tinkerglass](https://github.com/tinkerglass-org/tinkerglass) | SDK, mod template, the `pcdisplay` mod's decoder and screen handling | AGPL-3.0-or-later |
| [tinkerglass-mod-analog](https://github.com/tinkerglass-org/tinkerglass-mod-analog) | Radio loader, Select Aircraft row, recording, DJI UI handling, session, panel timing | AGPL-3.0-or-later |
| [OpenOFDM](https://github.com/fpvdangy/dji-goggles-3-dangy-ofdm) ([tinkerglass-mod-open-ofdm](https://github.com/earlynerd/tinkerglass-mod-open-ofdm)) | Goggles N3 radio front end, Select Aircraft row, recording, clip polling, OSD font tool, CPU log, reading the screen's clock | AGPL-3.0-or-later; `rfic.c` N3 notes MIT |
| [CEVA-XC toolchain](dsp/ceva/sdk/README.md), from OpenOFDM | DSP assembler, simulator and kernels | MIT |
| [Dji-N3-G3-ceva-x-dsp-sdk-asm-dsm](https://github.com/E420Z/Dji-N3-G3-ceva-x-dsp-sdk-asm-dsm) | CEVA-X instruction, VPU and DMA reference and tooling | AGPL-3.0 |
| [OpenDJI](https://github.com/LAP87/OpenDJI) | Radio loading method | MIT |
| [Betaflight Configurator](https://github.com/betaflight/betaflight-configurator) | OSD font | GPL-3.0-only |
| [Chakra Petch](https://github.com/m4rc1e/Chakra-Petch) | HUD font | SIL OFL 1.1 ([text](service/hud_font/OFL.txt)) |

See also [NOTICE](NOTICE) and [THIRD-PARTY-NOTICES](THIRD-PARTY-NOTICES).

## License

AGPL-3.0-or-later; see [LICENSE](LICENSE) and [NOTICE](NOTICE).
Not affiliated with, authorized, or endorsed by DJI, Artosyn, Caddx, BETAFPV, or Skyzone.
