#!/usr/bin/env python3
"""Test plan step 3: picture check with a replay."""
import os
import sys
sys.dont_write_bytecode = True
import n3lib as n3

p = n3.parser("--run-step3", "push --video (recorded with FPVOS_VIDEO_SAVE, up to 16 MiB) and replay it on the panel "
              "for up to 60 s. LOOK AT THE PANEL.",
              "radio not touched. The display may stay black or not come back (restart the goggles).")
p.add_argument("--video", help="recording on the PC")
p.add_argument("--width", type=int, default=1280)
p.add_argument("--height", type=int, default=720)
p.add_argument("--raw-hevc", action="store_true", help="a single Annex-B picture, repeated")
args = p.parse_args()
n3.gate(args)
if not args.video or not os.path.isfile(args.video) or not 0 < os.path.getsize(args.video) <= 16 << 20:
    raise n3.Refused("give --video=FILE of 1 byte to 16 MiB")
_, adb = n3.prepare(args)
log = n3.Log("step3-replay")
adb.must("push", os.path.abspath(args.video), n3.T + "/video.rec")
argv = ["replay", "video.rec", "--width=%d" % args.width, "--height=%d" % args.height, "--fps=60"]
if args.raw_hevc:
    argv.append("--raw-hevc")
lines = n3.run_on_goggles(adb, log, n3.plain_script(60, argv, radio=False), 150)
r = n3.last(lines, r"replay done \(submitted=(\d+) decoded=(\d+) .*errors=(\d+)\)")
n3.verdict(log, [(bool(r) and r[2] == "0" and r[0] == r[1] and r[0] != "0",
                  "submitted/decoded/errors: %s" % (r,)),
                 (n3.stock_problem(adb) is None, "goggles stock")],
           "the right picture was on the panel and the goggles' own screen came back")
