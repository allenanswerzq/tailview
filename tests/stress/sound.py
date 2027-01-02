#!/usr/bin/env python3
"""Plays a tone on a Tailview host and checks what comes out of the speaker of
the computer that watches it.

Both are on this computer, on two agent displays (see README.md), and each has
a PipeWire of its own with a speaker that makes no sound, so nothing is heard
and nothing on this computer's own desktop changes. The viewer is the real
window, opened and driven with keys. It checks that:

- the host's sound turns to Tailview while someone watches, and back after
- the tone comes out of the viewer's speaker at its pitch, without breaks
- Caps+M gives the sound back to the host, and takes it again
- the viewer lets its speaker rest while nothing plays, and plays again after
- it never plays into a Tailview speaker of its own computer, as one that is
  watched itself has
- the sound still comes after either PipeWire started over
"""

import argparse
import array
import json
import math
import os
import re
import signal
import subprocess
import sys
import tempfile
import time
import wave
from pathlib import Path

import wlinput

ROOT = Path(__file__).resolve().parents[2]
PORT = 7461
RATE = 48000
TONE = 440
LEVEL = 0.35


class Desk:
    """A PipeWire of its own, as a desktop runs it, with one speaker."""

    def __init__(self, folder):
        self.folder = folder
        run = folder / "run"
        for made in (run, folder / "state", folder / "config"):
            made.mkdir(parents=True)
        run.chmod(0o700)
        self.env = dict(os.environ, XDG_RUNTIME_DIR=str(run), PIPEWIRE_RUNTIME_DIR=str(run),
                        XDG_STATE_HOME=str(folder / "state"), XDG_CONFIG_HOME=str(folder / "config"))
        for name in ("DISPLAY", "WAYLAND_DISPLAY", "PULSE_SERVER"):
            self.env.pop(name, None)
        self.started = []
        bus = self.start("dbus-daemon", "--session", "--nofork", "--print-address", stdout=subprocess.PIPE, text=True)
        self.env["DBUS_SESSION_BUS_ADDRESS"] = bus.stdout.readline().strip()
        self.start_sound()

    def start(self, *command, stdout=None, log=None, **more):
        log = open(self.folder / f"{log or command[0]}.log", "a")
        process = subprocess.Popen(command, env=self.env, stdin=subprocess.DEVNULL, stdout=stdout or log, stderr=log, **more)
        self.started.append(process)
        return process

    def start_sound(self):
        self.sound = [self.start("pipewire")]
        time.sleep(0.5)
        # Its policy alone: the real speakers aren't this one's to open.
        self.sound.append(self.start("wireplumber", "-p", "policy"))
        time.sleep(1)
        self.add_speaker("speaker", 1000)
        self.run("pw-metadata", "0", "default.configured.audio.sink", '{"name":"speaker"}')

    def restart_sound(self):
        for process in reversed(self.sound):
            process.terminate()
            process.wait(5)
        self.start_sound()

    def add_speaker(self, name, priority):
        self.run("pw-cli", "create-node", "adapter",
                 "{ factory.name=support.null-audio-sink node.name=%s node.description=%s media.class=Audio/Sink "
                 "object.linger=true audio.position=[FL FR] priority.session=%d }" % (name, name, priority))

    def run(self, *command):
        return subprocess.run(command, env=self.env, capture_output=True, text=True, timeout=10).stdout

    def speaker(self):
        """The one the desktop plays to, by name."""
        found = re.search(r"key:'default\.audio\.sink' value:'(\{.*?\})'", self.run("pw-metadata", "0"))
        return json.loads(found[1])["name"] if found else ""

    def objects(self):
        try:
            return json.loads(self.run("pw-dump"))
        except json.JSONDecodeError:
            return []

    def player(self):
        """How the viewer's stream is, and the speaker it plays to."""
        objects = {entry["id"]: entry for entry in self.objects()}
        name = lambda entry: entry.get("info", {}).get("props", {}).get("node.name")
        node = next((entry for entry in objects.values() if name(entry) == "tailview-viewer"), None)
        if not node:
            return None, None
        to = {name(objects[entry["info"]["input-node-id"]]) for entry in objects.values()
              if entry["type"].endswith("Link") and entry["info"]["output-node-id"] == node["id"]}
        return node["info"]["state"], ", ".join(sorted(to)) or None

    def stop(self):
        for process in reversed(self.started):
            if process.poll() is None:
                process.send_signal(signal.SIGINT if process.args[0].startswith("pw-") else signal.SIGTERM)
                try:
                    process.wait(5)
                except subprocess.TimeoutExpired:
                    process.kill()


