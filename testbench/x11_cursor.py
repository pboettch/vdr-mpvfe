#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Moves the pointer into the window under it on an X server (Xvfb), gives that
window the input focus (there is no window manager), waits, and prints how
many visible pixels the current cursor has: 0 when the player hid it.

Usage: x11_cursor.py <seconds to wait>   (DISPLAY set; needs libX11, libXfixes)
"""

import ctypes
import ctypes.util
import sys
import time


class CursorImage(ctypes.Structure):
    _fields_ = [("x", ctypes.c_short), ("y", ctypes.c_short),
                ("width", ctypes.c_ushort), ("height", ctypes.c_ushort),
                ("xhot", ctypes.c_ushort), ("yhot", ctypes.c_ushort),
                ("cursor_serial", ctypes.c_ulong),
                ("pixels", ctypes.POINTER(ctypes.c_ulong)),
                ("atom", ctypes.c_ulong), ("name", ctypes.c_char_p)]


def main():
    wait = float(sys.argv[1]) if len(sys.argv) > 1 else 2.5
    x11 = ctypes.CDLL(ctypes.util.find_library("X11"))
    xfixes = ctypes.CDLL(ctypes.util.find_library("Xfixes"))
    ulong, c_int, ptr = ctypes.c_ulong, ctypes.c_int, ctypes.POINTER
    x11.XOpenDisplay.restype = ctypes.c_void_p
    x11.XDefaultRootWindow.restype = ulong
    x11.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
    x11.XWarpPointer.argtypes = ([ctypes.c_void_p, ulong, ulong] + [c_int] * 2 +
                                 [ctypes.c_uint] * 2 + [c_int] * 2)
    x11.XQueryPointer.argtypes = ([ctypes.c_void_p, ulong, ptr(ulong), ptr(ulong)] +
                                  [ptr(c_int)] * 4 + [ptr(ctypes.c_uint)])
    x11.XSetInputFocus.argtypes = [ctypes.c_void_p, ulong, c_int, ulong]
    x11.XFlush.argtypes = [ctypes.c_void_p]
    xfixes.XFixesGetCursorImage.restype = ptr(CursorImage)
    xfixes.XFixesGetCursorImage.argtypes = [ctypes.c_void_p]

    d = x11.XOpenDisplay(None)
    if not d:
        sys.exit("cannot open display")
    root = x11.XDefaultRootWindow(d)
    for i in range(5):  # a few moves, as a user would
        x11.XWarpPointer(d, 0, root, 0, 0, 0, 0, 300 + 10 * i, 200)
        x11.XFlush(d)
        time.sleep(0.05)
    # mpv hides the cursor only in a window that has the focus
    rr, child, mask = ulong(), ulong(), ctypes.c_uint()
    xy = [c_int() for _ in range(4)]
    x11.XQueryPointer(d, root, ctypes.byref(rr), ctypes.byref(child),
                      *[ctypes.byref(v) for v in xy], ctypes.byref(mask))
    if child.value:
        x11.XSetInputFocus(d, child.value, 1, 0)  # RevertToPointerRoot, CurrentTime
    x11.XFlush(d)
    time.sleep(wait)
    im = xfixes.XFixesGetCursorImage(d).contents
    visible = sum(1 for i in range(im.width * im.height) if (im.pixels[i] >> 24) & 0xff)
    print("window 0x%x cursor %dx%d visible pixels %d" % (child.value, im.width, im.height,
                                                         visible))


if __name__ == "__main__":
    main()
