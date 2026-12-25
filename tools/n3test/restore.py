#!/usr/bin/env python3
"""Test plan "Getting back to stock": fpvos_view stock."""
import sys
sys.dont_write_bytecode = True
import n3lib as n3

p = n3.parser("--run-restore", "`fpvos_view stock` if needed (or --force), then check the goggles are stock.",
              "resets the radio chip and restarts DJI's radio service; an O4 link drops.")
p.add_argument("--force", action="store_true", help="run stock even if the goggles look stock")
args = p.parse_args()
n3.gate(args)
adb = n3.Adb()
n3.check_product(adb)
log = n3.Log("restore")
why = n3.stock_problem(adb)
log("n3test: " + (why or "the goggles are stock"))
if why or args.force:
    log(adb.shell("timeout -k 15 60 %s/bin/fpvos_view stock" % n3.T, timeout=120)[1])
why = n3.stock_problem(adb)
n3.verdict(log, [(why is None, why or "goggles stock")],
           None if why is None else "hold the power button, start the goggles again, report it first")
