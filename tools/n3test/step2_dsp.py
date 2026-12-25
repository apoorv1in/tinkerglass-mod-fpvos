#!/usr/bin/env python3
"""Test plan step 2: the DSP image."""
import sys
sys.dont_write_bytecode = True
import n3lib as n3
import receive

p = n3.parser("--run-step2", "one 10 s receive on CH 15, --ant=1 (antennas 0 and 1), with the DSP image in assets/ "
              "(removed again afterwards). `top` is logged once during the run; compare with step 1.",
              "first run of the DSP image on an N3: a hang is possible (power button, then report). Nothing transmitted.")
args = p.parse_args()
n3.gate(args)
_, adb = n3.prepare(args)
receive.run(adb, n3.Log("step2-dsp"), 1, True, dsp=True)