def write_tone(path, seconds):
    samples = array.array("h")
    for i in range(RATE):
        value = round(32767 * LEVEL * math.sin(2 * math.pi * TONE * i / RATE))
        samples += array.array("h", (value, value))
    with wave.open(str(path), "wb") as out:
        out.setnchannels(2)
        out.setsampwidth(2)
        out.setframerate(RATE)
        for _ in range(seconds):
            out.writeframes(samples.tobytes())


def read_left(path):
    with wave.open(str(path)) as file:
        return array.array("h", file.readframes(file.getnframes()))[::2]


def measure(samples):
    """Level, pitch, and where the wave isn't a pure one any more, in ms."""
    if len(samples) < RATE:
        return 0, 0, []
    level = math.sqrt(2 * sum(value * value for value in samples) / len(samples)) / 32768
    ups = [i for i in range(1, len(samples)) if samples[i - 1] < 0 <= samples[i]]
    pitch = (len(ups) - 1) * RATE / (ups[-1] - ups[0]) if len(ups) > 1 else 0
    # Of a pure tone, each sample follows from the two before. The pitch is
    # off by up to 0.5 % as the viewer keeps up with the host's clock, which
    # this allows for.
    turn = 2 * math.cos(2 * math.pi * TONE / RATE)
    breaks, last = [], -RATE
    for i in range(1, len(samples) - 1):
        if abs(samples[i + 1] - turn * samples[i] + samples[i - 1]) > 150:
            if i - last > RATE / 50:
                breaks.append(round(i * 1000 / RATE))
            last = i
    return level, pitch, breaks


def wait_for(what, seconds=15):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        value = what()
        if value:
            return value
        time.sleep(0.1)
    return None


