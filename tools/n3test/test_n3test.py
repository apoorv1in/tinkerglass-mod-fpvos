#!/usr/bin/env python3
"""PC tests of the step scripts against fake_adb.py. No device. Run: python test_n3test.py"""
import sys
sys.dont_write_bytecode = True
import json, os, shutil, stat, subprocess, sys, tempfile, unittest, zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
BASH = next((b for b in ("C:/Program Files/Git/bin/bash.exe", "/bin/bash") if os.path.exists(b)), "bash")

FAKE_VIEW = r"""#!/bin/sh
# %(markers)s
T=$(dirname $(dirname $0))
echo "$@" >> $T/ran.txt
case $1 in
self-test) echo 'fpvos_view: self-test OK';;
stock) echo 'fpvos_view: stock ran';;
replay) echo 'fpvos_view: replay done (submitted=5 decoded=5 pushed=5 reclaimed=5 errors=0)';;
join)
  m='DRYRUN (RF OFF)'; case "$*" in *--live-tx*) m='LIVE-TX Band-4';; esac
  [ -f $T/assets/fpvos_dsp.bin ] && echo 'fpvos_view: loaded x/assets/fpvos_dsp.bin (1 B)'
  echo "join: CH 15 (5839 MHz) $m gain=0x00, ground 1a2b3c4d, rhythm LOCKED"
  echo 'join: scheduler configured: x'
  echo 'join: t=  1s LINK | fire=10 miss=0 late=0 wd=0 | bcn=3 peer=1a2b3c4d LOCK bursts=10/10'
  case "$*" in *--free-run*--live-tx*) sleep 3;; esac
  echo 'join: t=  2s LINK | fire=20 miss=0 late=0 wd=0 | bcn=9 peer=1a2b3c4d LOCK bursts=20/20'
  echo 'fpvos_view: stock O4 radio is back';;
esac
"""


