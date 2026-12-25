#!/usr/bin/env python3
"""Sends an update image to the DC power extension, as the KVM does.

  upd_send.py --port /dev/ttyS3 jetkvm-dc-0.2.0-dev202601020000.upd
  upd_send.py --sim test/build/upd_sim jetkvm-dc-0.2.0-dev202601020000.upd
                                                (host build of the update code)
"""

import argparse
import atexit
import base64
import os
import select
import shlex
import subprocess
import sys
import termios
import time
import zlib

RETRIES = 3
VERSION_TIMEOUT = 30.0
DESC_VERSION = 0x1c     # version in the image, 16 characters
FULL_VERSION = 0x30     # in full, 32 characters (0xff in images without it)


def version_of(image):
    field = image[FULL_VERSION:FULL_VERSION + 32]
    if len(field) < 32 or field[0] in (0x00, 0xff):
        field = image[DESC_VERSION:DESC_VERSION + 16]
    return field.split(b"\0")[0].decode(errors="replace")


class Link:
    def __init__(self, rfd, wfd):
        self.rfd = rfd
        self.wfd = wfd
        self.buf = b""

    def send(self, line):
        # An empty line first, as the KVM does for every command
        os.write(self.wfd, b"\n" + line.encode() + b"\n")

    def read_line(self, deadline):
        """Next line or None when the time is over"""
        while b"\n" not in self.buf:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self.rfd], [], [], left)[0]:
                return None
            data = os.read(self.rfd, 4096)
            if not data:
                return None
            self.buf += data
        line, self.buf = self.buf.split(b"\n", 1)
        return line.decode(errors="replace")

    def reply(self, prefix, timeout):
        """Next line that starts with prefix, readings and other lines are skipped"""
        deadline = time.monotonic() + timeout
        while True:
            line = self.read_line(deadline)
            if line is None or line.startswith(prefix):
                return line


def open_port(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0                                                    # iflag: raw
    attrs[1] = 0                                                    # oflag: raw
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL         # 8N1, no flow control
    attrs[3] = 0                                                    # lflag: raw
    attrs[4] = attrs[5] = termios.B115200
    attrs[6][termios.VMIN] = 1
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    termios.tcflush(fd, termios.TCIFLUSH)
    return Link(fd, fd)


def command(link, line, timeout):
    """Sends a command, again after a timeout. Returns the reply or None."""
    for _ in range(1 + RETRIES):
        link.send(line)
        reply = link.reply("UPD;", timeout)
        if reply is not None:
            return reply
    return None


def fail(link, text):
    link.send("UPD_ABORT")
    sys.exit("update failed: " + text)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("image", help="update image (.upd)")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--port", help="serial port of the extension")
    group.add_argument("--sim", help="command that stands in for the extension on stdin and stdout")
    parser.add_argument("--no-apply", action="store_true", help="stop after the image is verified")
    parser.add_argument("--timeout", type=float, default=2.0, help="seconds to wait for a reply (default 2)")
    args = parser.parse_args()

    with open(args.image, "rb") as f:
        image = f.read()
    expected = version_of(image)

    sim = None
    if args.port:
        link = open_port(args.port)
    else:
        sim = subprocess.Popen(shlex.split(args.sim), stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
        atexit.register(sim.stdin.close)
        link = Link(sim.stdout.fileno(), sim.stdin.fileno())

    link.send("UPD_INFO")
    info = link.reply("UPD;INFO;", args.timeout)
    if info is None:
        sys.exit("no answer to UPD_INFO: this firmware cannot be updated over the UART")
    fields = info.split(";")
    if len(fields) != 6 or fields[2] != "1":
        sys.exit("unknown protocol: " + info)
    max_size, chunk = int(fields[3]), int(fields[4])
    print("extension: max image %d bytes, %d bytes per line, state %s" % (max_size, chunk, fields[5]))
    if len(image) > max_size:
        sys.exit("image is %d bytes, the extension takes %d" % (len(image), max_size))

    reply = command(link, "UPD_BEGIN;%d;%08x" % (len(image), zlib.crc32(image)), args.timeout)
    if reply != "UPD;OK;0":
        fail(link, "UPD_BEGIN: %s" % reply)

    start = time.monotonic()
    offset = 0
    while offset < len(image):
        data = image[offset:offset + chunk]
        reply = command(link, "UPD_DATA;%d;%s" % (offset, base64.b64encode(data).decode()), args.timeout)
        if reply != "UPD;OK;%d" % (offset + len(data)):
            fail(link, "UPD_DATA at %d: %s" % (offset, reply))
        offset += len(data)
    print("sent %d bytes in %.1f s" % (len(image), time.monotonic() - start))

    reply = command(link, "UPD_END", args.timeout)
    if reply != "UPD;OK;VERIFIED":
        fail(link, "UPD_END: %s" % reply)
    print("verified")

    if not args.no_apply:
        link.send("UPD_APPLY")
        reply = link.reply("UPD;", args.timeout)
        if reply != "UPD;OK;APPLYING":
            fail(link, "UPD_APPLY: %s" % reply)
        # Nothing is sent until the new firmware reports itself. Success is a well-formed
        # line with the version of the image that was sent, nothing else.
        version = link.reply("EXTVER;", VERSION_TIMEOUT)
        if version is None:
            sys.exit("update failed: no EXTVER line within %d s" % VERSION_TIMEOUT)
        fields = version.split(";")
        if len(fields) != 3 or fields[2] != expected:
            sys.exit("update failed: the extension reports '%s', the image is version %s" % (version, expected))
        print("running: " + version)


if __name__ == "__main__":
    main()
