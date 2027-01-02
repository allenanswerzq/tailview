#!/usr/bin/env python3
"""Copies things on a Tailview host and on the computer that watches it, and
checks what can be pasted on the other.

Both are on this computer. Agent displays don't let programs at the clipboard
unless they have the keys, so each side gets a Hyprland of its own, nested in
an agent display (see README.md), and with it a clipboard of its own: this
computer's is never touched. The viewer is the real window, opened and driven
with keys; wl-copy and wl-paste copy and paste.

With --old one of the two is a Tailview from before it shared the clipboard:
then they have to get along, and nothing may travel.
"""

import argparse
import os
import random
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

import agent
import wlinput

ROOT = Path(__file__).resolve().parents[2]
PORT = 7461
TEXT = "text/plain;charset=utf-8"
SECRET = "x-kde-passwordManagerHint"
CONFIG = """hl.config({
  xwayland = { enabled = false },
  animations = { enabled = false },
  misc = { disable_hyprland_logo = true, disable_splash_rendering = true },
  ecosystem = { no_update_news = true, no_donation_nag = true },
})
"""
# A session bus that starts nothing by itself.
BUS = """<busconfig>
  <type>session</type>
  <listen>unix:dir=%s</listen>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
"""


class Desk:
    """A desktop with a clipboard of its own."""

    def __init__(self, folder, display, hyprland):
        self.folder = folder
        for made in (folder / "state", folder / "config", folder / "bin"):
            made.mkdir(parents=True)
        # Sockets have to have short names, and Hyprland's are long as it is.
        self.run_folder = Path(tempfile.mkdtemp(prefix="tvc-", dir="/tmp"))
        # The viewer lists no computer but the one that is added to it.
        tailscale = folder / "bin" / "tailscale"
        tailscale.write_text("#!/bin/sh\nexit 1\n")
        tailscale.chmod(0o755)
        self.env = dict(os.environ, XDG_RUNTIME_DIR=str(self.run_folder), XDG_STATE_HOME=str(folder / "state"),
                        XDG_CONFIG_HOME=str(folder / "config"), PATH=f"{folder}/bin:{os.environ['PATH']}")
        for name in ("DISPLAY", "HYPRLAND_INSTANCE_SIGNATURE", "DBUS_SESSION_BUS_ADDRESS"):
            self.env.pop(name, None)
        self.started = []
        try:
            self.begin(display, hyprland)
        except BaseException:
            self.stop()
            raise

    def begin(self, display, hyprland):
        folder = self.folder
        (folder / "bus.conf").write_text(BUS % self.run_folder)
        bus = self.start("dbus-daemon", f"--config-file={folder}/bus.conf", "--nofork", "--print-address",
                         stdout=subprocess.PIPE, text=True)
        self.env["DBUS_SESSION_BUS_ADDRESS"] = bus.stdout.readline().strip()
        (folder / "hyprland.lua").write_text(CONFIG)
        self.env["WAYLAND_DISPLAY"] = display
        self.env |= {"HYPRLAND_NO_SD_VARS": "1", "HYPRLAND_NO_SD_NOTIFY": "1", "HYPRLAND_NO_SD_TARGET": "1"}
        self.start(hyprland, "--config", str(folder / "hyprland.lua"), log="hyprland")
        socket = wait_for(lambda: next(self.run_folder.glob("wayland-[0-9]"), None))
        control = wait_for(lambda: next(self.run_folder.glob("hypr/*/.socket.sock"), None))
        if not socket or not control:
            sys.exit(f"no Hyprland came up in {display}; see {folder}/hyprland.log")
        self.display = str(socket)
        self.env["WAYLAND_DISPLAY"] = socket.name
        self.env["HYPRLAND_INSTANCE_SIGNATURE"] = control.parent.name
        self.hypr = object.__new__(agent.Hyprland)
        self.hypr.folder, self.hypr.lua = str(control.parent), True
        wait_for(lambda: self.hypr.json("monitors"))
        # Counts what is put on the clipboard, by whomever.
        self.changes_file = folder / "changes"
        self.changes_file.touch()
        self.start("wl-paste", "--watch", "sh", "-c", 'echo >> "$0"', str(self.changes_file), log="watch")
        time.sleep(0.5)

    def start(self, *command, stdout=None, log=None, **more):
        log = open(self.folder / f"{log or command[0]}.log", "a")
        process = subprocess.Popen(command, env=self.env, stdin=subprocess.DEVNULL, stdout=stdout or log, stderr=log, **more)
        self.started.append(process)
        return process

    def changes(self):
        return self.changes_file.stat().st_size

    def copy(self, data, *options):
        """wl-copy stays until something else is copied."""
        log = open(self.folder / "copy.log", "a")
        subprocess.run(["wl-copy", *options], input=data if isinstance(data, bytes) else data.encode(), env=self.env,
                       stdout=log, stderr=log, timeout=20)

    def paste(self, kind=TEXT):
        try:
            out = subprocess.run(["wl-paste", "--no-newline", "--type", kind], env=self.env, capture_output=True, timeout=10)
        except subprocess.TimeoutExpired:
            return b"(stuck)"
        return out.stdout if out.returncode == 0 else None

    def types(self):
        out = subprocess.run(["wl-paste", "--list-types"], env=self.env, capture_output=True, text=True, timeout=10)
        return out.stdout.split("\n")[:-1] if out.returncode == 0 else []

    def has(self, data, kind=TEXT, seconds=10):
        data = data if isinstance(data, bytes) else data.encode()
        return bool(wait_for(lambda: self.paste(kind) == data, seconds))

    def close_windows(self):
        for window in self.hypr.json("clients"):
            self.hypr.dispatch(f'hl.dsp.window.close({{ window = "address:{window["address"]}" }})', "")

    def keepers(self):
        """The programs that keep a copy once its window is closed."""
        found = []
        for path in Path("/proc").glob("[0-9]*"):
            try:
                if (path / "comm").read_text().strip() == "tailview-clipbo" \
                        and f"XDG_RUNTIME_DIR={self.run_folder}".encode() in (path / "environ").read_bytes().split(b"\0"):
                    found.append(int(path.name))
            except OSError:
                pass
        return found

    def stop(self):
        for pid in self.keepers():
            os.kill(pid, signal.SIGTERM)
        for process in reversed(self.started):
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(5)
                except subprocess.TimeoutExpired:
                    process.kill()
        shutil.rmtree(self.run_folder, ignore_errors=True)