class N3Test(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.repo = self.tmp / "repo"
        shutil.copytree(HERE, self.repo / "tools" / "n3test")
        self.contract(0)
        root = self.root = self.tmp / "root"
        (root / "data/local/tmp").mkdir(parents=True)
        (root / "sys/bus/usb/devices/1").mkdir(parents=True)
        (root / "sys/bus/usb/devices/1/idVendor").write_text("2ca3\n")
        (root / "sys/bus/usb/devices/1/idProduct").write_text("1020\n")
        (root / "sysbin").mkdir()
        gp = root / "sysbin/getprop"
        gp.write_bytes(b'#!/bin/sh\ncase $1 in ro.product.device) echo e3t_zv300;; *) echo running;; esac\n')
        gp.chmod(gp.stat().st_mode | stat.S_IEXEC)
        self.logs = self.tmp / "logs"
        self.env = dict(os.environ, N3_ADB=str(self.repo / "tools/n3test/fake_adb.py"), N3_LOG_DIR=str(self.logs),
                        N3_POLL_S="0.3", FAKE_ROOT=str(root), FAKE_BASH=BASH)

    def contract(self, tx):
        self.repo.mkdir(exist_ok=True)
        (self.repo / "contract.json").write_text(json.dumps({"s2dsp": {"tx_live": {"zv902": 1, "zv300": tx}}}))

    def zip(self, tx=False, n3=True, platform="zv300"):
        marks = ([] if not n3 else ["amplifier options for GPIO bank 2 are for the Goggles 3"]) + \
                ([] if tx else ["transmitting is not enabled on these goggles"])
        path = self.tmp / ("b%d%d%s.zip" % (tx, n3, platform))
        with zipfile.ZipFile(path, "w") as z:
            z.writestr("release.json", json.dumps({"manifest": {"platforms": {platform: "1"}}}))
            z.writestr("files/mods/fpvos/bin/fpvos_view", (FAKE_VIEW % {"markers": "; ".join(marks)}).replace("\r", ""))
            for n in ("fpvos_ap", "fpvos_l1c_standalone", "fpvos_dsp", "fpvos_dsp_boot"):
                z.writestr("files/mods/fpvos/assets/%s.bin" % n, n)
        return "--zip=%s" % path

    def run_script(self, name, *args):
        r = subprocess.run([sys.executable, str(self.repo / "tools/n3test" / name), *args], env=self.env,
                           capture_output=True, text=True, timeout=300)
        return r.returncode, r.stdout + r.stderr

    def calls(self):
        p = self.root / "calls.txt"
        return p.read_text() if p.exists() else ""

    def ran(self):
        p = self.root / "data/local/tmp/fpvos_t/ran.txt"
        return p.read_text() if p.exists() else ""

    def all_logs(self):
        return "".join(p.read_text() for p in self.logs.glob("*.log"))

    def setup_device(self, z):
        rc, out = self.run_script("setup_push.py", "--run-setup", z)
        self.assertEqual(rc, 0, out)

    def test_no_flag_no_adb(self):
        for s in ("setup_push", "step1_receive", "step2_dsp", "step3_replay", "step4_dryrun", "step5_burst",
                  "step6_watchdog", "step7_pair", "step8_video", "step9_check", "restore", "cleanup"):
            rc, out = self.run_script(s + ".py")
            self.assertEqual(rc, 2, out)
            self.assertIn("RISK:", out)
        self.assertEqual(self.calls(), "")

    def test_transmit_refused(self):
        full = ["--confirm-transmit", "--confirm-replaces-pairing"]
        steps = [("step4_dryrun.py", ["--run-step4"]), ("step5_burst.py", ["--run-step5", "--part=burst", full[0]]),
                 ("step5_burst.py", ["--run-step5", "--part=dump"]), ("step6_watchdog.py", ["--run-step6", full[0]]),
                 ("step7_pair.py", ["--run-step7", *full]), ("step8_video.py", ["--run-step8", full[0]])]
        for tx_contract, tx_build in ((0, True), (0, False), (1, False)):
            self.contract(tx_contract)
            for s, a in steps:
                rc, out = self.run_script(s, *a, self.zip(tx=tx_build))
                self.assertEqual(rc, 2, out)
                self.assertIn("tx_live", out)
        self.contract(1)
        for s, a in (("step6_watchdog.py", ["--run-step6"]), ("step6_watchdog.py", ["--run-step6", "--confirm-trans"]),
                     ("step7_pair.py", ["--run-step7", "--confirm-transmit"])):
            rc, out = self.run_script(s, *a, self.zip(tx=True))
            self.assertEqual(rc, 2, out)
        self.assertEqual(self.calls(), "")

    def test_wrong_builds_refused(self):
        for z in (self.zip(n3=False), self.zip(platform="zv902")):
            rc, out = self.run_script("step1_receive.py", "--run-step1", z)
            self.assertEqual(rc, 2, out)
        self.assertEqual(self.calls(), "")

    def test_receive_redacts_and_never_overwrites(self):
        z = self.zip()
        self.setup_device(z)
        for script, flag in (("step1_receive.py", "--run-step1"), ("step2_dsp.py", "--run-step2")):
            rc, out = self.run_script(script, flag, z)
            self.assertEqual(rc, 0, out)
            self.assertNotIn("1a2b3c4d", out)
        self.assertNotIn("1a2b3c4d", self.all_logs())
        self.assertIn("ground <redacted>", self.all_logs())
        self.assertNotIn("--live-tx", self.ran())
        self.assertNotIn("stock", self.ran())
        self.assertFalse((self.root / "data/local/tmp/fpvos_t/assets/fpvos_dsp.bin").exists())
        before = len(list(self.logs.glob("*.log")))
        self.run_script("step2_dsp.py", "--run-step2", z)
        self.assertEqual(len(list(self.logs.glob("*.log"))), before + 1)
        self.assertNotIn("devices", self.calls().replace("/sys/bus/usb/devices", ""))

    def test_watchdog_kills_and_restores(self):
        self.contract(1)
        z = self.zip(tx=True)
        self.setup_device(z)
        rc, out = self.run_script("step6_watchdog.py", "--run-step6", "--confirm-transmit", z)
        self.assertEqual(rc, 0, out)
        self.assertIn("n3test: KILLED", out)
        self.assertNotIn("t=  2s", out)  # killed before the program's own end
        self.assertIn("--live-tx", self.ran())

    def test_replay_dryrun_check(self):
        self.contract(1)
        z = self.zip(tx=True)
        self.setup_device(z)
        video = self.tmp / "v.rec"
        video.write_bytes(b"x")
        for args in (["step3_replay.py", "--run-step3", "--video=%s" % video, z],
                     ["step4_dryrun.py", "--run-step4", z],
                     ["step9_check.py", "--run-step9", "--test=restart", "--result=pass"],
                     ["restore.py", "--run-restore"]):
            rc, out = self.run_script(*args)
            self.assertEqual(rc, 0, out)
        self.assertNotIn("--live-tx", self.ran())

    def test_redact(self):
        sys.path.insert(0, str(HERE))
        import n3lib
        for s in ("ground 1a2b3c4d, x", "ground than 1a2b3c4d", "peer=1a2b3c4d", "chip_sn=1a2b3c4d", "device '1a2b3c4d'"):
            self.assertNotIn("1a2b", n3lib.redact(s))

    def test_log_folder_in_repo_refused(self):
        self.env["N3_LOG_DIR"] = str(self.repo / "logs")
        rc, out = self.run_script("restore.py", "--run-restore")
        self.assertEqual(rc, 2, out)


if __name__ == "__main__":
    unittest.main()
