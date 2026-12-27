#!/usr/bin/env python3
"""Test plan step 4: scheduler dry run, nothing transmitted. Needs a tx_live 1 build."""
import sys
sys.dont_write_bytecode = True
import n3lib as n3

p = n3.parser("--run-step4", "10 s join with the scheduler on and NO --live-tx. All ports loaded or with antennas; "
              "P1 on (or --free-run); SDR watching 5839 MHz.",
              "first time transmit code runs on the board (it starts the lane's DAC block and TXDFE once). The amplifier "
              "pins cannot move in a dry program. Needs a tx_live 1 build.")
p.add_argument("--free-run", action="store_true", help="without an air unit")
p.add_argument("--with-dsp", action="store_true", help="only after step 2 passed")
args = p.parse_args()
n3.gate(args)
_, adb = n3.prepare(args, needs_tx_build=True)
log = n3.Log("step4-dryrun")
argv = ["join", "--assets=%s/data" % n3.T, "--channel=15", "--ant=1", "--ul-us=3285", "--seconds=10"]
if args.free_run:
    argv.append("--free-run")
lines = n3.run_on_goggles(adb, log, n3.plain_script(60, argv, dsp=args.with_dsp), 180)
text = "\n".join(lines)
t = n3.last(lines, r"fire=(\d+) miss=(\d+) late=(\d+) wd=(\d+)")
why = n3.restore_problem(lines)
n3.verdict(log, [
    (why is None and "stock O4 radio is back" in text, why or "stock radio is back"),
    ("DRYRUN (RF OFF)" in text and "LIVE-TX" not in text, "DRYRUN (RF OFF)"),
    ("join: scheduler configured" in text, "scheduler configured"),
    (bool(t) and int(t[0]) > 0, "fire rising: %s" % (t[0] if t else "none")),
    (bool(t) and t[3] == "0", "miss/late/wd: %s" % ("/".join(t[1:]) if t else "none")),
], "nothing on the SDR, miss and late near 0, reception as in step 1")
