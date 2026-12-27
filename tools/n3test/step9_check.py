#!/usr/bin/env python3
"""Test plan step 9: after each test of the installed mod, check and record the goggles' state. Read-only."""
import sys
sys.dont_write_bytecode = True
import n3lib as n3

TESTS = ["start", "channel-list", "back", "other-aircraft", "pair", "kill-child", "kill-supervisor",
         "restart", "radio-held", "armed"]
p = n3.parser("--run-step9", "read product, dji_sdrs_agent, USB ID and uptime, and save them with --test and --result. "
              "You install the mod (ask the owner) and do the test by hand; this installs and kills nothing.",
              "none: read-only. The test you do by hand has the risks in the plan; a tx_live 1 session transmits.")
p.add_argument("--test", choices=TESTS)
p.add_argument("--result", choices=["pass", "fail"], help="what you saw")
args = p.parse_args()
n3.gate(args, extra=[("--test=NAME", args.test), ("--result=pass|fail", args.result)])
adb = n3.Adb()
n3.check_product(adb)
log = n3.Log("step9-" + args.test)
for cmd in ("getprop init.svc.dji_sdrs_agent", n3.USB_IDS, "uptime"):
    log(adb.shell(cmd)[1])
running = args.test in ("start", "channel-list", "back", "pair", "kill-child")  # the session goes on
why = None if running else n3.stock_problem(adb)
n3.verdict(log, [(args.result == "pass", "seen by you: " + args.result),
                 (why is None, why or ("session still on" if running else "goggles stock"))],
           "`./tg logs --mod=fpvos --since=session` (redact ground <8 hex> and peer=), and at the end an O4 link")
