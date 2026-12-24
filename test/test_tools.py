#!/usr/bin/env python3
"""Tests of tools/mkupd.py and tools/upd_send.py against the host build of the update code.
usage: test_tools.py <dir with upd_sim>"""

import os
import struct
import subprocess
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.join(HERE, "..", "tools")
MKUPD = [sys.executable, os.path.join(TOOLS, "mkupd.py")]
SEND = [sys.executable, os.path.join(TOOLS, "upd_send.py")]
APP_OFFSET = 0x8000
STAGE_OFFSET = 0x82000

failures = 0


def check(cond, what):
    global failures
    if not cond:
        failures += 1
    print("%s %s" % ("ok  " if cond else "FAIL", what))


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True)


def main():
    sim = os.path.join(os.path.abspath(sys.argv[1]), "upd_sim")
    with tempfile.TemporaryDirectory() as tmp:
        run_tests(sim, lambda name: os.path.join(tmp, name))
    print("%d failed" % failures)
    sys.exit(1 if failures else 0)


def run_tests(sim, path):

    # A firmware binary as the linker script makes it: header without size and crc,
    # filled up to the vector table
    app = bytearray(b"JKDC" + struct.pack("<III", 1, 0, 0) + b"\xff" * 240)
    app += struct.pack("<II", 0x20042000, 0x100081f7)
    app += bytes((i * 5 + (i >> 7)) & 0xff for i in range(30000))
    boot = bytes(range(256)) * 20
    with open(path("app.bin"), "wb") as f:
        f.write(app)
    with open(path("boot.bin"), "wb") as f:
        f.write(boot)

    # mkupd.py
    r = run(MKUPD + [path("app.bin"), path("fw.upd"), "--boot", path("boot.bin"), "--uf2", path("fw.uf2")])
    check(r.returncode == 0, "mkupd.py runs")
    upd = open(path("fw.upd"), "rb").read()
    magic, version, size, crc = struct.unpack_from("<4sIII", upd)
    check(magic == b"JKDC" and version == 1 and size == len(upd) - 16 and crc == zlib.crc32(upd[16:]),
          "header of the .upd")
    check(upd[16:] == bytes(app[16:]), "payload of the .upd is the firmware binary")

    uf2 = open(path("fw.uf2"), "rb").read()
    flash = bytearray(b"\xff" * (2 * 1024 * 1024))
    good = len(uf2) % 512 == 0
    for i in range(0, len(uf2), 512):
        m0, m1, flags, addr, n, no, total, family = struct.unpack_from("<IIIIIIII", uf2, i)
        good = good and (m0, m1, flags, n, family) == (0x0A324655, 0x9E5D5157, 0x2000, 256, 0xE48BFF56)
        good = good and no == i // 512 and total == len(uf2) // 512
        good = good and struct.unpack_from("<I", uf2, i + 508)[0] == 0x0AB16F30
        flash[addr - 0x10000000:addr - 0x10000000 + 256] = uf2[i + 32:i + 32 + 256]
    check(good, "blocks of the .uf2")
    check(flash[:len(boot)] == boot and flash[APP_OFFSET:APP_OFFSET + len(upd)] == upd,
          ".uf2 holds the first stage at 0 and the update image at 0x8000")
    check(all(b == 0xff for b in flash[0x80000:]), ".uf2 does not write the settings or anything behind them")

    with open(path("stock.bin"), "wb") as f:
        f.write(bytes(app[256:]))
    check(run(MKUPD + [path("stock.bin"), path("x.upd")]).returncode != 0, "mkupd.py refuses a binary without header")
    with open(path("big.bin"), "wb") as f:
        f.write(app + b"\x00" * (480 * 1024))
    check(run(MKUPD + [path("big.bin"), path("x.upd")]).returncode != 0, "mkupd.py refuses a firmware that does not fit")
    with open(path("bigboot.bin"), "wb") as f:
        f.write(b"\x00" * 0x8001)
    check(run(MKUPD + [path("app.bin"), path("x.upd"), "--boot", path("bigboot.bin"), "--uf2", path("x.uf2")]).returncode != 0,
          "mkupd.py refuses a first stage that does not fit")

    # upd_send.py against the update code
    r = run(SEND + ["--sim", "%s --version 9.9.9 --flash-out %s" % (sim, path("flash.bin")), path("fw.upd")])
    check(r.returncode == 0 and "running: EXTVER;jetkvm-dc;9.9.9" in r.stdout, "update goes through, new version is reported")
    flash = open(path("flash.bin"), "rb").read()
    check(flash[APP_OFFSET:APP_OFFSET + len(upd)] == upd, "firmware slot holds the image")
    check(flash[STAGE_OFFSET:STAGE_OFFSET + len(upd)] == upd, "staging area holds the image")

    r = run(SEND + ["--sim", "%s --flash-out %s" % (sim, path("flash.bin")), "--no-apply", path("fw.upd")])
    flash = open(path("flash.bin"), "rb").read()
    check(r.returncode == 0 and all(b == 0xff for b in flash[:0x82000]), "without UPD_APPLY nothing is installed")

    r = run(SEND + ["--sim", "%s --drop-reply 40 --flash-out %s" % (sim, path("flash.bin")), "--timeout", "0.3", path("fw.upd")])
    flash = open(path("flash.bin"), "rb").read()
    check(r.returncode == 0 and flash[APP_OFFSET:APP_OFFSET + len(upd)] == upd, "a lost reply is repeated")

    r = run(SEND + ["--sim", "%s --drop-reply 40,1000 --flash-out %s" % (sim, path("flash.bin")), "--timeout", "0.3", path("fw.upd")])
    flash = open(path("flash.bin"), "rb").read()
    check(r.returncode != 0 and "UPD_DATA" in r.stderr and all(b == 0xff for b in flash[:0x82000]),
          "replies stop: failure after the retries, nothing installed")

    bad = bytearray(upd)
    bad[12] ^= 1
    with open(path("bad.upd"), "wb") as f:
        f.write(bad)
    r = run(SEND + ["--sim", sim, path("bad.upd")])
    check(r.returncode != 0 and "UPD;ERR;image" in r.stderr, "a damaged image is refused")
    r = run(SEND + ["--sim", sim, path("stock.bin")])
    check(r.returncode != 0 and "UPD;ERR;image" in r.stderr, "a file that is no update image is refused")

    r = run(SEND + ["--sim", "sleep 2", "--timeout", "0.3", path("fw.upd")])
    check(r.returncode != 0 and "cannot be updated" in r.stderr, "no answer to UPD_INFO: not offered")


if __name__ == "__main__":
    main()
