#!/usr/bin/env python3
"""Makes the update image (.upd) from the firmware binary, and with --boot the
.uf2 for the first hand flash (first stage + firmware)."""

import argparse
import struct
import sys
import zlib

BOOT_SIZE = 0x8000
APP_OFFSET = 0x8000
APP_SIZE = 512 * 1024 - APP_OFFSET
FLASH_BASE = 0x10000000
MAGIC = b"JKDC"
HEADER_SIZE = 16
VTOR_OFFSET = 0x100

UF2_MAGIC_START0 = 0x0A324655
UF2_MAGIC_START1 = 0x9E5D5157
UF2_MAGIC_END = 0x0AB16F30
UF2_FLAG_FAMILY_ID = 0x2000
UF2_FAMILY_RP2040 = 0xE48BFF56


def make_upd(app):
    if app[:8] != MAGIC + struct.pack("<I", 1):
        sys.exit("firmware binary does not start with the update header (not linked with memmap_app.ld?)")
    if len(app) > APP_SIZE:
        sys.exit("firmware is %d bytes, the slot holds %d" % (len(app), APP_SIZE))
    sp, pc = struct.unpack_from("<II", app, VTOR_OFFSET)
    slot = FLASH_BASE + APP_OFFSET
    if not 0x20000000 < sp <= 0x20042000 or not slot + VTOR_OFFSET + 8 <= pc < slot + len(app):
        sys.exit("vector table is not at offset 0x%x of the firmware binary" % VTOR_OFFSET)
    payload = app[HEADER_SIZE:]
    return MAGIC + struct.pack("<III", 1, len(payload), zlib.crc32(payload)) + payload


def make_uf2(data, address):
    data += b"\xff" * (-len(data) % 256)
    blocks = len(data) // 256
    out = b""
    for i in range(blocks):
        block = struct.pack("<IIIIIIII", UF2_MAGIC_START0, UF2_MAGIC_START1, UF2_FLAG_FAMILY_ID,
                            address + i * 256, 256, i, blocks, UF2_FAMILY_RP2040)
        block += data[i * 256:(i + 1) * 256]
        block += b"\x00" * (512 - 4 - len(block)) + struct.pack("<I", UF2_MAGIC_END)
        out += block
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", help="firmware binary (jetkvm-dc.bin)")
    parser.add_argument("upd", help="update image to write")
    parser.add_argument("--boot", help="first stage binary (jetkvm-dc-boot.bin)")
    parser.add_argument("--uf2", help="uf2 to write, needs --boot")
    args = parser.parse_args()

    with open(args.app, "rb") as f:
        upd = make_upd(f.read())
    with open(args.upd, "wb") as f:
        f.write(upd)
    print("%s: %d bytes, crc32 %08x" % (args.upd, len(upd), zlib.crc32(upd)))

    if args.uf2:
        if not args.boot:
            sys.exit("--uf2 needs --boot")
        with open(args.boot, "rb") as f:
            boot = f.read()
        if len(boot) > BOOT_SIZE:
            sys.exit("first stage is %d bytes, it has %d" % (len(boot), BOOT_SIZE))
        uf2 = make_uf2(boot + b"\xff" * (BOOT_SIZE - len(boot)) + upd, FLASH_BASE)
        with open(args.uf2, "wb") as f:
            f.write(uf2)
        print("%s: %d bytes (first stage %d of %d bytes)" % (args.uf2, len(uf2), len(boot), BOOT_SIZE))


if __name__ == "__main__":
    main()
