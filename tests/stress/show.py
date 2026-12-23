#!/usr/bin/env python3
"""What windows.py has a terminal on the host show.

busy changes the whole window faster than any screen draws, to see how many
pictures a second get through. flash turns the window from black to white and
back on every key, to time a key from the press to the picture.
"""

import os
import signal
import sys
import termios
import time
import tty


def fill(colour):
    os.write(1, b"\033[?25l\033[48;2;%d;%d;%dm\033[2J" % (colour, colour, colour))


def busy():
    count = 0
    while True:
        count += 1
        os.write(1, b"\033[H\033[4%dm" % (count % 7 + 1) + (b"picture %d " % count) * 60)
        time.sleep(0.004)


def flash():
    tty.setraw(0, termios.TCSANOW)
    keys = 0
    # A window that opens may get its size after the first paint, which leaves
    # the rest of it, or stripes of it, unpainted.
    signal.signal(signal.SIGWINCH, lambda *_: fill(255 if keys % 2 else 0))
    fill(0)
    os.write(1, b"\033]2;0 keys\a")
    while os.read(0, 1):
        keys += 1
        fill(255 if keys % 2 else 0)
        os.write(1, b"\033]2;%d keys\a" % keys)


{"busy": busy, "flash": flash}[sys.argv[1]]()
