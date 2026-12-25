#!/usr/bin/env python3
"""Test plan step 5: first weak burst. THREE separate parts, each with its own owner's OK."""
import sys
sys.dont_write_bytecode = True
import n3lib as n3

p = n3.parser("--run-step5",
              "--part=dump: print the program, no --live-tx. --part=burst: ONE shortest burst at gain 0. "
              "--part=hundred: 100 full-length bursts at gain 0 (six runs of 16, one of 4). All ports loaded or with "
              "antennas; SDR on 5839 MHz at antenna 0 (attenuator if cabled); P1 off; local 5.8 GHz rules.",
              "CAN DESTROY AN AMPLIFIER. The lane is a guess, no gain is known safe, output power unmeasured. On a signal "
              "that stays on, heat, STALL, a much too strong or NO signal: switch off; do not raise the gain.",
              transmits=True)
p.add_argument("--part", choices=["dump", "burst", "hundred"])
args = p.parse_args()
# dump does not transmit: it needs no --confirm-transmit (the tx_live gate below still applies)
if args.part == "dump":
    args.confirm_transmit = True
n3.gate(args, extra=[("--part=dump|burst|hundred", args.part)])
_, adb = n3.prepare(args, needs_tx_build=True)
log = n3.Log("step5-" + args.part)

base = ["tx-cal", "--assets=%s/data" % n3.T, "--channel=15", "--ant-rx=2", "--no-lock", "--tx-gain=0x00"]
runs = {"dump": [["--shots=1", "--burst=1024", "--dump-prog"]],
        "burst": [["--shots=1", "--burst=1024", "--live-tx"]],
        "hundred": [["--shots=%d" % n, "--gap-ms=1000", "--live-tx"] for n in [16] * 6 + [4]]}[args.part]
for i, extra in enumerate(runs):
    n3.require_stock(adb)
    lines = n3.run_on_goggles(adb, log, n3.plain_script(60, base + extra), 180)
    text = "\n".join(lines)
    why = n3.restore_problem(lines)
    checks = [(why is None and "stock O4 radio restored" in text, why or "stock radio restored"),
              ("STALL" not in text and "splice failed" not in text, "no STALL, no failed splice"),
              ("n3test: exit 0" in lines, "tx-cal exit 0")]
    log("n3test: run %d of %d" % (i + 1, len(runs)))
    n3.verdict(log, checks, {"dump": "read the program before any burst",
                             "burst": "one short signal on the SDR, amplifier not warm; then step 1 again for all "
                                      "antennas and an O4 link if at hand",
                             "hundred": "every burst ended on time on the SDR, amplifier not warm"}[args.part])
