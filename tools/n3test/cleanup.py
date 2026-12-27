#!/usr/bin/env python3
"""Test plan "When done": remove /data/local/tmp/fpvos_t."""
import sys
sys.dont_write_bytecode = True
import n3lib as n3

p = n3.parser("--run-cleanup", "`rm -rf %s` on the goggles." % n3.T,
              "removes the test files and data/pair (the pairing of step 7; keep it until step 8 is over).")
p.add_argument("--discard-pairing", action="store_true", help="needed when data/pair exists")
args = p.parse_args()
n3.gate(args)
adb = n3.Adb()
n3.check_product(adb)
n3.require_stock(adb)
if n3.exists(adb, "-e %s/data/pair" % n3.T) and not args.discard_pairing:
    raise n3.Refused("data/pair exists: add --discard-pairing")
log = n3.Log("cleanup")
adb.must("shell", "rm -rf %s" % n3.T)
log(adb.must("shell", "ls -A /data/local/tmp"))
n3.verdict(log, [(not n3.exists(adb, "-e " + n3.T), "removed")])
