#!/usr/bin/env python3
"""Test plan step 1: receive, each antenna."""
import sys
sys.dont_write_bytecode = True
import n3lib as n3
import receive

p = n3.parser("--run-step1", "receive on CH 15 for 10 s: antennas 0 and 1 alone, then both added, without the "
              "DSP image. P1 on, on its CH 11, unlinked, 1 m or more away. Stops at the first failure.",
              "takes the radio (our firmware in its RAM, then DJI's back). Nothing transmitted. Antennas or 50 ohm "
              "loads on all ports; no O4 aircraft powered; Analog and OpenOFDM closed; fan on the P1.")
p.add_argument("--ant", choices=["0", "1", "both"], help="one run only")
args = p.parse_args()
n3.gate(args)
_, adb = n3.prepare(args)
for a in [args.ant] if args.ant else ["0", "1", "both"]:
    log = n3.Log("step1-ant" + a)
    receive.run(adb, log, None if a == "both" else int(a), a == "both", dsp=False)
