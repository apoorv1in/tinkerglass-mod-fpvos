"""Shared code of the docs/n3-test-plan.md step scripts (Goggles N3, over adb).

One script runs one step. Without its typed --run-... flag a script only says what it would do and
calls no adb. Each takes --zip=<tinkerglass-mod-zv300.zip>, the build whose files setup_push.py put
on the goggles. Logs go to D:/Projects/FPV/n3/images/logs (N3_LOG_DIR), a new name each time, with
serial-derived values redacted. N3_ADB names another adb. Nothing is installed; the only place
written on the goggles is /data/local/tmp/fpvos_t.
"""
import argparse, atexit, hashlib, json, os, re, shutil, subprocess, sys, tempfile, time, zipfile
from datetime import datetime
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
T = "/data/local/tmp/fpvos_t"
DSP = ("fpvos_dsp_boot.bin", "fpvos_dsp.bin")
# Compiled only into an N3 build / only into a build with tx_live 0 (service/fpvos_join.c).
MARK_N3 = b"amplifier options for GPIO bank 2 are for the Goggles 3"
MARK_NO_TX = b"transmitting is not enabled on these goggles"

USB_IDS = ('for d in /sys/bus/usb/devices/*; do [ -f $d/idVendor ] && '
           'echo "$(cat $d/idVendor):$(cat $d/idProduct)"; done; true')

_REDACT = [
    (re.compile(r"\bground( than)? [0-9a-fA-F]{2,8}"), r"ground\1 <redacted>"),
    (re.compile(r"\bpeer=[0-9a-fA-F]{2,8}"), "peer=<redacted>"),  # our address, once paired
    (re.compile(r"(chip_sn|serialno)=\S+"), r"\1=<redacted>"),
    (re.compile(r"device '[^']*'"), "device '<redacted>'"),        # adb errors name the serial
]


def redact(text):
    for rx, to in _REDACT:
        text = rx.sub(to, text)
    return text


class Refused(SystemExit):
    def __init__(self, why):
        print("REFUSED: " + why)
        super().__init__(2)


