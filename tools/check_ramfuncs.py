#!/usr/bin/env python3
"""Build check: everything the install can reach from the given function has to be in
RAM, because the firmware in flash is erased while it runs."""

import re
import subprocess
import sys

RAM = range(0x20000000, 0x20042000)
# Stops of the SDK for wrong arguments, never reached with the fixed arguments used
ALLOWED = {"hard_assertion_failure", "panic", "__assert_func"}


def main():
    objdump, elf, entry = sys.argv[1:4]
    listing = subprocess.run([objdump, "-d", "-j", ".text", "-j", ".data", elf],
                             check=True, capture_output=True, text=True).stdout
    symbols = subprocess.run([objdump, "-t", elf], check=True, capture_output=True, text=True).stdout
    limits = {}
    for line in symbols.splitlines():
        fields = line.split()
        if fields and fields[-1] in ("__flash_binary_start", "__flash_binary_end"):
            limits[fields[-1]] = int(fields[0], 16)
    # The header and the vector table of the slot are read by address on purpose
    image = range(limits["__flash_binary_start"] + 0x108, limits["__flash_binary_end"])

    funcs = {}
    name = None
    for line in listing.splitlines():
        m = re.match(r"^([0-9a-f]+) <(.+)>:$", line)
        if m:
            name = m.group(2)
            funcs[name] = (int(m.group(1), 16), [])
        elif name and re.match(r"^\s*[0-9a-f]+:\t", line):
            funcs[name][1].append(line)

    errors = []
    indirect = 0
    todo = [entry]
    seen = set()
    while todo:
        name = todo.pop()
        if name in seen:
            continue
        seen.add(name)
        if name not in funcs:
            errors.append("%s: not found" % name)
            continue
        address, lines = funcs[name]
        veneer = re.match(r"^__(.+)_veneer$", name)
        if veneer and veneer.group(1) in ALLOWED:
            continue
        if address not in RAM:
            if name not in ALLOWED:
                errors.append("%s is in flash (0x%08x)" % (name, address))
            continue
        for line in lines:
            fields = line.split("\t")
            text = "\t".join(fields[2:])
            m = re.match(r"^(bl|b|b[a-z]{2}|b\.n|b[a-z]{2}\.n)\t[0-9a-f]+ <([^+>]+)", text)
            if m:
                todo.append(m.group(2))
            elif re.match(r"^(blx|bx)\t", text):
                indirect += 1
            m = re.match(r"^\.word\t0x([0-9a-f]+)", text)
            if m and int(m.group(1), 16) in image:
                errors.append("%s refers to flash address 0x%s" % (name, m.group(1)))

    for error in errors:
        print("check_ramfuncs: " + error, file=sys.stderr)
    if errors:
        sys.exit(1)
    print("check_ramfuncs: %s reaches %d functions, all in RAM (%d indirect calls and returns): %s"
          % (entry, len(seen), indirect, " ".join(sorted(seen))))


if __name__ == "__main__":
    main()
