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
sys.path.insert(0, TOOLS)
import check_image
import check_ramfuncs
MKUPD = [sys.executable, os.path.join(TOOLS, "mkupd.py")]
SEND = [sys.executable, os.path.join(TOOLS, "upd_send.py")]
APP_OFFSET = 0x8000
MARK_OFFSET = 0x81000
STAGE_OFFSET = 0x82000


def make_app(version=b"1.2.3", desc=True, full=None):
    """A firmware binary as the linker script makes it: header without size and crc,
    what the firmware says about itself, filled up to the vector table"""
    body = struct.pack("<II", 0x20042000, 0x100081f7) + bytes((i * 5 + (i >> 7)) & 0xff for i in range(30000))
    head = b"JKDC" + struct.pack("<III", 1, 0, 0)
    if desc:
        head += struct.pack("<III16sI", 0x31584344, 1, 0x10008231, version, 256 + len(body))
        if full:
            head += struct.pack("<32s", full)       # not in every image
    return bytearray(head + b"\xff" * (256 - len(head)) + body)


def uf2_blocks(uf2):
    """Checks the blocks, returns (ok, {flash offset: page})"""
    good = len(uf2) % 512 == 0
    pages = {}
    for i in range(0, len(uf2), 512):
        m0, m1, flags, addr, n, no, total, family = struct.unpack_from("<IIIIIIII", uf2, i)
        good = good and (m0, m1, flags, n, family) == (0x0A324655, 0x9E5D5157, 0x2000, 256, 0xE48BFF56)
        good = good and no == i // 512 and total == len(uf2) // 512
        good = good and struct.unpack_from("<I", uf2, i + 508)[0] == 0x0AB16F30
        pages[addr - 0x10000000] = uf2[i + 32:i + 32 + 256]
    return good, pages


def hand_flash(flash, pages):
    """What the boot ROM does with the .uf2: erases every 4 KB sector that gets a block"""
    for sector in {offset & ~0xfff for offset in pages}:
        flash[sector:sector + 4096] = b"\xff" * 4096
    for offset, page in pages.items():
        flash[offset:offset + 256] = page


