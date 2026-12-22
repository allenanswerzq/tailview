#!/usr/bin/env python3
"""Logs every byte typed into this terminal, for tailview's stress test.

Runs in a terminal window on the host. The terminal goes into raw mode, so
no key does anything here: Ctrl+C, Ctrl+D and Enter are bytes like the
rest. Each read goes to the log as a line, the time and the bytes in hex,
and the window shows the last of them, so the picture changes with every
key that arrives.
"""

import os
import sys
import termios
import time
import tty


def shown(data):
    return "".join(c if " " <= c <= "~" else "." for c in data.decode("latin-1"))[-60:]


def main():
    log = sys.argv[1]
    fd = sys.stdin.fileno()
    saved = termios.tcgetattr(fd)
    tty.setraw(fd)
    total = 0
    recent = ""
    try:
        with open(log, "a", buffering=1) as out:
            out.write(f"{time.time():.3f} start {os.getpid()}\n")
            while True:
                data = os.read(fd, 4096)
                if not data:
                    break
                total += len(data)
                out.write(f"{time.time():.3f} {data.hex()}\n")
                recent = (recent + shown(data))[-60:]
                os.write(1, f"\r\x1b[2Ktailview stress sink  {total} bytes  {recent}".encode())
    finally:
        termios.tcsetattr(fd, termios.TCSADRAIN, saved)


if __name__ == "__main__":
    main()

