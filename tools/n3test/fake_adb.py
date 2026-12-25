#!/usr/bin/env python3
"""Stand-in for adb in test_n3test.py: runs "goggles" commands in a local bash, in a fake root."""
import os, shutil, subprocess, sys

root = os.environ["FAKE_ROOT"].replace("\\", "/")


def local(text):
    for p in ("/data/local/tmp", "/sys/bus/usb/devices"):
        text = text.replace(p, root + p)
    return text


args = sys.argv[1:]
with open(root + "/calls.txt", "a", encoding="utf-8") as f:
    f.write(repr(args) + "\n")
assert args[0] == "-d"
if args[1] == "push":
    src, dst = args[2], local(args[3])
    if dst.endswith(".sh"):
        with open(src, "rb") as f:
            data = local(f.read().decode()).encode()
        with open(dst, "wb") as f:
            f.write(data)
    else:
        shutil.copyfile(src, dst)
    sys.exit(0)
assert args[1] == "shell"
cmd = 'export PATH="$(cygpath -u "%s/sysbin" 2>/dev/null || echo "%s/sysbin"):$PATH"; %s' % (root, root, local(args[2]))
sys.exit(subprocess.run([os.environ.get("FAKE_BASH", "bash"), "-c", cmd]).returncode)
