#!/usr/bin/env python3
"""Loses packets between a Tailview host and viewers on this computer, in
bursts, and checks that the picture is back soon after each.

Everything runs in a network of its own that only this script's processes are
in, so nothing else on the computer notices. The host shares an agent display
(see README.md) with a window on it that never holds still, and each
"tailview" given watches it at the same time, over the same bad link: give an
older one as well to see what it did differently. The bursts are random but
the same for the same --seed: a fifth to nine tenths of a second with a third
to all of the packets lost, then a while with only a few lost, as Wi-Fi does.

A viewer passes when no picture stayed lost for longer than --patience, it
never had to start over, and pictures still came at the end.
"""

import argparse
import json
import os
import random
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# WebRTC doesn't look for a way through the loopback address, so the network
# has another one of its own for the pictures.
HOST = "127.0.0.1"
MEDIA = "10.99.0.1"
PORT = 7461

# Fills a terminal with colored letters, all of them new each time.
NOISE = r"""
import os, random, sys, time
while True:
    columns, rows = os.get_terminal_size()
    line = lambda: "".join(f"\033[38;5;{random.randrange(256)}m{random.choice('abcdefghijklmnop#@%&')}" for _ in range(columns))
    sys.stdout.write("\033[H" + "\r\n".join(line() for _ in range(rows - 1)))
    sys.stdout.flush()
    time.sleep(0.03)
"""


def link(settings):
    subprocess.run(["tc", "qdisc", "replace", "dev", "lo", "root", "netem", *settings.split()], check=True)


class Viewer:
    """One tailview, watching without a window, and what it said."""

    def __init__(self, tailview, seconds, folder):
        self.name = tailview
        self.lines = []
        self.started = time.monotonic()
        environment = dict(os.environ, XDG_STATE_HOME=str(folder))
        self.process = subprocess.Popen(
            [tailview, "probe", f"http://{HOST}:{PORT}", "-s", str(seconds)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=environment)
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        for line in self.process.stderr:
            self.lines.append((time.monotonic() - self.started, line.rstrip()))

    def streaming(self):
        return any("Now Streaming" in line for _, line in self.lines)

    def report(self, patience, verbose):
        output, _ = self.process.communicate(timeout=60)
        self.reader.join(5)
        ended = time.monotonic() - self.started
        result = json.loads(output)
        lost, since, overs = [], None, 0
        for at, line in self.lines:
            if verbose:
                print(f"    {at:6.1f}s  {line}")
            if match := re.search(r"Link (\w+) \(", line):
                if match[1] == "pictureLost":
                    since = since if since is not None else at
                elif since is not None:
                    lost.append(at - since)
                    since = None
            if "Starting over" in line:
                overs += 1
        stuck = since is not None
        if stuck:
            lost.append(ended - since)
        longest = max(lost, default=0)
        good = longest <= patience and not overs and not stuck and result.get("decoded", 0) > 0
        print(f"{'ok  ' if good else 'FAIL'}  {self.name}: {result.get('decoded')} pictures at {result.get('fps')} a second, "
              f"{result.get('packets')} packets, {result.get('nacked')} asked for again, {result.get('lost')} lost for good, "
              f"{result.get('keyframeRequests')} keyframes asked for; the picture was lost {len(lost)} times, "
              f"for {longest:.1f} s at the longest{', and still was at the end' if stuck else ''}; "
              f"started over {overs} times")
        return good


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("viewers", nargs="*", default=[str(ROOT / "build" / "tailview")], help="the tailviews to watch with")
    parser.add_argument("--host", default=str(ROOT / "build" / "tailview"), help="the tailview that shares the display")
    parser.add_argument("--display", required=True, help="the agent display to share, like wayland-agent-003")
    parser.add_argument("--hyprland", required=True, help="that display's HYPRLAND_INSTANCE_SIGNATURE")
    parser.add_argument("--bursts", type=int, default=20)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--patience", type=float, default=2, help="how many seconds a picture may stay lost")
    parser.add_argument("--verbose", action="store_true", help="also what each viewer logged")
    args = parser.parse_args()
    if os.environ.get("TAILVIEW_LOSS_INSIDE") != "1":
        # Again, with a network of its own, and without the devices the host
        # would type with.
        os.execvpe("unshare", ["unshare", "-r", "-n", "-m", "sh", "-c",
                               'mount --bind /dev/null /dev/uinput; exec "$@"', "sh", sys.executable, *sys.argv],
                   dict(os.environ, TAILVIEW_LOSS_INSIDE="1"))

    for command in ("link set lo up", "link add tailviewloss type dummy", f"addr add {MEDIA}/24 dev tailviewloss",
                    "link set tailviewloss up"):
        subprocess.run(["ip", *command.split()], check=True)
    link("delay 3ms")

    chance = random.Random(args.seed)
    bursts = [(chance.uniform(0.2, 0.9), chance.choice([100, chance.uniform(30, 95)]), chance.uniform(2, 4))
              for _ in range(args.bursts)]
    seconds = int(sum(lossy + fine for lossy, _, fine in bursts)) + 8
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
    started = []
    with tempfile.TemporaryDirectory(prefix="tailview-loss-") as folder:
        folder = Path(folder)
        environment = dict(os.environ, WAYLAND_DISPLAY=args.display, HYPRLAND_INSTANCE_SIGNATURE=args.hyprland,
                           XDG_STATE_HOME=str(folder / "host"), XDG_CONFIG_HOME=str(folder / "config"))
        environment.pop("DISPLAY", None)
        try:
            (folder / "noise.py").write_text(NOISE)
            started.append(subprocess.Popen(
                ["alacritty", "-o", 'window.startup_mode="Fullscreen"', "-e", sys.executable, str(folder / "noise.py")],
                env=environment, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
            log = open(folder / "host.txt", "w")
            started.append(subprocess.Popen(
                [args.host, "host", "--port", str(PORT), "--address", HOST, "--allow-local", "--name", "losshost"],
                env=environment, stdout=log, stderr=log))
            time.sleep(2)
            viewers = [Viewer(tailview, seconds, folder / f"viewer{i}") for i, tailview in enumerate(args.viewers)]
            started += [viewer.process for viewer in viewers]
            for _ in range(100):
                if all(viewer.streaming() for viewer in viewers):
                    break
                time.sleep(0.1)
            else:
                print((folder / "host.txt").read_text())
                for viewer in viewers:
                    print(viewer.name, *viewer.lines, sep="\n  ")
                sys.exit("A viewer got no picture to begin with.")
            for lossy, share, fine in bursts:
                link(f"delay 3ms loss {share:.0f}%")
                time.sleep(lossy)
                link("delay 3ms 1ms loss 0.5%")
                time.sleep(fine)
            link("delay 3ms")
            passed = [viewer.report(args.patience, args.verbose) for viewer in viewers]
        finally:
            for process in started:
                if process.poll() is None:
                    process.terminate()
            for process in started:
                try:
                    process.wait(5)
                except subprocess.TimeoutExpired:
                    process.kill()
    sys.exit(0 if all(passed) else 1)


if __name__ == "__main__":
    main()
