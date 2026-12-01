#!/usr/bin/env python3
"""Condense an esctest log: one line per failing test with its reason."""
import re
import sys

log = open(sys.argv[1] if len(sys.argv) > 1 else "/tmp/esctest.log").read().split("\n")
cur = None
reason = {}
for i, line in enumerate(log):
    m = re.search(r'line \d+, in (test_\w+)', line)
    if m:
        cur = m.group(1)
    if cur and ("TestFailure" in line or "ChecksumException" in line or "Error" in line.split(":")[0]):
        if cur not in reason:
            r = line.split(": ", 1)[-1][:110]
            if "Checksum" in line:
                # first location line
                for j in range(i + 1, min(i + 6, len(log))):
                    if "expected" in log[j] or "Point" in log[j]:
                        r = "checksum " + log[j].strip()[:90]
                        break
            reason[cur] = r
failed = False
for line in log:
    if "TESTS FAILED" in line or "tests passed" in line:
        failed = True
        continue
    if failed and re.match(r'^\w+Tests\.test_\w+', line.strip()):
        name = line.strip().split(".")[1]
        print(f"{line.strip():70s} {reason.get(name, '?')}")
