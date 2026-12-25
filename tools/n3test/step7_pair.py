#!/usr/bin/env python3
"""Test plan step 7: pairing. One start per invocation."""
import sys
sys.dont_write_bytecode = True
import n3lib as n3

p = n3.parser("--run-step7",
              "one 20 s pairing start on CH 15. P1 on, CH 11, fan on, 1 m or more away. Press the P1's pairing button "
              "after the run starts. The gate is 10 of 10 starts: run this 10 times, each with the owner's OK.",
              "TRANSMITS; can destroy an amplifier; REPLACES THE P1'S PAIRING (its present ground is forgotten).",
              transmits=True)
p.add_argument("--confirm-replaces-pairing", action="store_true", help="required: the owner agreed to that")
p.add_argument("--tx-gain", default="0x00", help="0x00..0x15; anything above 0x00 is a new decision each time")
p.add_argument("--with-dsp", action="store_true", help="only after step 2 passed")
args = p.parse_args()
n3.gate(args, extra=[("--confirm-replaces-pairing", args.confirm_replaces_pairing)])
if not n3.re.fullmatch(r"0x(0[0-9a-fA-F]|1[0-5])", args.tx_gain):
    raise n3.Refused("--tx-gain must be 0x00..0x15")
_, adb = n3.prepare(args)
log = n3.Log("step7-pair")
argv = ["join", "--assets=%s/data" % n3.T, "--channel=15", "--bind", "--live-tx", "--tx-gain=" + args.tx_gain,
        "--ant=1", "--ul-us=3285", "--seconds=20"]
log("n3test: PRESS THE P1'S PAIRING BUTTON when the first join: lines appear")
lines = n3.run_on_goggles(adb, log, n3.plain_script(90, argv, dsp=args.with_dsp), 210)
text = "\n".join(lines)
why = n3.restore_problem(lines)
saved = n3.exists(adb, "-s %s/data/pair" % n3.T)  # never read: it holds our address
n3.verdict(log, [
    (why is None and "stock O4 radio is back" in text, why or "stock radio is back"),
    ("took us" in text, "the air unit took us"),
    (saved, "data/pair written"),
    ("no air unit heard" not in text, "air unit heard"),
], "output power and heat. This was one start of the 10")
