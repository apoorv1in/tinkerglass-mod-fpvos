#!/usr/bin/env python3
"""Test plan step 6: the watchdog, with the kill done on the goggles."""
import sys
sys.dont_write_bytecode = True
import n3lib as n3

p = n3.parser("--run-step6",
              "start a 3 s free-running join at gain 0; a script on the goggles kills it with -9 at its first reported "
              "burst, waits 5 s without restore, then runs `fpvos_view stock`. Connect as for step 5; watch the SDR.",
              "TRANSMITS; can destroy an amplifier. If bursts go on after the kill, switch the goggles off.",
              transmits=True)
p.add_argument("--with-dsp", action="store_true", help="only after step 2 passed")
args = p.parse_args()
n3.gate(args)
_, adb = n3.prepare(args)
log = n3.Log("step6-watchdog")
argv = ["join", "--assets=%s/data" % n3.T, "--channel=15", "--ant=1", "--ul-us=3285", "--free-run", "--live-tx",
        "--tx-gain=0x00", "--seconds=3"]
log("n3test: WATCH THE SDR NOW")
lines = n3.run_on_goggles(adb, log, n3.watchdog_script(argv, dsp=args.with_dsp), 240)
text = "\n".join(lines)
n3.verdict(log, [
    (any(l.startswith("n3test: KILLED") for l in lines), "killed while bursts were running"),
    ("n3test: radio stock" in lines and "RESTORE FAILED" not in text, "radio restored by `stock`"),
], "on the SDR, bursts stopped within about 200 ms of the kill, long before the 3 s were over. The script cannot see "
   "this: the step has not passed without it")
