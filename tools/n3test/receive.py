"""Steps 1 and 2: receive only."""
import n3lib as n3


def run(adb, log, ant, both, dsp):
    """One 10 s receive run. ant: None for antennas 0 and 1 added."""
    argv = ["join", "--assets=%s/data" % n3.T, "--channel=15", "--no-seek", "--seconds=10"]
    if ant is not None:
        argv.append("--ant=%d" % ant)
    if not both:
        argv.append("--no-both")
    n3.require_stock(adb)
    lines = n3.run_on_goggles(adb, log, n3.plain_script(60, argv, dsp=dsp), 180,
                              during=(r"join: t=", "top -b -n 1 | head -n 25"))
    text = "\n".join(lines)
    bursts = n3.last(lines, r" bursts=(\d+)/(\d+)")
    beacons = [int(x) for x in n3.re.findall(r" bcn=(\d+)", text)]
    why = n3.restore_problem(lines)
    checks = [
        (why is None and "stock O4 radio is back" in text, why or "stock radio is back"),
        ("DRYRUN (RF OFF)" in text and "LIVE-TX" not in text, "nothing transmitted (DRYRUN)"),
        ("rhythm LOCKED" in text or " LOCK " in text, "rhythm locked"),
        (bool(bursts) and int(bursts[1]) > 0 and int(bursts[0]) >= 0.95 * int(bursts[1]),
         "bursts received: %s" % ("/".join(bursts) if bursts else "none")),
        (len(beacons) > 1 and beacons[-1] > beacons[0], "beacons rising: %s" % beacons[-1:]),
    ]
    if dsp:
        checks.append(("could not stage the DSP image" not in text and "fpvos_dsp.bin (" in text, "DSP image staged"))
    else:
        checks.append(("fpvos_dsp.bin (" not in text, "DSP image left out"))
    n3.verdict(log, checks)