def parser(flag, what, risk, transmits=False):
    """The command line of one step. --run-... is stored as args.run."""
    text = "WHAT: %s\nRISK: %s" % (what, risk)
    p = argparse.ArgumentParser(description=text, allow_abbrev=False,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument(flag, dest="run", action="store_true", help="required: run this step (owner's OK first)")
    p.add_argument("--zip", help="the zv300 build that is on the goggles")
    if transmits:
        p.add_argument("--confirm-transmit", action="store_true",
                       help="required: this transmits and can destroy an amplifier")
    p.set_defaults(_flag=flag, _text=text, _transmits=transmits)
    return p


def gate(args, extra=()):
    """Refuse, before any adb call, unless every typed flag was given. extra: (flag, given)."""
    print(args._text)
    need = [(args._flag, args.run)]
    if args._transmits:
        need.append(("--confirm-transmit", args.confirm_transmit))
    missing = [f for f, given in need + list(extra) if not given]
    if missing:
        raise Refused("nothing was run. Needs: " + " ".join(missing))


def contract_tx_live():
    def find(node):
        if isinstance(node, dict):
            if "tx_live" in node:
                return node["tx_live"]
            for v in node.values():
                r = find(v)
                if r is not None:
                    return r
        return None
    v = find(json.loads((REPO / "contract.json").read_text(encoding="utf-8")))
    return v.get("zv300") if isinstance(v, dict) else v


class Build:
    """The files of a zv300 release zip, checked and unpacked to a temporary folder."""

    def __init__(self, path):
        if not path:
            raise Refused("give --zip=<tinkerglass-mod-zv300.zip>")
        self.dir = Path(tempfile.mkdtemp(prefix="n3test-"))
        atexit.register(shutil.rmtree, self.dir, True)
        try:
            with zipfile.ZipFile(path) as z:
                platforms = json.loads(z.read("release.json"))["manifest"]["platforms"]
                if list(platforms) != ["zv300"]:
                    raise Refused("the zip is not a zv300-only build: %s" % list(platforms))
                self.files = {}
                for name in z.namelist():
                    m = re.fullmatch(r"files/mods/fpvos/(?:bin/(fpvos_view)|assets/(fpvos_\w+\.bin))", name)
                    if not m:
                        continue
                    base = m.group(1) or m.group(2)
                    rel = "bin/" + base if m.group(1) else ("dsp/" if base in DSP else "assets/") + base
                    (self.dir / base).write_bytes(z.read(name))
                    self.files[rel] = self.dir / base
        except (OSError, KeyError, ValueError, zipfile.BadZipFile) as e:
            raise Refused("cannot read the zip: %s" % e)
        if "bin/fpvos_view" not in self.files:
            raise Refused("no fpvos_view in the zip")
        data = self.files["bin/fpvos_view"].read_bytes()
        if MARK_N3 not in data:
            raise Refused("fpvos_view is not recognisably an N3 build: never run a Goggles 3 binary on an N3")
        self.tx_live = MARK_NO_TX not in data

    def require_tx_live(self):
        """For steps that need transmit code: both the contract and the build must have tx_live 1."""
        if contract_tx_live() != 1:
            raise Refused("tx_live is 0 for zv300 in contract.json: this step cannot run (owner's decision, "
                          "docs/n3-test-plan.md)")
        if not self.tx_live:
            raise Refused("this build has tx_live 0: pack again after changing contract.json")


class Adb:
    def __init__(self):
        exe = os.environ.get("N3_ADB")
        if not exe:
            sdk = "D:/Android/android-sdk/platform-tools/adb.exe"
            exe = sdk if os.path.exists(sdk) else "adb"
        self.cmd = [sys.executable, exe] if exe.endswith(".py") else [exe]

    def run(self, *a, timeout=60):
        """(exit code, redacted output). Never `adb devices`: it prints the serial."""
        try:
            r = subprocess.run(self.cmd + ["-d", *a], capture_output=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            return 124, "adb timed out"
        except OSError as e:
            return 127, "cannot run adb: %s" % e
        out = r.stdout.decode("utf-8", "replace") + r.stderr.decode("utf-8", "replace")
        return r.returncode, redact(out.replace("\r\n", "\n"))

    def shell(self, command, timeout=60):
        return self.run("shell", command, timeout=timeout)

    def must(self, *a, timeout=120):
        rc, out = self.run(*a, timeout=timeout)
        if rc:
            raise Refused("adb %s failed (%d): %s" % (a[0], rc, out.strip()))
        return out


class Log:
    """A new file for each run; never overwrites."""

    def __init__(self, step):
        d = Path(os.environ.get("N3_LOG_DIR", "D:/Projects/FPV/n3/images/logs")).resolve()
        if d == REPO or REPO in d.parents:
            raise Refused("the log folder must be outside the repository")
        d.mkdir(parents=True, exist_ok=True)
        stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
        for n in range(1000):
            self.path = d / ("%s_%s%s.log" % (stamp, step, "_%d" % n if n else ""))
            try:
                self.f = open(self.path, "x", encoding="utf-8", newline="\n")
                break
            except FileExistsError:
                pass
        else:
            raise Refused("no free log name")
        self.stem = self.path.stem
        print("log: %s" % self.path)

    def __call__(self, line):
        line = redact(line.rstrip("\n"))
        print(line, flush=True)
        self.f.write(line + "\n")
        self.f.flush()


def check_product(adb):
    out = adb.must("shell", "getprop ro.product.device").strip()
    if out != "e3t_zv300":
        raise Refused("not a Goggles N3 (ro.product.device=%r)" % out)


def stock_problem(adb):
    """None when DJI's radio is up, else what is wrong."""
    rc, agent = adb.shell("getprop init.svc.dji_sdrs_agent")
    rc2, ids = adb.shell(USB_IDS)
    if rc or rc2:
        return "cannot read the goggles' state"
    if agent.strip() != "running":
        return "dji_sdrs_agent is %r, not running" % agent.strip()
    if "2ca3:1020" not in ids.split():
        return "USB ID 2ca3:1020 is not there: %s" % " ".join(ids.split())
    return None


def require_stock(adb):
    why = stock_problem(adb)
    if why:
        raise Refused("the goggles are not stock: %s. See restore.py" % why)


def exists(adb, test):
    """`test` on the goggles, judged by output: not every adbd passes exit codes on."""
    return "n3yes" in adb.shell("test %s && echo n3yes" % test)[1]


def require_files(adb, build):
    """The files on the goggles are the ones of this build."""
    for rel, local in build.files.items():
        want = hashlib.sha256(local.read_bytes()).hexdigest()
        where = "%s/%s" % (T, rel)
        rc, out = adb.shell("sha256sum %s" % where)
        if rc or out.split()[:1] != [want]:
            raise Refused("%s on the goggles is missing or not from this zip: run setup_push.py" % rel)


def prepare(args, needs_tx_build=False):
    """Everything a radio step checks after its flags. Returns (build, adb)."""
    build = Build(args.zip)
    if needs_tx_build or args._transmits:
        build.require_tx_live()
    adb = Adb()
    check_product(adb)
    require_stock(adb)
    require_files(adb, build)
    return build, adb


_STOCK_FN = """stock_ok() {
  [ "$(getprop init.svc.dji_sdrs_agent)" = running ] || return 1
  for d in /sys/bus/usb/devices/*; do
    [ -f $d/idVendor ] && [ "$(cat $d/idVendor):$(cat $d/idProduct)" = 2ca3:1020 ] && return 0
  done
  return 1
}
"""
_RESTORE = """if ! stock_ok; then
  echo 'n3test: not stock, running fpvos_view stock' >> $L
  timeout -k 15 60 bin/fpvos_view stock >> $L 2>&1
  echo "n3test: stock exit $?" >> $L
fi
if stock_ok; then echo 'n3test: radio stock' >> $L; else echo 'n3test: RADIO NOT STOCK' >> $L; fi
"""


def plain_script(seconds, argv, radio=True, dsp=False):
    """The goggles-side script of one run: the program under timeout, then the restore if needed."""
    s = _STOCK_FN + "cd %s || exit 90\nL=$1\n: > $L\n" % T
    s += "rm -f %s\n" % " ".join("assets/" + n for n in DSP)
    if dsp:
        s += "cp %s assets/ || exit 91\n" % " ".join("dsp/" + n for n in DSP)
    s += "timeout -k 15 %d bin/fpvos_view %s >> $L 2>&1\n" % (seconds, " ".join(argv))
    s += 'echo "n3test: exit $?" >> $L\n'
    if radio:
        s += _RESTORE
    s += "rm -f %s\n" % " ".join("assets/" + n for n in DSP)
    return s + "echo 'n3test: done' >> $L\n"


def watchdog_script(argv, dsp=False):
    """Start join, kill -9 it at the first reported burst, wait, then restore."""
    s = _STOCK_FN + "cd %s || exit 90\nL=$1\n: > $L\n" % T
    s += "rm -f %s\n" % " ".join("assets/" + n for n in DSP)
    if dsp:
        s += "cp %s assets/ || exit 91\n" % " ".join("dsp/" + n for n in DSP)
    s += "bin/fpvos_view %s >> $L 2>&1 &\nP=$!\n" % " ".join(argv)
    s += r"""i=0
while kill -0 $P 2>/dev/null && [ $i -lt 600 ]; do
  grep -q 'fire=[1-9]' $L && break
  i=$((i+1)); sleep 0.1
done
if grep -q 'fire=[1-9]' $L && ! grep -q 'restoring stock' $L && kill -0 $P 2>/dev/null; then
  read up rest < /proc/uptime
  kill -9 $P
  echo "n3test: KILLED with -9 at uptime $up; 5 s without restore, watch the SDR" >> $L
  sleep 5
else
  echo 'n3test: NOT KILLED: no burst seen while it ran; ending it' >> $L
  kill -TERM $P 2>/dev/null
  i=0
  while kill -0 $P 2>/dev/null && [ $i -lt 450 ]; do i=$((i+1)); sleep 0.1; done
  kill -9 $P 2>/dev/null
fi
wait $P
echo "n3test: exit $?" >> $L
"""
    s += _RESTORE
    s += "rm -f %s\n" % " ".join("assets/" + n for n in DSP)
    return s + "echo 'n3test: done' >> $L\n"


def run_on_goggles(adb, log, script, budget, during=None):
    """Push the script, start it under nohup (losing USB does not stop it), follow its log.
    during: (regex, command): run the command once, when a line matches. Returns the lines."""
    name = log.stem
    with tempfile.TemporaryDirectory() as d:
        local = Path(d) / "run.sh"
        local.write_bytes(script.encode())
        adb.must("push", str(local), "%s/%s.sh" % (T, name))
    for line in script.splitlines():
        if "bin/fpvos_view " in line and "stock >>" not in line:
            log("n3test: command: " + line.strip())
    adb.must("shell", "cd %s && nohup sh %s.sh %s.txt > /dev/null 2>&1 < /dev/null &" % (T, name, name))
    lines, seen, done, extra = [], 0, False, None
    poll = float(os.environ.get("N3_POLL_S", "1"))
    end = time.time() + budget
    try:
        while not done and time.time() < end:
            time.sleep(poll)
            rc, out = adb.shell("cat %s/%s.txt 2>/dev/null" % (T, name), timeout=20)
            if rc:
                continue
            full = out.split("\n")[:-1]  # complete lines only, so redaction sees whole values
            for line in full[seen:]:
                log(line)
                lines.append(line)
                done = done or line == "n3test: done"
                if during and extra is None and re.search(during[0], line):
                    extra = adb.shell(during[1], timeout=20)[1]
            seen = max(seen, len(full))
    except KeyboardInterrupt:
        log("n3test: interrupted on the PC; the run on the goggles goes on and restores by itself")
        raise
    if extra:
        log("n3test: output of `%s` during the run:\n%s" % (during[1], extra))
    if not done:
        log("n3test: FAIL: the run did not report its end. Check with restore.py; if the goggles do not respond, "
            "hold the power button, start them again and report it first.")
        raise SystemExit(1)
    return lines


def restore_problem(lines):
    text = "\n".join(lines)
    if re.search(r"RESTORE FAILED|NOT restored|n3test: RADIO NOT STOCK", text):
        return "restore failed: switch the goggles off with the power button, start again, report it first"
    if "n3test: not stock" in text:
        return "the program did not restore DJI's radio by itself"
    return None


def last(lines, pattern):
    """The groups of the last line matching, or None."""
    for line in reversed(lines):
        m = re.search(pattern, line)
        if m:
            return m.groups()
    return None


def verdict(log, checks, note=None):
    """checks: (passed, text). Prints them and exits 0 or 1."""
    for ok, text in checks:
        log("n3test: %s %s" % ("ok  " if ok else "FAIL", text))
    passed = all(ok for ok, _ in checks)
    log("n3test: %s. Do not go on until the step passes." %
        ("automatic checks passed" if passed else "STEP NOT PASSED"))
    if note:
        log("n3test: still to check by you: " + note)
    if not passed:
        raise SystemExit(1)
