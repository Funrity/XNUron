#!/usr/bin/env python3
"""Resolve the `[crash] binary-offset=0x...` line of boot.err to the symbol that contains it (nm -n)."""
import re, subprocess, sys
m = re.search(r"binary-offset=0x([0-9a-f]+)", open(sys.argv[1], errors="replace").read())
if m:
    o = int(m.group(1), 16); s = None
    for l in subprocess.run(["nm", "-n", sys.argv[2]], capture_output=True, text=True).stdout.splitlines():
        p = l.split()
        if len(p) == 3:
            if int(p[0], 16) > o: break
            s = p[2]
    print("[crash] symbol containing the faulting rip:", s)
