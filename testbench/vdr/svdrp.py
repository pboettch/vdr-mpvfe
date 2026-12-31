#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Send SVDRP commands to VDR and print the replies.

    svdrp.py [--host H] [--port P] "PLAY 1 0:00:30" "LSTR" ...
"""
import argparse
import socket


def command(cmds, host="127.0.0.1", port=6419):
    """Runs the commands in one connection; returns [(code, [lines])]."""
    s = socket.create_connection((host, port), 10)
    f = s.makefile("rwb")

    def reply():
        lines = []
        while True:
            l = f.readline().decode("utf-8", "replace").rstrip("\r\n")
            if not l:
                raise ConnectionError("SVDRP connection closed")
            lines.append(l[4:])
            if l[3:4] != "-":
                return int(l[:3]), lines

    reply()  # greeting
    out = []
    for c in cmds:
        f.write((c + "\r\n").encode())
        f.flush()
        out.append(reply())
    f.write(b"QUIT\r\n")
    f.flush()
    s.close()
    return out


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=6419)
    ap.add_argument("cmd", nargs="+")
    a = ap.parse_args()
    for code, lines in command(a.cmd, a.host, a.port):
        for l in lines:
            print(code, l)