def usage(pid):
    """Seconds of processor time so far, and MB of memory that are its own."""
    fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    memory = Path(f"/proc/{pid}/smaps_rollup").read_text()
    return ((int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK"),
            int(re.search(r"^Pss:\s+(\d+)", memory, re.M)[1]) / 1024)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host-display", required=True, help="the agent display to share, like wayland-agent-003")
    parser.add_argument("--display", required=True, help="the agent display for the viewer")
    parser.add_argument("--seconds", type=int, default=30, help="how long to listen for breaks")
    parser.add_argument("--host", default=str(ROOT / "build" / "tailview"), help="the tailview that shares")
    parser.add_argument("--viewer", default=str(ROOT / "build" / "tailview"), help="the tailview that watches")
    parser.add_argument("--keep", type=Path, help="where to leave the recordings and logs")
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
    runtime = os.environ["XDG_RUNTIME_DIR"]
    display = lambda name: name if name.startswith("/") else f"{runtime}/{name}"
    failed = []

    def check(what, good, saw=""):
        print(f"{'ok  ' if good else 'FAIL'}  {what}{f': {saw}' if saw != '' else ''}", flush=True)
        if not good:
            failed.append(what)
        return good

    with tempfile.TemporaryDirectory(prefix="tailview-sound-") as made:
        folder = args.keep or Path(made)
        folder.mkdir(parents=True, exist_ok=True)
        write_tone(folder / "tone.wav", 600)
        there, here = Desk(folder / "there"), Desk(folder / "here")

        def record(name, seconds):
            """What the viewer's speaker plays."""
            path = folder / f"{name}.wav"
            recorder = here.start("pw-record", "--target", "speaker", "-P", "{ stream.capture.sink=true }",
                                  "--rate", str(RATE), "--channels", "2", "--format", "s16", str(path))
            time.sleep(seconds)
            recorder.send_signal(signal.SIGINT)
            recorder.wait(5)
            return read_left(path)[RATE // 5:]

        def play():
            return there.start("pw-play", str(folder / "tone.wav"))

        try:
            there.env["WAYLAND_DISPLAY"] = display(args.host_display)
            # Without the devices it would type with.
            host = there.start("unshare", "-r", "-m", "sh", "-c", 'mount --bind /dev/null /dev/uinput; exec "$@"', "sh",
                               args.host, "host", "--port", str(PORT), "--address", "127.0.0.1", "--allow-local",
                               # First in the viewer's list, before this tailnet's own.
                               "--name", "0-soundhost", log="host")
            hosts = folder / "here" / "config" / "tailview"
            hosts.mkdir(parents=True)
            (hosts / "hosts.conf").write_text(f"[hosts]\n1\\url=http://127.0.0.1:{PORT}\nsize=1\n")
            tone = play()
            time.sleep(2)
            check("the host plays to its own speaker at first", there.speaker() == "speaker", there.speaker())

            here.env["WAYLAND_DISPLAY"] = display(args.display)
            viewer = here.start(args.viewer, log="viewer")
            keys = wlinput.Display(display(args.display))

            def watch():
                # The list takes a moment to show the host. The host gets none
                # of these keys, having no devices to type them with.
                for _ in range(10):
                    time.sleep(1.5)
                    keys.tap("Enter")
                    if wait_for(lambda: there.speaker() == "tailview", 1):
                        break

            watch()
            if not check("the host's sound turns to Tailview", there.speaker() == "tailview", there.speaker()):
                sys.exit(1)
            check("the viewer's desktop keeps its speaker", here.speaker() == "speaker", here.speaker())
            check("the viewer plays", wait_for(lambda: here.player()[0] == "running"), here.player())

            time.sleep(1)
            before = [usage(viewer.pid)[0], usage(host.pid)[0]]
            level, pitch, breaks = measure(record("listen", args.seconds))
            spent = [(usage(pid)[0] - was) / args.seconds * 100 for pid, was in zip((viewer.pid, host.pid), before)]
            check("the tone comes at its pitch", abs(pitch - TONE) < 3, f"{pitch:.1f} Hz")
            check("and as loud", abs(level - LEVEL) < 0.03, f"{level:.2f}")
            check("and whole", not breaks, f"{len(breaks)} breaks in {args.seconds} s {breaks[:20]}")
            print(f"      processor: viewer {spent[0]:.1f} %, host {spent[1]:.1f} % of one core; "
                  f"memory: viewer {usage(viewer.pid)[1]:.0f} MB, host {usage(host.pid)[1]:.0f} MB")

            here.add_speaker("tailview", 2000)
            here.run("pw-metadata", "0", "default.configured.audio.sink", '{"name":"tailview"}')
            wait_for(lambda: here.speaker() == "tailview")
            time.sleep(1)
            check("watched itself, the viewer still plays to the real speaker", here.player()[1] == "speaker", here.player())
            here.run("pw-metadata", "0", "default.configured.audio.sink", '{"name":"speaker"}')

            tone.terminate()
            check("the viewer rests while nothing plays",
                  wait_for(lambda: here.player()[0] not in (None, "running"), 20), here.player())
            tone = play()
            check("and plays again after", wait_for(lambda: here.player()[0] == "running", 5), here.player())
            time.sleep(1)
            level, pitch, breaks = measure(record("again", 4))
            check("whole, too", abs(pitch - TONE) < 3 and not breaks, f"{pitch:.1f} Hz, {len(breaks)} breaks")

            keys.chord("CapsLock", "m")
            check("Caps+M gives the sound back to the host", wait_for(lambda: there.speaker() == "speaker"), there.speaker())
            subprocess.run(["grim", "-s", "1", "-t", "jpeg", str(folder / "toast.jpg")],
                           env=dict(os.environ, WAYLAND_DISPLAY=display(args.display)), check=False)
            check("and nothing plays here", here.player()[0] != "running", here.player())
            time.sleep(1)
            keys.chord("CapsLock", "m")
            check("and takes it again", wait_for(lambda: there.speaker() == "tailview"), there.speaker())
            check("to play here", wait_for(lambda: here.player()[0] == "running"), here.player())

            tone.terminate()
            there.restart_sound()
            tone = play()
            check("the host's sound turns to Tailview after its PipeWire started over",
                  wait_for(lambda: there.speaker() == "tailview", 20), there.speaker())
            time.sleep(2)
            level, pitch, breaks = measure(record("restarted", 4))
            check("and comes", abs(pitch - TONE) < 3, f"{pitch:.1f} Hz, {len(breaks)} breaks")

            here.restart_sound()
            check("the viewer plays again after its own did",
                  wait_for(lambda: here.player() == ("running", "speaker"), 20), here.player())
            time.sleep(1)
            level, pitch, breaks = measure(record("restarted-here", 4))
            check("and the tone comes out", abs(pitch - TONE) < 3, f"{pitch:.1f} Hz, {len(breaks)} breaks")

            keys.chord("CapsLock", "q")
            check("the host has its speaker back once no one watches",
                  wait_for(lambda: there.speaker() == "speaker", 6), there.speaker())
            kept = re.search(r"key:'default\.configured\.audio\.sink' value:'(.*?)'", there.run("pw-metadata", "0"))
            check("as it was picked", bool(kept) and json.loads(kept[1])["name"] == "speaker", kept and kept[1])
            watch()
            check("the sound comes on watching again", there.speaker() == "tailview", there.speaker())
            viewer.kill()
            began = time.monotonic()
            back = wait_for(lambda: there.speaker() == "speaker", 60)
            check("a viewer that dies gives it back, too", back, f"after {time.monotonic() - began:.0f} s")
        finally:
            here.stop()
            there.stop()
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
