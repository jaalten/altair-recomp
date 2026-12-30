#!/usr/bin/env python3
"""Shortens a recorded profile to the functions that ran, as text that can be shared.

    tools/ac1/shorten_profile.py ac1.profdata games/ac1/profile.proftext

What stays per function: its label (an address, for the game's functions), a
checksum of its shape and how often each part ran. install.sh turns the text
back into what the compiler reads.
"""
import subprocess
import sys

source, target = sys.argv[1:3]
text = subprocess.run(["xcrun", "llvm-profdata", "merge", "-text", source, "-o", "-"],
                      check=True, capture_output=True, text=True).stdout
lines = text.split("\n")
start = 0
while lines[start].startswith((":", "#")) and not lines[start].startswith("# Func"):
    start += 1
total, kept = 0, []
for block in "\n".join(lines[start:]).split("\n\n"):
    fields = [x for x in block.split("\n") if x and not x.startswith("#")]
    if len(fields) < 3:
        continue
    total += 1
    if any(int(x) for x in fields[3:3 + int(fields[2])]):
        if "/" in fields[0]:
            sys.exit(f"a label holds a path: {fields[0]}")
        kept.append("\n".join(fields))
with open(target, "w") as out:
    out.write("\n".join(lines[:start]) + "\n" + "\n\n".join(kept) + "\n")
print(f"{len(kept)} of {total} functions ran")
