#!/usr/bin/env python3
"""Test plan "Set up": push a build to /data/local/tmp/fpvos_t and run self-test."""
import sys
sys.dont_write_bytecode = True
import n3lib as n3

p = n3.parser("--run-setup", "push fpvos_view and the images of --zip to %s, then `fpvos_view self-test`." % n3.T,
              "low: writes only under /data/local/tmp; the radio is not touched; nothing is installed.")
args = p.parse_args()
n3.gate(args)
build = n3.Build(args.zip)
adb = n3.Adb()
n3.check_product(adb)
n3.require_stock(adb)
log = n3.Log("setup")
log("n3test: build tx_live=%d" % build.tx_live)
adb.must("shell", "mkdir -p %s/bin %s/assets %s/dsp %s/data && chmod 700 %s" % ((n3.T,) * 5))
for rel, local in sorted(build.files.items()):
    adb.must("push", str(local), "%s/%s" % (n3.T, rel))
    log("n3test: pushed " + rel)
n3.require_files(adb, build)
rc, out = adb.shell("chmod 700 %s/bin/fpvos_view; %s/bin/fpvos_view self-test" % (n3.T, n3.T))
log(out)
n3.verdict(log, [(rc == 0 and "self-test OK" in out, "self-test")])