def wait_for(what, seconds=15):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        value = what()
        if value:
            return value
        time.sleep(0.05)
    return None


def png(width, height, seed):
    """A picture that hardly packs, as big as a screenshot."""
    noise = random.Random(seed)
    rows = b"".join(b"\0" + noise.randbytes(width * 3) for _ in range(height))
    chunk = lambda kind, data: struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows, 1)) + chunk(b"IEND", b""))


def memory(pid):
    """MB that are its own."""
    return int(re.search(r"^Pss:\s+(\d+)", Path(f"/proc/{pid}/smaps_rollup").read_text(), re.M)[1]) / 1024


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host-display", required=True, help="the agent display for the host, like wayland-agent-003")
    parser.add_argument("--display", required=True, help="the agent display for the viewer")
    parser.add_argument("--host", default=str(ROOT / "build" / "tailview"), help="the tailview that shares")
    parser.add_argument("--viewer", default=str(ROOT / "build" / "tailview"), help="the tailview that watches")
    parser.add_argument("--hyprland", default="Hyprland", help="the Hyprland to nest")
    parser.add_argument("--old", action="store_true", help="one of the two doesn't share its clipboard")
    parser.add_argument("--keep", type=Path, help="where to leave the logs")
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
    runtime = os.environ["XDG_RUNTIME_DIR"]
    outside = lambda name: name if name.startswith("/") else f"{runtime}/{name}"
    failed = []

    def check(what, good, saw=""):
        print(f"{'ok  ' if good else 'FAIL'}  {what}{f': {saw}' if saw != '' else ''}", flush=True)
        if not good:
            failed.append(what)
        return good

    with tempfile.TemporaryDirectory(prefix="tv-clip-") as made:
        folder = args.keep or Path(made)
        folder.mkdir(parents=True, exist_ok=True)
        desks = []

        def start_host():
            # Without the devices it would type with.
            return there.start("unshare", "-r", "-m", "sh", "-c", 'mount --bind /dev/null /dev/uinput; exec "$@"', "sh",
                               args.host, "host", "--port", str(PORT), "--address", "127.0.0.1", "--allow-local",
                               "--no-sound", "--name", "clipboardhost", log="host")

        def sessions():
            return (there.folder / "host.log").read_text().count("Connection connected")

        def watch():
            viewer = here.start(args.viewer, log="viewer")
            before = sessions()
            keys = wlinput.Display(here.display)
            # The list takes a moment to show the host.
            for _ in range(10):
                time.sleep(1.5)
                keys.tap("Enter")
                if wait_for(lambda: sessions() > before, 2):
                    break
            keys.close()
            return viewer

        try:
            there = Desk(folder / "there", outside(args.host_display), args.hyprland)
            desks.append(there)
            here = Desk(folder / "here", outside(args.display), args.hyprland)
            desks.append(here)
            host = start_host()
            hosts = folder / "here" / "config" / "tailview"
            hosts.mkdir(parents=True)
            (hosts / "hosts.conf").write_text(f"[hosts]\n1\\url=http://127.0.0.1:{PORT}\nsize=1\n")
            here.copy("copied here before")
            time.sleep(1)
            there.copy("copied there before")
            viewer = watch()
            if not check("the viewer watches", sessions() > 0):
                sys.exit(1)

            if args.old:
                time.sleep(3)
                here.copy("stays here")
                time.sleep(2)
                check("nothing goes there", there.paste() == b"copied there before", there.paste())
                there.copy("stays there")
                time.sleep(2)
                check("nothing comes here", here.paste() == b"stays here", here.paste())
                check("both still run", viewer.poll() is None and host.poll() is None)
                check("in the same session", sessions() == 1, sessions())
                return

            # What is on the viewer's clipboard as it starts counts as new.
            check("what was copied here before is there", there.has("copied here before"), there.paste())
            for name, source, target in (("here", here, there), ("there", there, here)):
                print(f"      copied {name}", flush=True)
                text = f"from {name}: naïve 你好 🎉\n\ttabbed\n"
                began = time.monotonic()
                source.copy(text)
                check("text comes as it is", target.has(text), f"after {(time.monotonic() - began) * 1000:.0f} ms")
                check("for old programs, too", "UTF8_STRING" in target.types() and target.paste("text/plain") == text.encode())
                source.copy("<b>bold</b>", "--type", "text/html")
                check("HTML comes", target.has("<b>bold</b>", "text/html"))
                picture = png(3456, 2160, name)
                began = time.monotonic()
                source.copy(picture, "--type", "image/png")
                check(f"a picture of {len(picture) >> 20} MB comes", target.has(picture, "image/png", 30),
                      f"after {time.monotonic() - began:.1f} s")
                big = png(4000, 3000, name)
                source.copy(big, "--type", "image/png")
                time.sleep(2)
                check(f"one of {len(big) >> 20} MB doesn't", target.paste("image/png") == picture)
                source.copy("copy\nfile:///etc/hosts", "--type", "x-special/gnome-copied-files")
                time.sleep(1)
                check("nor do files", target.paste("image/png") == picture, target.types())

                before = target.changes(), source.changes()
                for i in range(30):
                    source.copy(f"{name} number {i}")
                check("of many copies the last one stays", target.has(f"{name} number 29"), target.paste())
                time.sleep(1)
                check("there as here", source.paste() == f"{name} number 29".encode(), source.paste())
                changes = target.changes() - before[0], source.changes() - before[1]
                check("none of them goes around", changes[0] <= 30 and changes[1] == 30, changes)
                before = target.changes()
                source.copy(f"{name} number 29")
                time.sleep(1)
                check("the same again is no news", target.changes() == before, target.changes() - before)

                source.copy("hunter2", "--sensitive")
                check("a password comes", target.has("hunter2"), target.paste())
                check("as one", target.paste(SECRET) == b"secret", target.types())
                subprocess.run(["wl-copy", "--clear"], env=source.env, timeout=10)
                check("and goes when it is cleared", wait_for(lambda: target.types() == [], 5) is not None, target.types())
                source.copy("after the password")
                check("the next copy comes", target.has("after the password"))
                subprocess.run(["wl-copy", "--clear"], env=source.env, timeout=10)
                time.sleep(1)
                check("which stays when that one is cleared", target.paste() == b"after the password", target.types())

            print("      two windows", flush=True)
            second = watch()
            there.copy("for both windows")
            check("text comes", here.has("for both windows"))
            before = here.changes(), there.changes()
            here.copy("from both windows")
            check("text goes", there.has("from both windows"))
            there.copy("once more")
            check("and comes", here.has("once more"))
            time.sleep(1)
            changes = here.changes() - before[0], there.changes() - before[1]
            check("once each", changes == (2, 2), changes)

            print("      the host starts over", flush=True)
            before = sessions()
            host.terminate()
            host.wait(10)
            there.copy("copied while it was gone")
            host = start_host()
            check("both windows come back", wait_for(lambda: sessions() >= before + 2, 40), sessions() - before)
            check("what was copied meanwhile comes", here.has("copied while it was gone", seconds=20), here.paste())

            print("      the windows close", flush=True)
            picture = png(1000, 1000, "kept")
            there.copy(picture, "--type", "image/png")
            check("a picture comes", here.has(picture, "image/png"))
            here.close_windows()
            check("both are gone", wait_for(lambda: viewer.poll() is not None and second.poll() is not None),
                  (viewer.poll(), second.poll()))
            check("the picture can still be pasted", here.has(picture, "image/png"), here.types())
            keepers = here.keepers()
            check("one program keeps it", len(keepers) == 1,
                  ", ".join(f"{memory(pid):.1f} MB" for pid in keepers))
            viewer = watch()
            time.sleep(2)
            check("it isn't taken for another one", there.has(picture, "image/png") and here.has(picture, "image/png"))
            here.copy("something else")
            check("that program ends with the next copy", wait_for(lambda: not here.keepers(), 5), here.keepers())
            check("which goes there", there.has("something else"))
            there.copy("hunter3", "--sensitive")
            check("a password comes", here.has("hunter3"))
            here.close_windows()
            viewer.wait(15)
            time.sleep(0.5)
            check("and goes with the window", here.paste() is None and not here.keepers(), here.types())
            check("but not there", there.paste() == b"hunter3", there.types())
            check("the host still runs", host.poll() is None)
            print(f"      the host's memory: {memory(host.pid):.0f} MB")
        finally:
            for desk in reversed(desks):
                desk.stop()
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
