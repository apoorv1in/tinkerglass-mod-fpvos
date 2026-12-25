#!/usr/bin/env python3
"""Test plan step 8: 10 minutes of video."""
import sys
sys.dont_write_bytecode = True
import n3lib as n3

p = n3.parser("--run-step8", "600 s of linked video on CH 15. Needs step 7. Use the lowest gain that paired.",
              "TRANSMITS for 10 minutes; can destroy an amplifier. Watch heat; fan on the P1.", transmits=True)
p.add_argument("--tx-gain", default="0x00", help="0x00..0x15, the lowest that paired")
p.add_argument("--width-auto20", action="store_true", help="adds --width=auto:20 (the optional second run)")
p.add_argument("--with-dsp", action="store_true", help="only after step 2 passed")
args = p.parse_args()
n3.gate(args)
if not n3.re.fullmatch(r"0x(0[0-9a-fA-F]|1[0-5])", args.tx_gain):
    raise n3.Refused("--tx-gain must be 0x00..0x15")
_, adb = n3.prepare(args)
if not n3.exists(adb, "-s %s/data/pair" % n3.T):
    raise n3.Refused("not paired: step 7 first")
log = n3.Log("step8-video")
argv = ["join", "--assets=%s/data" % n3.T, "--channel=15", "--live-tx", "--tx-gain=" + args.tx_gain, "--ant=1",
        "--ul-us=3285", "--seconds=600"]
if args.width_auto20:
    argv.append("--width=auto:20")
lines = n3.run_on_goggles(adb, log, n3.plain_script(660, argv, dsp=args.with_dsp), 800)
text = "\n".join(lines)
why = n3.restore_problem(lines)
err = n3.last(lines, r"join: pictures .*errors=(\d+)")
wd = [x for x in n3.re.findall(r" wd=(\d+)", text) if x != "0"]
n3.verdict(log, [
    (why is None and "stock O4 radio is back" in text, why or "stock radio is back"),
    (bool(err) and err[0] == "0", "decode errors: %s" % (err,)),
    (not wd, "no watchdog trips"),
    ("air unit lost" not in text, "air unit not lost"),
], "picture on the panel throughout, 99 % complete pictures at MCS 6 or above (join: done / join: pictures), "
   "late= not growing, goggles not hot")