LISTING = """
20000100 <install>:
20000100:\tb510      \tpush\t{r4, lr}
20000102:\tf000 f805 \tbl\t20000110 <helper>
20000106:\tf000 f80b \tbl\t20000120 <flash_range_erase>
2000010a:\tbd10      \tpop\t{r4, pc}
2000010c:\t10008000 \t.word\t0x10008000

20000110 <helper>:
20000110:\t4770      \tbx\tlr

20000120 <flash_range_erase>:
20000120:\t4798      \tblx\tr3
20000122:\t4770      \tbx\tlr

20000130 <calls_pointer>:
20000130:\t4b01      \tldr\tr3, [pc, #4]
20000132:\t681b      \tldr\tr3, [r3, #0]
20000134:\t4798      \tblx\tr3
20000136:\t4770      \tbx\tlr

20000140 <jumps_pointer>:
20000140:\t4718      \tbx\tr3

20000150 <calls_flash>:
20000150:\tf000 f805 \tbl\t10009000 <in_flash>
20000154:\t4770      \tbx\tlr

20000160 <reads_flash>:
20000160:\t4770      \tbx\tlr
20000164:\t1000a000 \t.word\t0x1000a000

10009000 <in_flash>:
10009000:\t4770      \tbx\tlr
"""
SYMBOLS = """
10008000 g       .upd_header\t00000000 __flash_binary_start
10013a30 g       .flash_end\t00000000 __flash_binary_end
"""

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

    app = make_app()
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

    good, pages = uf2_blocks(open(path("fw.uf2"), "rb").read())
    check(good, "blocks of the .uf2")
    # A board as an interrupted update left it: settings, marker, staged image
    flash = bytearray(os.urandom(2 * 1024 * 1024))
    settings = bytes(flash[0x80000:0x81000])
    behind = bytes(flash[STAGE_OFFSET + 4096:])
    hand_flash(flash, pages)
    check(flash[:len(boot)] == boot and flash[APP_OFFSET:APP_OFFSET + len(upd)] == upd,
          ".uf2 holds the first stage at 0 and the update image at 0x8000")
    check(flash[0x80000:0x81000] == settings and not any(0x80000 <= offset < 0x81000 for offset in pages),
          ".uf2 leaves the stored settings alone")
    check(all(b == 0xff for b in flash[MARK_OFFSET:MARK_OFFSET + 4096]), "hand flash erases the install marker")
    check(all(b == 0xff for b in flash[STAGE_OFFSET:STAGE_OFFSET + 4096]) and flash[STAGE_OFFSET + 4096:] == behind,
          "hand flash erases the header of a staged image and nothing behind it")

    with open(path("stock.bin"), "wb") as f:
        f.write(bytes(app[256:]))
    check(run(MKUPD + [path("stock.bin"), path("x.upd")]).returncode != 0, "mkupd.py refuses a binary without header")
    with open(path("other.bin"), "wb") as f:
        f.write(make_app(desc=False))
    r = run(MKUPD + [path("other.bin"), path("x.upd")])
    check(r.returncode != 0 and "keeps" in r.stderr,
          "mkupd.py refuses a binary for the slot that does not declare the start-up that keeps the power pin")
    with open(path("cut.bin"), "wb") as f:
        f.write(app[:20000])
    r = run(MKUPD + [path("cut.bin"), path("x.upd")])
    check(r.returncode != 0 and "cut off" in r.stderr, "mkupd.py refuses a binary that is shorter than it was linked")
    with open(path("big.bin"), "wb") as f:
        f.write(app + b"\x00" * (480 * 1024))
    check(run(MKUPD + [path("big.bin"), path("x.upd")]).returncode != 0, "mkupd.py refuses a firmware that does not fit")
    with open(path("bigboot.bin"), "wb") as f:
        f.write(b"\x00" * 0x8001)
    check(run(MKUPD + [path("app.bin"), path("x.upd"), "--boot", path("bigboot.bin"), "--uf2", path("x.uf2")]).returncode != 0,
          "mkupd.py refuses a first stage that does not fit")

    # upd_send.py against the update code
    r = run(SEND + ["--sim", "%s --flash-out %s" % (sim, path("flash.bin")), path("fw.upd")])
    check(r.returncode == 0 and "running: EXTVER;jetkvm-dc;1.2.3" in r.stdout,
          "update goes through, the version in the image is reported")
    # Two builds of the same base version. The simulated board runs the stock version first.
    dev = b"0.2.0-dev202601020000"
    with open(path("dev.bin"), "wb") as f:
        f.write(make_app(b"0.2.0-dev", full=dev))
    r = run(MKUPD + [path("dev.bin"), path("dev.upd")])
    check(r.returncode == 0 and "version 0.2.0-dev202601020000," in r.stdout, "mkupd.py names the full version")
    r = run(SEND + ["--sim", sim, path("dev.upd")])
    check(r.returncode == 0 and "running: EXTVER;jetkvm-dc;0.2.0-dev202601020000" in r.stdout,
          "a build is checked by its full version")
    r = run(SEND + ["--sim", "%s --report-version 0.2.0-dev202601010000" % sim, path("dev.upd")])
    check(r.returncode != 0, "another build of the same base version after UPD_APPLY is a failure")
    # Nothing compares versions: a board that runs the later build takes the earlier one
    with open(path("early.bin"), "wb") as f:
        f.write(make_app(b"0.2.0-dev", full=b"0.2.0-dev202601010000"))
    check(run(MKUPD + [path("early.bin"), path("early.upd")]).returncode == 0, "mkupd.py makes the earlier build")
    for name, before, after in (("early.upd", "0.2.0-dev202601020000", "0.2.0-dev202601010000"),
                                ("dev.upd", "0.2.0-dev202601010000", "0.2.0-dev202601020000"),
                                ("dev.upd", "0.2.0-dev202601020000", "0.2.0-dev202601020000")):
        r = run(SEND + ["--sim", "%s --version %s" % (sim, before), path(name)])
        check(r.returncode == 0 and "running: EXTVER;jetkvm-dc;%s\n" % after in r.stdout,
              "%s installs over %s" % (after, before))

    # The reports of the simulated firmware, as a KVM asks for them
    r = subprocess.run([sim], input="\nSTAT_INFO\n", capture_output=True, text=True)
    check("STAT;INFO;1;5;600;8;90;30;5000\n" in r.stdout, "the simulated firmware answers STAT_INFO")

    r = run(SEND + ["--sim", "%s --report-version 0.2.0" % sim, path("fw.upd")])
    check(r.returncode != 0 and "reports 'EXTVER;jetkvm-dc;0.2.0'" in r.stderr,
          "the version from before after UPD_APPLY is a failure")
    r = run(SEND + ["--sim", "%s --report-version '1.2.3;x'" % sim, path("fw.upd")])
    check(r.returncode != 0, "a malformed EXTVER line after UPD_APPLY is a failure")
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

    # check_ramfuncs.py on a made-up listing
    errors, seen, indirect = check_ramfuncs.analyse(LISTING, SYMBOLS, "install")
    check(not errors and seen == {"install", "helper", "flash_range_erase"} and indirect == 1,
          "check_ramfuncs.py: calls in RAM, a ROM call in a listed SDK function, the slot address")
    errors, _, _ = check_ramfuncs.analyse(LISTING, SYMBOLS, "calls_pointer")
    check(len(errors) == 1 and "register" in errors[0], "check_ramfuncs.py refuses a call through a function pointer")
    errors, _, _ = check_ramfuncs.analyse(LISTING, SYMBOLS, "jumps_pointer")
    check(len(errors) == 1 and "register" in errors[0], "check_ramfuncs.py refuses a jump through a register")
    errors, _, _ = check_ramfuncs.analyse(LISTING, SYMBOLS, "calls_flash")
    check(len(errors) == 1 and "in flash" in errors[0], "check_ramfuncs.py refuses a call into flash")
    errors, _, _ = check_ramfuncs.analyse(LISTING, SYMBOLS, "reads_flash")
    check(len(errors) == 1 and "refers" in errors[0], "check_ramfuncs.py refuses an address in the firmware's flash")

    # check_image.py
    good = """
10008000 g       .upd_header\t00000000 __flash_binary_start
10008000 g       .flash_end\t00007630 __flash_binary_end
10008230 l     F .text\t00000068 pwr_keep_early_resets
10010000 l     O .text\t00000004 __pre_init_pwr_keep_early_resets
""".replace("10008000 g       .flash_end\t00007630", "%08x g       .flash_end\t00000000" % (0x10008000 + len(app)))
    check(check_image.check(good, bytes(app[:256])) == [], "check_image.py accepts the start-up it expects")
    sdk = good + "10010004 l     O .text\t00000004 __pre_init_runtime_init_early_resets\n"
    check(len(check_image.check(sdk, bytes(app[:256]))) == 1, "check_image.py refuses a build that runs the early resets of the SDK")
    check(len(check_image.check(good.replace("__pre_init_pwr_keep", "__pre_init_other"), bytes(app[:256]))) == 1,
          "check_image.py refuses a build without the start-up function")
    check(len(check_image.check(good.replace("10008230 l", "10008330 l"), bytes(app[:256]))) == 1,
          "check_image.py refuses a declaration that names another function")
    check(len(check_image.check(good, bytes(make_app(desc=False)[:256]))) >= 1, "check_image.py refuses an image without declaration")


if __name__ == "__main__":
    main()
