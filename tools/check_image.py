#!/usr/bin/env python3
"""Build check: the firmware really has the start-up it declares in its update image.
An image that says "keeps the power pin" and does not would drop the power output of
a running server when it is installed.

usage: check_image.py <objdump> <elf>"""

import re
import struct
import subprocess
import sys

DESC_OFFSET = 0x10
DESC_MAGIC = 0x31584344
DESC_KEEPS_PWR = 1


def check(symbols, header):
    """symbols: objdump -t, header: bytes of the .upd_header section. Returns errors."""
    table = {}
    for line in symbols.splitlines():
        fields = line.split()
        if len(fields) >= 4 and re.fullmatch(r"[0-9a-f]{8}", fields[0]):
            table[fields[-1]] = int(fields[0], 16)

    errors = []
    # The SDK must not run its own early resets (they reset the pin registers), ours must
    if "__pre_init_runtime_init_early_resets" in table:
        errors.append("runtime_init_early_resets of the SDK is registered (PICO_RUNTIME_SKIP_INIT_EARLY_RESETS missing?)")
    if "__pre_init_pwr_keep_early_resets" not in table or "pwr_keep_early_resets" not in table:
        errors.append("pwr_keep_early_resets is not registered as start-up function")
        return errors

    magic, flags, keep = struct.unpack_from("<III", header, DESC_OFFSET)
    size = struct.unpack_from("<I", header, 0x2c)[0]
    if magic != DESC_MAGIC or not flags & DESC_KEEPS_PWR:
        errors.append("the image does not declare itself (upd_desc)")
    if keep != table["pwr_keep_early_resets"] | 1:
        errors.append("the image declares 0x%08x as start-up function, pwr_keep_early_resets is at 0x%08x"
                      % (keep, table["pwr_keep_early_resets"]))
    if size != table["__flash_binary_end"] - table["__flash_binary_start"]:
        errors.append("size in the image does not match the layout")
    return errors


def main():
    objdump, elf = sys.argv[1:3]
    symbols = subprocess.run([objdump, "-t", elf], check=True, capture_output=True, text=True).stdout
    dump = subprocess.run([objdump, "-s", "-j", ".upd_header", elf], check=True, capture_output=True, text=True).stdout
    header = b""
    for line in dump.splitlines():
        # " 10008000 4a4b4443 01000000 00000000 00000000  JKDC............"
        if line.startswith(" ") and line[1:9].strip():
            header += bytes.fromhex("".join(line[1:].split("  ")[0].split()[1:]))
    errors = check(symbols, header)
    for error in errors:
        print("check_image: " + error, file=sys.stderr)
    if errors:
        sys.exit(1)
    print("check_image: start-up function pwr_keep_early_resets registered and declared, version %s"
          % header[0x1c:0x2c].split(b"\0")[0].decode())


if __name__ == "__main__":
    main()
