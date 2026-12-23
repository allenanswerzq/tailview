#!/usr/bin/env python3
"""Uses Tailview the way a restless person would, and checks it keeps up.

Starts a viewer on an agent display of this computer, has it make a screen
of its own on the host, and opens two terminals on that screen that log
every byte they get (sink.py). Then, for as long as asked, it types, bursts,
holds and mashes keys, presses shortcuts in any order, moves, clicks, drags
and scrolls, takes the focus away mid-press, opens and closes the desktop's
menus, toggles Tailview's own chords, and disconnects and comes back. Every
so often it stops and checks: the viewer still shows the host, no key is
held down there, a typed marker arrives whole, the picture moves, and the
pointer lands where it points.

README.md has what it never presses and what it writes.
"""

import argparse
import collections
import hashlib
import json
import math
import os
import queue
import random
import re
import signal
import statistics
import string
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import wlinput  # noqa: E402

REMOTE_DIR = "/tmp/tvstress"
HARNESS = "tvstress-"
CHORD = ("ControlLeft", "AltLeft", "ShiftLeft")  # Tailview's own, with Q, Z, F or S

# How often each thing happens, against the others.
WEIGHTS = {
    "type_text": 16, "burst": 5, "mash": 4, "nav_keys": 9, "hold_repeat": 4, "chord": 9,
    "pointer_move": 7, "click": 7, "drag": 4, "scroll": 6, "mod_pointer": 3,
    "focus_away": 3, "hold_focus_away": 4,
    "menu": 3, "super_tab": 2, "super_as_ctrl": 3, "caps_nav": 4,
    "tailview_stats": 2, "tailview_capture": 2, "tailview_fullscreen": 2, "tailview_disconnect": 1,
    "pause": 3,
}

LETTERS = string.ascii_lowercase
TEXT = string.ascii_letters + string.digits + string.punctuation + "     "
NAV = ["Up", "Down", "Left", "Right", "Home", "End", "PageUp", "PageDown", "Tab", "Backspace", "Delete",
       "Escape", "Enter", "Insert"] + [f"F{n}" for n in range(1, 13)]
CHORD_KEYS = list(LETTERS) + list("0123456789") + ["Up", "Down", "Left", "Right", "Home", "End", "PageUp",
                                                   "PageDown", "Tab", "Backspace", "Delete", "Minus", "Equal",
                                                   "Comma", "Period", "Slash", "BracketLeft", "BracketRight"]
# With Super held, these reach the host as they are (Kanata hands Super to
# Hyprland for them): menus that open, take arrows, and close on Escape.
SUPER_MENUS = [("MetaLeft", "Space"), ("MetaLeft", "AltLeft", "Space"), ("MetaLeft", "Semicolon")]
# Super with these becomes Ctrl with them, for apps; they never pass the
# host's bind check as Super chords unless nothing is bound there.
SUPER_AS_CTRL = list("acdefnoprstvwxyz") + list("1234569") + ["0"]
# What Caps Lock held does under Kanata's hyper layer: arrows, pages, delete.
CAPS_KEYS = list("hjkluiopd")
# Keys that take over the terminal, paste what is on the clipboard, or have an
# input method take the letters after them for a character's number (U).
TERMINAL_TAKEOVERS = {("ControlLeft", "ShiftLeft", k) for k in ("Space", "f", "b", "n", "o", "v", "c", "u")} | {
    ("ShiftLeft", "Insert")}

# Hyprland's key names, where they differ from ours.
HYPR_NAMES = {
    "Enter": {"return", "kp_enter"}, "Escape": {"escape"}, "Backquote": {"grave"}, "Quote": {"apostrophe"},
    "BracketLeft": {"bracketleft"}, "BracketRight": {"bracketright"}, "PageUp": {"prior", "page_up"},
    "PageDown": {"next", "page_down"}, "ControlLeft": {"control_l"}, "AltLeft": {"alt_l"},
    "ShiftLeft": {"shift_l"}, "MetaLeft": {"super_l"}, "AltRight": {"alt_r"},
}
MOD_BITS = {"ShiftLeft": 1, "ControlLeft": 4, "AltLeft": 8, "MetaLeft": 64}
# Keys typed all day. A plain binding on one of them can only be one that
# looks at the window first (Omarchy's WeChat keys are), or typing would break
# everywhere; plain bindings on other keys (Print, F1) always act.
EVERYDAY = set(LETTERS) | set("0123456789") | {
    "Enter", "Escape", "Tab", "Backspace", "Delete", "Space", "Up", "Down", "Left", "Right", "Home", "End",
    "PageUp", "PageDown", "Minus", "Equal", "BracketLeft", "BracketRight", "Semicolon", "Quote", "Backquote",
    "Backslash", "Comma", "Period", "Slash"}


class Abort(RuntimeError):
    pass


STOP = threading.Event()  # set by Ctrl+C or SIGTERM: finish the action, check once more, clean up


def wait_for(probe, timeout, what, step=0.2):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if STOP.is_set():
            raise Abort(f"stopped while waiting for {what}")
        found = probe()
        if found:
            return found
        time.sleep(step)
    raise Abort(f"gave up waiting for {what} after {timeout} s")


def percentiles(values):
    if not values:
        return None
    ordered = sorted(values)

    def at(p):
        return round(ordered[min(len(ordered) - 1, int(p * (len(ordered) - 1) + 0.5))], 1)
    return {"n": len(ordered), "p50": at(0.5), "p95": at(0.95), "max": round(ordered[-1], 1),
            "mean": round(statistics.fmean(ordered), 1)}


class Agent:
    """The helper on the host, over ssh, one JSON line each way."""

    def __init__(self, ssh, out):
        subprocess.run(["ssh", ssh, f"mkdir -p {REMOTE_DIR}"], check=True, timeout=30)
        for name in ("agent.py", "sink.py", "show.py"):
            with open(HERE / name, "rb") as source:
                subprocess.run(["ssh", ssh, f"cat > {REMOTE_DIR}/{name}"], stdin=source, check=True, timeout=30)
        self.ssh = ssh
        self._err = open(out / "agent.err", "w")
        self._proc = subprocess.Popen(
            ["ssh", "-T", "-o", "ServerAliveInterval=5", "-o", "ServerAliveCountMax=3", ssh,
             f"python3 {REMOTE_DIR}/agent.py"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self._err, text=True, bufsize=1)
        self._replies = queue.Queue()
        self._lock = threading.Lock()
        self._next = 0
        threading.Thread(target=self._read, daemon=True).start()
        self.offset = 0.0
        self.rtt = None
        self.hello = self.call("hello")
        self.sync_clock()

    def _read(self):
        for line in self._proc.stdout:
            try:
                self._replies.put(json.loads(line))
            except ValueError:
                pass
        self._replies.put(None)

    def call(self, op, timeout=20, **args):
        with self._lock:
            self._next += 1
            wanted = self._next
            self._proc.stdin.write(json.dumps(dict(args, op=op, id=wanted)) + "\n")
            self._proc.stdin.flush()
            deadline = time.monotonic() + timeout
            while True:
                left = deadline - time.monotonic()
                if left <= 0:
                    raise Abort(f"the host helper did not answer {op} in {timeout} s")
                try:
                    reply = self._replies.get(timeout=left)
                except queue.Empty:
                    continue
                if reply is None:
                    raise Abort("the host helper exited")
                if reply.get("id") != wanted:
                    continue
                if not reply.get("ok"):
                    raise RuntimeError(f"{op}: {reply.get('error')}")
                return reply.get("result")

    def sync_clock(self, samples=5):
        """The host's clock minus ours, from the fastest of a few round trips."""
        best = None
        for _ in range(samples):
            sent = time.time()
            theirs = self.call("time")
            back = time.time()
            if best is None or back - sent < best[0]:
                best = (back - sent, theirs - (sent + back) / 2)
        self.rtt, self.offset = best
        return best

    def close(self):
        try:
            self._proc.stdin.close()
            self._proc.wait(timeout=5)
        except (OSError, subprocess.TimeoutExpired):
            self._proc.kill()


class Local:
    """The agent display the viewer runs on."""

    def __init__(self, display):
        self.display = display
        self.env = dict(os.environ, WAYLAND_DISPLAY=display)
        monitor = (self.json("monitors") or [None])[0]
        if not monitor:
            raise Abort(f"{display} has no monitor")
        self.width = round(monitor["width"] / monitor["scale"])
        self.height = round(monitor["height"] / monitor["scale"])

    def hyprctl(self, *args):
        return subprocess.run(["hyprctl", *args], env=self.env, capture_output=True, text=True, timeout=10).stdout

    def json(self, what):
        out = self.hyprctl(what, "-j").strip()
        return json.loads(out) if out.startswith(("[", "{")) else None

    def clients(self):
        return self.json("clients") or []

    def client(self, address):
        return next((c for c in self.clients() if c["address"] == address), None)

    def active(self):
        return (self.json("activewindow") or {}).get("address")

    def borrowed(self):
        """Whether a person has borrowed this display; then its keys and clicks are theirs."""
        return any(m.get("borrowed") for m in self.json("monitors") or [])

    def focus(self, address):
        """Gives a window the keys, in Lua or as Hyprland before it wants it said."""
        for dispatch in ([f'hl.dsp.focus({{ window = "address:{address}" }})'], ["focuswindow", "address:" + address]):
            self.hyprctl("dispatch", *dispatch)
            if self.active() == address:
                return
        raise Abort(f"{self.display} didn't give {address} the keys")

    def raise_window(self, address):
        """Brings a window to the front, over a full-screen one too, without giving it the keys."""
        for dispatch in ([f'hl.dsp.window.alter_zorder({{ mode = "top", window = "address:{address}" }})'],
                         ["alterzorder", "top,address:" + address]):
            if self.hyprctl("dispatch", *dispatch).strip() == "ok":
                return
        raise Abort(f"{self.display} didn't bring {address} to the front")

    def shot(self, geometry, kind="ppm", scale=1):
        x, y, w, h = geometry
        return subprocess.run(["grim", "-s", str(scale), "-t", kind, "-g", f"{x},{y} {w}x{h}", "-"],
                              env=self.env, capture_output=True, timeout=10).stdout

    def picture(self, geometry):
        return hashlib.md5(self.shot(geometry)).hexdigest()


class Viewer:
    """The Tailview window under test, on the agent display."""

    def __init__(self, local, binary, out):
        self.local = local
        before = {c["address"] for c in local.clients()}
        env = dict(local.env, QT_LINUX_ACCESSIBILITY_ALWAYS_ON="1", QT_ACCESSIBILITY="1")
        self._log = open(out / "viewer.log", "w")
        self.proc = subprocess.Popen([binary], env=env, stdin=subprocess.DEVNULL, stdout=self._log,
                                     stderr=subprocess.STDOUT, start_new_session=True)
        self.address = wait_for(lambda: next((c["address"] for c in local.clients()
                                              if c["address"] not in before and c.get("class") == "tailview"),
                                             None), 20, "the viewer's window")

    def window(self):
        return self.local.client(self.address)

    def geometry(self):
        window = self.window()
        if not window:
            raise Abort("the viewer's window is gone")
        return (*window["at"], *window["size"])

    def watching(self):
        window = self.window()
        return bool(window) and " \u00b7 " in window.get("title", "")

    def alive(self):
        return self.proc.poll() is None and self.window() is not None

    def items(self):
        """The host list as AT-SPI shows it: host, label and focus of each row."""
        out = subprocess.run(["hypr-ui", "--no-wait-borrow", "snapshot"], env=self.local.env,
                             capture_output=True, text=True, timeout=30).stdout
        lines, inside = [], False
        for line in out.splitlines():
            if line.startswith("window "):
                inside = f"pid={self.proc.pid} " in line + " "
                continue
            if inside:
                lines.append(line)
        if not lines:
            return None
        items, last_label = [], {}
        for i, line in enumerate(lines):
            depth = len(line) - len(line.lstrip())
            text = line.strip()
            label = re.match(r'label (".*") \[@\d+\]', text)
            if label:
                last_label[depth] = json.loads(label.group(1))
                continue
            if text.startswith("filler") and i + 1 < len(lines):
                following = lines[i + 1]
                inner = re.match(r'label (".*") \[@\d+\]', following.strip())
                if inner and len(following) - len(following.lstrip()) > depth and depth in last_label:
                    items.append({"host": last_label[depth], "label": json.loads(inner.group(1)),
                                  "focused": "focused" in text.split()})
        return items

    def stop(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()


class Stream:
    """The bytes one terminal on the host got, each with the host's time."""

    def __init__(self, agent, name):
        self.agent = agent
        self.name = name
        self.offset = 0
        self.data = bytearray()
        self.times = []

    def poll(self):
        reply = self.agent.call("sink_read", name=self.name, offset=self.offset)
        self.offset = reply["offset"]
        for stamp, rest in reply["lines"]:
            if rest.startswith("start"):
                continue
            chunk = bytes.fromhex(rest)
            self.data += chunk
            self.times += [stamp] * len(chunk)


class Stress:
    def __init__(self, args):
        self.args = args
        self.rng = random.Random(args.seed)
        self.out = Path(args.out)
        self.out.mkdir(parents=True, exist_ok=True)
        self.log_file = open(self.out / "events.jsonl", "w", buffering=1)
        self.counts = collections.Counter()
        self.skipped = collections.Counter()
        self.notes = collections.Counter()
        self.errors = []
        self.failures = []
        self.checks = collections.Counter()
        self.input_ms = []
        # Bursts apart: a hundred keys at once take a while however quick
        # each one is.
        self.burst_ms = []
        self.video_ms = []
        self.pointer_err = []
        self.stalls = []
        self.lost = []
        self.expectations = []
        self.reconnects = 0
        self.remappers = None
        self.remapper_restarts = []
        self.capture_flips = 0
        self.fullscreen = False
        self.started = time.time()
        self.stop_requested = False
        self.viewer = None
        self.agent = None
        self.decoy = None
        self.windows = {}
        self.monitor = None
        self.binds = []
        self.paused = 0.0
        self._last_cursor = None
        self._screen = None

    # Records.

    def log(self, kind, **fields):
        fields = dict(t=round(time.time() - self.started, 3), kind=kind, **fields)
        self.log_file.write(json.dumps(fields, default=str) + "\n")
        if kind in ("failure", "setup", "recovered", "persistent", "error", "pause"):
            print(f"[{fields['t']:8.1f}] {kind}: " + json.dumps({k: v for k, v in fields.items()
                                                                  if k not in ("t", "kind")}, default=str)[:300],
                  flush=True)

    def note(self, what, **fields):
        self.notes[what] += 1
        self.log("note", what=what, **fields)

    # Setup.

    def setup(self):
        a = self.args
        self.local = Local(a.display)
        self.input = wlinput.Display(a.display)
        self.log("setup", step="host helper", ssh=a.ssh)
        self.agent = Agent(a.ssh, self.out)
        self.log("setup", step="hello", hello=self.agent.hello, rtt_ms=round(self.agent.rtt * 1000, 1),
                 clock_offset_ms=round(self.agent.offset * 1000, 1))
        self.binds = [b for b in self.agent.call("binds") if not b.get("submap")]
        self.kanata = any(k["device"] == "kanata" for k in self.agent.call("keys"))
        self.remappers = self.agent.call("remappers")
        # Terminals a run that broke off left behind would take the focus from this one's.
        self.agent.call("cleanup")
        self.wait_unlocked(a.wait_unlock)
        self.decoy_log = self.out / "local-decoy.log"
        before = {c["address"] for c in self.local.clients()}
        self.decoy_proc = subprocess.Popen(
            ["alacritty", "--class", HARNESS + "local", "-e", sys.executable, str(HERE / "sink.py"),
             str(self.decoy_log)], env=self.local.env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL, start_new_session=True)
        self.decoy = wait_for(lambda: next((c["address"] for c in self.local.clients()
                                            if c["address"] not in before and c.get("class") == HARNESS + "local"),
                                           None), 15, "the local decoy terminal")
        self.viewer = Viewer(self.local, a.viewer, self.out)
        self.connect(first=True)
        self.streams = {name: Stream(self.agent, name) for name in ("sink", "decoy")}
        for name in ("sink", "decoy"):
            self.windows[name] = self.agent.call("launch_sink", name=name, monitor=self.monitor)
        time.sleep(1.0)
        self.agent.call("focus_window", address=self.windows["sink"]["address"])
        self.log("setup", step="ready", monitor=self.monitor, windows=self.windows, kanata=self.kanata,
                 remappers=self.remappers["pids"])

    def wait_unlocked(self, timeout):
        if self.agent.call("locked") is not True:
            return
        self.log("pause", why="the host is locked; waiting for someone to unlock it", timeout=timeout)
        wait_for(lambda: self.agent.call("locked") is False, timeout, "the host to be unlocked", step=2)
        self.log("setup", step="unlocked")

    def host_monitors(self):
        return {m["name"]: m for m in self.agent.call("state", locked=False)["monitors"]
                if not m["name"].startswith("AGENT-")}

    def connect(self, first=False):
        """Opens the host's screen of its own from the list; insists it is a new screen."""
        before = set(self.host_monitors())
        self.local.focus(self.viewer.address)
        time.sleep(0.3)
        self.open_from_list()
        try:
            self.monitor = wait_for(lambda: next(iter(set(self.host_monitors()) - before), None), 25,
                                    "a new screen on the host")
        except Abort:
            self.input.release_all()
            if self.viewer.watching():
                self.input.chord(*CHORD, "q")
            raise Abort("the viewer did not make a screen of its own on the host; nothing was typed there")
        wait_for(self.viewer.watching, 15, "the viewer to show the host")
        time.sleep(1.5)
        workspace = self.agent.call("empty_workspace", monitor=self.monitor,
                                    mine=[w["address"] for w in self.windows.values()])
        self.log("setup", step="connected", monitor=self.monitor, first=first, workspace=workspace)

    def open_from_list(self):
        host, label = self.args.host, self.args.display_label
        for attempt in range(60):
            items = self.viewer.items()
            if items is None:
                time.sleep(0.5)
                continue
            targets = [i for i, it in enumerate(items) if it["host"] == host and (not label or it["label"] == label)]
            if not targets:
                if attempt % 6 == 5:
                    self.input.tap("r")  # look again
                time.sleep(0.5)
                continue
            focused = next((i for i, it in enumerate(items) if it["focused"]), None)
            if focused is None:
                self.input.tap("Down")
            elif focused == targets[0]:
                self.input.tap("Enter")
                return
            else:
                self.input.tap("Down" if targets[0] > focused else "Up")
            time.sleep(0.2)
        raise Abort(f"{host!r} with {label!r} never showed up in the viewer's list")

    # Guards.

    def blocked(self, keys):
        """True when a chord would do something on the host we must not do."""
        keys = tuple(keys)
        names = set(keys)
        if names >= set(CHORD) and keys[-1] in ("q", "z", "f", "s"):
            return True  # Tailview's own; pressed on purpose elsewhere
        if {"ControlLeft", "AltLeft"} <= names and (keys[-1].startswith("F") and keys[-1][1:].isdigit()
                                                     or keys[-1] in ("Delete", "Backspace")):
            return True  # console switching, closing everything
        if keys in TERMINAL_TAKEOVERS:
            return True
        mods = sum(MOD_BITS.get(k, 0) for k in keys[:-1])
        if not mods and keys[-1] in EVERYDAY:
            return False
        candidates = {mods}
        if mods & 64:
            candidates.add((mods & ~64) | 4)  # Super as the host's Kanata may hand it on: Ctrl
        last = keys[-1]
        wanted = {last.lower()} | HYPR_NAMES.get(last, set())
        code = wlinput.KEYS.get(last)
        for bind in self.binds:
            if bind.get("mouse"):
                continue
            if bind.get("modmask") not in candidates:
                continue
            key = (bind.get("key") or "").lower()
            if key in wanted or (bind.get("keycode") and code is not None and bind["keycode"] == code + 8):
                return True
        return False

    def stream_of(self, focus):
        if focus.get("monitor") != self.monitor:
            return None
        for name, window in self.windows.items():
            if window["address"] == focus.get("address"):
                return name
        return None

    def screen_rect(self):
        monitor = self.host_monitors().get(self.monitor)
        if not monitor:
            return None
        return (monitor["x"], monitor["y"], monitor["width"] / monitor["scale"], monitor["height"] / monitor["scale"])

    def someone_else(self, focus):
        """Whether a person is using the host right now: the shared pointer moving
        off the test screen, or the keys going to a window of theirs elsewhere."""
        cursor = (focus["cursor"]["x"], focus["cursor"]["y"])
        rect = self._screen
        inside = rect and rect[0] <= cursor[0] < rect[0] + rect[2] and rect[1] <= cursor[1] < rect[1] + rect[3]
        moved = self._last_cursor is not None and cursor != self._last_cursor and not inside
        self._last_cursor = cursor
        theirs = (focus.get("monitor") != self.monitor and focus.get("address")
                  and not (focus.get("class") or "").startswith(HARNESS))
        return bool(moved or theirs)

    def yield_to_people(self, seen=False):
        """Waits, sending nothing, until nobody else has used the host for a while."""
        focus = self.agent.call("focus", monitor=self.monitor)
        if not self.someone_else(focus) and not seen:
            return
        self.input.release_all()
        began = time.time()
        self.log("pause", why="someone else is using the host",
                 focus={k: focus.get(k) for k in ("class", "monitor", "cursor")})
        quiet_since, last = time.time(), None
        while time.time() - quiet_since < self.args.quiet:
            if STOP.is_set():
                raise Abort("stopped while someone was using the host")
            if time.time() - began > self.args.wait_people:
                raise Abort(f"someone kept using the host for {self.args.wait_people:.0f} s")
            time.sleep(1)
            focus = self.agent.call("focus", monitor=self.monitor)
            now = (focus["cursor"]["x"], focus["cursor"]["y"], focus.get("address"))
            if now != last:
                quiet_since, last = time.time(), now
        self.paused += time.time() - began
        self._last_cursor = None
        # They may have put the terminals away as well.
        self.rehome()
        self.agent.call("focus_window", address=self.windows["sink"]["address"])
        time.sleep(0.2)
        self.log("resume", paused_s=round(time.time() - began, 1))

    def keys_target(self):
        """Gets the keys to a harness terminal on the test screen; its stream's name, or None."""
        self.wait_while_borrowed()
        if self.local.active() != self.viewer.address:
            self.local.focus(self.viewer.address)
            time.sleep(0.12)
            if self.local.active() != self.viewer.address:
                if self.wait_while_borrowed():
                    return self.keys_target()
                self.note("viewer_unfocusable")
                return None
        focus = self.agent.call("focus", monitor=self.monitor)
        tries = 0
        while focus["layers"] and tries < 3:
            self.note("layer_open", layers=focus["layers"])
            self.input.tap("Escape")
            time.sleep(0.4)
            focus = self.agent.call("focus", monitor=self.monitor)
            tries += 1
        if focus["layers"]:
            self.fail("layer_stuck", layers=focus["layers"])
            return None
        name = self.stream_of(focus)
        if name is None:
            self.note("refocus", had={k: focus.get(k) for k in ("class", "monitor")})
            self.agent.call("focus_window", address=self.windows["sink"]["address"])
            time.sleep(0.25)
            focus = self.agent.call("focus", monitor=self.monitor)
            name = self.stream_of(focus)
            if name is None:
                self.rehome()
                self.agent.call("focus_window", address=self.windows["sink"]["address"])
                time.sleep(0.25)
                name = self.stream_of(self.agent.call("focus", monitor=self.monitor))
        return name

    def rehome(self):
        """Puts the harness terminals back on the test screen, wherever they went."""
        state = self.agent.call("state", locked=False)
        monitor = next((m for m in state["monitors"] if m["name"] == self.monitor), None)
        if not monitor:
            return
        for name, window in self.windows.items():
            client = next((c for c in state["clients"] if c["address"] == window["address"]), None)
            if client is None:
                self.note("harness_window_gone", name=name)
                self.windows[name] = self.agent.call("launch_sink", name=name, monitor=self.monitor)
            elif client["monitor"] != self.monitor or client["workspace"].startswith("special"):
                self.note("rehome", name=name, was=client["monitor"])
                self.agent.call("move_window", address=window["address"],
                                workspace=monitor["workspace_id"] or monitor["workspace"])

    # Expectations: text that must arrive whole at a terminal on the host.

    def expect(self, stream, text, sent, why):
        exp = {"stream": stream, "text": text.encode(), "sent": sent, "start": len(self.streams[stream].data),
               "starts": {name: len(s.data) for name, s in self.streams.items()}, "why": why, "done": False}
        self.expectations.append(exp)
        return exp

    def split(self, exp):
        """When the text's last letter came, if both windows have it between them.

        The pointer takes the focus with it: moved onto the other window while
        the host still types a burst, it takes the rest of the burst there."""
        letters = sorted((stream.times[i], name, i, stream.data[i]) for name, stream in self.streams.items()
                         for i in range(exp["starts"][name], len(stream.data)))
        at = bytes(letter[3] for letter in letters).find(exp["text"])
        return letters[at + len(exp["text"]) - 1][0] if at >= 0 else None

    def resolve(self, final=False):
        for stream in self.streams.values():
            stream.poll()
        now = time.time()
        for exp in self.expectations:
            if exp["done"]:
                continue
            stream = self.streams[exp["stream"]]
            at = stream.data.find(exp["text"], exp["start"])
            last = stream.times[at + len(exp["text"]) - 1] if at >= 0 else self.split(exp)
            if at < 0 and last is not None:
                self.log("split", why=exp["why"], text=exp["text"].decode())
            if last is not None:
                arrived = last - self.agent.offset
                exp.update(done=True, ms=(arrived - exp["sent"]) * 1000)
                (self.burst_ms if exp["why"] == "burst" else self.input_ms).append(exp["ms"])
                if exp["ms"] > self.args.stall_ms:
                    self.stalls.append({"t": round(exp["sent"] - self.started, 2), "ms": round(exp["ms"]),
                                        "why": exp["why"]})
                    self.log("stall", ms=round(exp["ms"]), why=exp["why"], text=exp["text"].decode())
            elif final or now - exp["sent"] > self.args.lost_after:
                got = bytes(stream.data[exp["start"]:exp["start"] + len(exp["text"]) + 40])
                exp.update(done=True, lost=True)
                self.lost.append({"t": round(exp["sent"] - self.started, 2), "why": exp["why"],
                                  "wanted": exp["text"].decode(), "got": got.decode("latin-1")})
                self.log("lost", why=exp["why"], wanted=exp["text"].decode(), got=got.decode("latin-1"))
        self.expectations = [e for e in self.expectations if not e["done"]]

    def landed(self, timeout=5):
        """Waits for what was typed to reach the host. The host types a burst a key
        at a time, so for a moment after one its keys still go down and up."""
        end = time.time() + timeout
        self.resolve()
        while self.expectations and time.time() < end:
            time.sleep(0.05)
            self.resolve()
        return not self.expectations

    # Where the pointer goes.

    def point(self, top_margin=0.08, edge=0.03):
        x, y, w, h = self.geo
        return (x + w * self.rng.uniform(edge, 1 - edge), y + h * self.rng.uniform(top_margin, 1 - edge))

    def move_to(self, px, py):
        # An absolute move puts the pointer there without telling the window
        # under it; a pixel's nudge there and back does, as a mouse would.
        self.input.move_to(px, py, self.local.width, self.local.height)
        self.input.move(1, 0)
        self.input.move(-1, 0)

    def glide(self, px, py, steps=None):
        steps = steps or self.rng.randint(3, 14)
        sx, sy = getattr(self, "_pointer", (px, py))
        for i in range(1, steps + 1):
            self.move_to(sx + (px - sx) * i / steps, sy + (py - sy) * i / steps)
            time.sleep(self.rng.uniform(0.004, 0.02))
        self._pointer = (px, py)

    def refresh_geometry(self):
        self.geo = self.viewer.geometry()
        self._screen = self.screen_rect()

    # The things a person does.

    def a_type_text(self):
        stream = self.keys_target()
        if not stream:
            return {"skipped": "no target"}
        text = "".join(self.rng.choice(TEXT) for _ in range(self.rng.randint(1, 40)))
        gap = self.rng.choice([0.0, 0.005, 0.02, 0.06])
        self.input.type(text, gap=gap)
        self.expect(stream, text, time.time(), "type_text")
        if self.rng.random() < 0.3:
            self.input.tap("Enter")
        return {"len": len(text), "gap": gap}

    def a_burst(self):
        stream = self.keys_target()
        if not stream:
            return {"skipped": "no target"}
        text = "".join(self.rng.choice(LETTERS + string.digits) for _ in range(self.rng.randint(30, 200)))
        self.input.type(text, gap=0)
        self.expect(stream, text, time.time(), "burst")
        return {"len": len(text)}

    def a_mash(self):
        stream = self.keys_target()
        if not stream:
            return {"skipped": "no target"}
        keys = self.rng.sample(LETTERS, self.rng.randint(2, 5))
        for key in keys:
            self.input.key(key, True)
            time.sleep(self.rng.uniform(0.0, 0.02))
        order = keys[:]
        self.rng.shuffle(order)
        for key in order:
            self.input.key(key, False)
        self.expect(stream, "".join(keys), time.time(), "mash")
        return {"keys": "".join(keys)}

    def a_nav_keys(self):
        if not self.keys_target():
            return {"skipped": "no target"}
        pressed = []
        for _ in range(self.rng.randint(1, 12)):
            key = self.rng.choice(NAV)
            if self.blocked((key,)):
                continue
            self.input.tap(key)
            pressed.append(key)
            time.sleep(self.rng.uniform(0, 0.05))
        return {"keys": pressed}

    def a_hold_repeat(self):
        if not self.keys_target():
            return {"skipped": "no target"}
        key = self.rng.choice(["Up", "Down", "Left", "Right", "Backspace", "x", "Space"])
        hold = self.rng.uniform(0.3, 1.5)
        self.input.tap(key, hold=hold)
        return {"key": key, "hold": round(hold, 2)}

    def a_chord(self):
        if not self.keys_target():
            return {"skipped": "no target"}
        for _ in range(20):
            mods = [m for m in ("ControlLeft", "AltLeft", "ShiftLeft") if self.rng.random() < 0.45]
            if not mods:
                continue
            keys = (*mods, self.rng.choice(CHORD_KEYS))
            if not self.blocked(keys):
                self.input.chord(*keys, hold=self.rng.uniform(0.01, 0.15))
                return {"keys": keys}
        return {"skipped": "all blocked"}

    def a_pointer_move(self):
        for _ in range(self.rng.randint(1, 6)):
            self.glide(*self.point(top_margin=0.0))
        return {}

    def a_click(self):
        self.glide(*self.point())
        button = self.rng.choice(["left", "left", "left", "right"])
        count = self.rng.choice([1, 1, 2, 3])
        self.input.click(button, count)
        return {"button": button, "count": count}

    def a_drag(self):
        modifier = self.rng.choice([None, None, "AltLeft", "ShiftLeft"])
        button = "right" if modifier == "AltLeft" and self.rng.random() < 0.3 else "left"
        self.glide(*self.point())
        if modifier and self.keys_target() is None:
            modifier = None
        if modifier:
            self.input.key(modifier, True)
        self.input.button(button, True)
        try:
            for _ in range(self.rng.randint(1, 3)):
                self.glide(*self.point())
        finally:
            self.input.button(button, False)
            if modifier:
                self.input.key(modifier, False)
        return {"modifier": modifier, "button": button}

    def a_scroll(self):
        self.glide(*self.point())
        discrete = self.rng.random() < 0.5
        for _ in range(self.rng.randint(1, 15)):
            if discrete:
                self.input.scroll(self.rng.choice([-3, -1, 1, 1, 3]), discrete=True)
            else:
                self.input.scroll(self.rng.uniform(-60, 60), dx=self.rng.choice([0, 0, self.rng.uniform(-30, 30)]))
            time.sleep(self.rng.uniform(0.005, 0.04))
        return {"discrete": discrete}

    def a_mod_pointer(self):
        if self.keys_target() is None:
            return {"skipped": "no target"}
        modifier = self.rng.choice(["ControlLeft", "ShiftLeft"])
        self.input.key(modifier, True)
        try:
            self.glide(*self.point())
            if self.rng.random() < 0.5:
                self.input.click("left", self.rng.choice([1, 2]))
            else:
                self.input.scroll(self.rng.choice([-2, -1, 1, 2]), discrete=True)
        finally:
            self.input.key(modifier, False)
        return {"modifier": modifier}

    def away_and_back(self, between):
        """Hands the local focus to the decoy terminal and back, by click or by the compositor."""
        decoy = self.local.client(self.decoy)
        by_click = decoy and not self.fullscreen and self.rng.random() < 0.5
        if by_click:
            # A window made full screen since covers it, and would get the click.
            self.local.raise_window(self.decoy)
            x, y = decoy["at"]
            w, h = decoy["size"]
            self.glide(x + w / 2, y + h / 2)
            self.input.click("left")
            time.sleep(0.1)
            if self.local.active() != self.decoy:
                self.fail("click_elsewhere_kept_the_keys", active=self.local.active())
        else:
            self.local.focus(self.decoy)
        time.sleep(self.rng.uniform(0.15, 0.6))
        between()
        if by_click:
            self.glide(*self.point())
            self.input.click("left")
        else:
            self.local.focus(self.viewer.address)
        time.sleep(0.15)
        return "click" if by_click else "compositor"

    def a_focus_away(self):
        how = self.away_and_back(lambda: self.input.type("".join(self.rng.choice(LETTERS) for _ in range(5))))
        stream = self.keys_target()
        if stream:
            text = "".join(self.rng.choice(LETTERS) for _ in range(6))
            self.input.type(text)
            self.expect(stream, text, time.time(), "after focus_away")
        return {"how": how}

    def a_hold_focus_away(self):
        stream = self.keys_target()
        if not stream:
            return {"skipped": "no target"}
        key = self.rng.choice(["ShiftLeft", "ControlLeft", "AltLeft", "x", "Down", "Backspace", "k"])
        release_inside = self.rng.random() < 0.5
        self.input.key(key, True)
        time.sleep(self.rng.uniform(0.1, 0.7))
        length = {}

        def between():
            time.sleep(0.3)  # what was typed before the focus left lands first
            self.streams[stream].poll()
            length["away"] = len(self.streams[stream].data)
            time.sleep(0.8)
            self.streams[stream].poll()
            length["later"] = len(self.streams[stream].data)
            if release_inside:
                self.input.key(key, False)
        how = self.away_and_back(between)
        self.input.key(key, False)
        grew = length["later"] - length["away"]
        per_key = 3 if key == "Down" else 1
        if grew > 4 * per_key and key not in ("ShiftLeft", "ControlLeft", "AltLeft"):
            self.fail("repeat_after_focus_left", key=key, grew=grew)
        stream = self.keys_target()
        if stream:
            text = "".join(self.rng.choice(LETTERS) for _ in range(6))
            self.input.type(text)
            self.expect(stream, text, time.time(), f"after holding {key} away")
        return {"key": key, "how": how, "grew_while_away": grew}

    def a_menu(self):
        if not self.keys_target():
            return {"skipped": "no target"}
        keys = self.rng.choice(SUPER_MENUS)
        self.input.chord(*keys)
        time.sleep(self.rng.uniform(0.3, 1.0))
        opened = self.agent.call("focus", monitor=self.monitor)["layers"]
        for _ in range(self.rng.randint(0, 4)):
            self.input.tap(self.rng.choice(["Up", "Down"]))
            time.sleep(self.rng.uniform(0.03, 0.2))
        self.input.tap("Escape")
        time.sleep(0.5)
        left = self.agent.call("focus", monitor=self.monitor)["layers"]
        for _ in range(3):
            if not left:
                break
            self.input.tap("Escape")
            time.sleep(0.5)
            left = self.agent.call("focus", monitor=self.monitor)["layers"]
        if left:
            self.fail("menu_stayed_open", keys=keys, layers=left)
        return {"keys": keys, "opened": opened}

    def a_super_tab(self):
        if not self.keys_target():
            return {"skipped": "no target"}
        # The helper changes the focus from the host's side, ahead of what was
        # typed here and is still on its way.
        self.resolve()
        while self.expectations:
            time.sleep(0.05)
            self.resolve()
        # The decoy is the window before the sink, so a dive lands there.
        self.agent.call("focus_window", address=self.windows["decoy"]["address"])
        time.sleep(0.15)
        self.agent.call("focus_window", address=self.windows["sink"]["address"])
        time.sleep(0.15)
        self.input.key("MetaLeft", True)
        time.sleep(0.05)
        self.input.tap("Tab")
        time.sleep(self.rng.uniform(0.1, 0.5))
        self.input.key("MetaLeft", False)
        time.sleep(0.4)
        focus = self.agent.call("focus", monitor=self.monitor)
        landed = self.stream_of(focus)
        if landed != "decoy":
            self.note("super_tab_elsewhere", landed={k: focus.get(k) for k in ("class", "monitor")})
        return {"landed": landed or focus.get("class")}

    def a_super_as_ctrl(self):
        if not self.keys_target():
            return {"skipped": "no target"}
        for _ in range(10):
            keys = ("MetaLeft", self.rng.choice(SUPER_AS_CTRL))
            if not self.blocked(keys):
                self.input.chord(*keys)
                return {"keys": keys}
        return {"skipped": "all blocked"}

    def a_caps_nav(self):
        if not self.kanata:
            return {"skipped": "no kanata on the host"}
        if not self.keys_target():
            return {"skipped": "no target"}
        if self.rng.random() < 0.25:
            self.input.tap("CapsLock")  # Escape when tapped
            return {"tap": True}
        self.input.key("CapsLock", True)
        time.sleep(0.25)
        pressed = []
        for _ in range(self.rng.randint(1, 8)):
            key = self.rng.choice(CAPS_KEYS)
            self.input.tap(key, hold=self.rng.uniform(0.0, 0.1))
            pressed.append(key)
        self.input.key("CapsLock", False)
        return {"keys": "".join(pressed)}

    def tailview(self, key):
        self.input.release_all()
        if self.local.active() != self.viewer.address:
            self.local.focus(self.viewer.address)
            time.sleep(0.1)
        self.input.chord(*CHORD, key)

    def a_tailview_stats(self):
        self.tailview("s")
        return {}

    def a_tailview_capture(self):
        self.tailview("z")
        self.capture_flips += 1
        return {"capturing": self.capture_flips % 2 == 0}

    def a_tailview_fullscreen(self):
        before = self.host_monitors().get(self.monitor, {})
        self.tailview("f")
        self.fullscreen = not self.fullscreen
        time.sleep(2.0)
        self.refresh_geometry()
        after = self.host_monitors().get(self.monitor, {})
        return {"fullscreen": self.fullscreen, "window": self.geo,
                "screen": [before.get("width"), before.get("height"), "->", after.get("width"), after.get("height")]}

    def a_tailview_disconnect(self):
        old = self.monitor
        self.wait_while_borrowed()
        self.landed()
        self.tailview("q")
        self.wait_viewer_left()
        wait_for(lambda: old not in self.host_monitors(), 15, "the host to take its screen away")
        self.fullscreen = False
        self.connect()
        self.reconnects += 1
        self.rehome()
        time.sleep(0.5)
        self.agent.call("focus_window", address=self.windows["sink"]["address"])
        self.refresh_geometry()
        return {"was": old, "now": self.monitor}

    def a_pause(self):
        pause = self.rng.uniform(0.3, 4.0)
        time.sleep(pause)
        return {"s": round(pause, 2)}

    # Checks.

    def fail(self, check, **detail):
        entry = {"at": round(time.time() - self.started, 2), "check": check, **detail}
        self.failures.append(entry)
        self.log("failure", **entry)
        return entry

    def probe(self, why):
        """A marker typed into the test terminal: how fast it arrives, and the picture moving."""
        stream = self.keys_target()
        if not stream:
            return {"ok": False, "why": "no keyboard target"}
        self.input.tap("Escape")  # out of any terminal mode a chord left behind
        time.sleep(0.15)
        self.agent.sync_clock(3)
        geo = self.viewer.geometry()
        before = self.local.picture(geo)
        there = self.agent.call("thumb", monitor=self.monitor)
        marker = "tv" + "".join(self.rng.choice(LETTERS) for _ in range(8))
        self.input.type(marker, gap=0.008)
        sent = time.time()
        exp = self.expect(stream, marker, sent, "probe " + why)
        video = None
        while time.time() - sent < self.args.lost_after:
            if video is None and self.local.picture(geo) != before:
                video = (time.time() - sent) * 1000
            self.resolve()
            if exp["done"] and video is not None:
                break
            time.sleep(0.03)
        if not exp["done"]:
            self.resolve(final=False)
        # A terminal dragged half off the screen shows none of it there either.
        hidden = video is None and self.agent.call("thumb", monitor=self.monitor) == there
        if hidden:
            self.note("typed_out_of_sight")
        result = {"ok": exp["done"] and not exp.get("lost") and (video is not None or hidden),
                  "input_ms": round(exp["ms"]) if exp.get("ms") is not None else None,
                  "video_ms": round(video) if video is not None else None, "marker": marker}
        if video is not None:
            self.video_ms.append(video)
        if not exp["done"]:
            exp.update(done=True, lost=True)
            self.lost.append({"t": round(sent - self.started, 2), "why": exp["why"], "wanted": marker,
                              "got": bytes(self.streams[stream].data[exp["start"]:]).decode("latin-1")[-80:]})
            result["got"] = self.lost[-1]["got"]
        return result

    def pointer_check(self):
        """The host's pointer lands where the viewer points. The host has one
        pointer for everyone: off the test screen, someone else moved it, so
        wait for them and look again."""
        for attempt in range(3):
            result = self.point_once()
            rect = self._screen
            c = result["cursor"]
            inside = rect and rect[0] <= c["x"] < rect[0] + rect[2] and rect[1] <= c["y"] < rect[1] + rect[3]
            if result["ok"] or inside:
                return result
            self.note("pointer_taken", cursor=c)
            self.yield_to_people(seen=True)
        return result

    def point_once(self):
        x, y, w, h = self.geo
        px, py = x + w * self.rng.uniform(0.15, 0.85), y + h * self.rng.uniform(0.15, 0.85)
        start = self.agent.call("focus", monitor=self.monitor)["cursor"]
        self.glide(px, py, steps=4)
        time.sleep(0.35)
        monitor = self.host_monitors().get(self.monitor)
        cursor = self.agent.call("focus", monitor=self.monitor)["cursor"]
        mw, mh = monitor["width"] / monitor["scale"], monitor["height"] / monitor["scale"]
        want = (monitor["x"] + (px - x) / w * mw, monitor["y"] + (py - y) / h * mh)
        error = math.hypot(cursor["x"] - want[0], cursor["y"] - want[1]) / math.hypot(mw, mh)
        self.pointer_err.append(error * 100)
        return {"ok": error < 0.05, "error_pct": round(error * 100, 2), "cursor": cursor, "from": start,
                "want": [round(v) for v in want]}

    def health(self, why="periodic"):
        self.wait_while_borrowed()
        self.input.release_all()
        self.landed()
        time.sleep(0.2)
        result = {"why": why}
        if not self.viewer.alive():
            self.fail("viewer_died", code=self.viewer.proc.poll())
            raise Abort("the viewer is gone")
        locked = self.agent.call("locked")
        if locked:
            self.log("pause", why="the host locked; waiting")
            self.wait_unlocked(self.args.wait_unlock)
        if not self.viewer.watching() or self.monitor not in self.host_monitors():
            self.fail("not_watching", title=(self.viewer.window() or {}).get("title"))
            self.recover("not_watching")
        self.rehome()
        self.refresh_geometry()
        self.yield_to_people()
        held = [k for k in self.agent.call("keys") if k.get("held")]
        result["held"] = held
        remapper = self.remapper_check()
        if remapper:
            result["remapper"] = remapper
        offset_before = self.agent.offset
        self.agent.sync_clock(3)
        result["clock_drift_ms"] = round((self.agent.offset - offset_before) * 1000, 1)
        result["probe"] = self.probe(why)
        result["pointer"] = self.pointer_check()
        monitor = self.host_monitors().get(self.monitor, {})
        _, _, w, h = self.geo
        if monitor:
            shape = (monitor["width"] / monitor["height"]) / (w / h)
            result["shape"] = {"screen": [monitor["width"], monitor["height"]], "window": [w, h],
                               "ratio": round(shape, 3)}
        ok = not held and not remapper and result["probe"]["ok"] and result["pointer"]["ok"]
        self.checks["passed" if ok else "failed"] += 1
        self.log("check", ok=ok, **result)
        if not ok:
            self.investigate(result)
        return ok

    def remapper_check(self):
        """Did a key remapper on the host die or restart since the last look? What did it say?"""
        before, now = self.remappers, self.agent.call("remappers")
        self.remappers = now
        if now["pids"] == before["pids"]:
            return None
        names = sorted(set(now["pids"]) | set(before["pids"]))
        changed = {"before": before["pids"], "after": now["pids"],
                   "log": self.agent.call("remapper_log", names=names, since=before["time"] - 5)}
        self.remapper_restarts.append({"t": round(time.time() - self.started, 1), **changed})
        return changed

    def investigate(self, result):
        """Keeps what was seen, then looks again a little later: did it come back on its own?"""
        failure = self.fail("check", **{k: v for k, v in result.items() if k != "why"})
        folder = self.out / f"failure-{len(self.failures):02d}"
        folder.mkdir(exist_ok=True)
        self.evidence(folder)
        for wait in (5, 10):
            time.sleep(wait)
            again = self.probe("recheck")
            held = [k for k in self.agent.call("keys") if k.get("held")]
            if again["ok"] and not held:
                failure["recovered_after_s"] = round(time.time() - self.started - failure["at"], 1)
                self.log("recovered", after_s=failure["recovered_after_s"], probe=again)
                return
        failure["persistent"] = True
        self.log("persistent", check=failure)
        self.recover("persistent failure")

    def evidence(self, folder):
        try:
            (folder / "host-state.json").write_text(json.dumps(self.agent.call("state"), indent=1))
            (folder / "host-keys.json").write_text(json.dumps(self.agent.call("keys"), indent=1))
            (folder / "host-journal.txt").write_text(
                "\n".join(self.agent.call("journal", since=self.started - 60, lines=300)))
            (folder / "local-clients.json").write_text(json.dumps(self.local.clients(), indent=1))
            (folder / "viewer.jpg").write_bytes(self.local.shot(self.viewer.geometry(), kind="jpeg"))
            import base64
            (folder / "host-screen.jpg").write_bytes(base64.b64decode(self.agent.call("shot", monitor=self.monitor)))
        except Exception as error:  # Evidence is best effort.
            (folder / "evidence-error.txt").write_text(repr(error))

    def recover(self, why):
        """What a person does when it stops answering: click into it, then reconnect."""
        self.log("recovering", why=why)
        self.local.focus(self.viewer.address)
        time.sleep(0.3)
        if self.viewer.watching() and self.monitor in self.host_monitors() and self.probe("recover")["ok"]:
            self.log("recovered", how="focus")
            return
        if self.viewer.watching():
            self.wait_while_borrowed()
            self.tailview("q")
            self.wait_viewer_left()
        self.fullscreen = False
        self.connect()
        self.reconnects += 1
        self.rehome()
        self.agent.call("focus_window", address=self.windows["sink"]["address"])
        self.refresh_geometry()
        self.log("recovered", how="reconnect", ok=self.probe("after reconnect")["ok"])

    # The run.

    def borrowed(self):
        window = (self.viewer.window() or {}) if self.viewer else {}
        return self.local.borrowed() or bool(window.get("borrowed"))

    def wait_while_borrowed(self):
        """Sends nothing while a person has the agent display. True if it waited."""
        if not self.borrowed():
            return False
        self.input.release_all()
        began = time.time()
        self.log("pause", why="the agent display is borrowed")
        wait_for(lambda: self.stop_requested or not self.borrowed(), 3600, "the agent display back", step=2)
        self.paused += time.time() - began
        self.log("resume", paused_s=round(time.time() - began, 1), why="the agent display is back")
        self.local.focus(self.viewer.address)
        time.sleep(0.3)
        return True

    def wait_viewer_left(self):
        """Waits for the viewer to leave after its quit chord; a borrowed display eats the chord, so press it again."""
        for _ in range(3):
            try:
                return wait_for(lambda: not self.viewer.watching(), 10, "the viewer to leave")
            except Abort:
                if STOP.is_set() or not self.wait_while_borrowed():
                    raise
                if self.viewer.watching():
                    self.tailview("q")
        raise Abort("the viewer would not leave")

    def run(self):
        self.refresh_geometry()
        self.health("start")
        names = list(WEIGHTS)
        weights = [WEIGHTS[n] for n in names]
        end = self.started + self.args.minutes * 60
        next_check = time.time() + self.args.check_every
        steps = 0
        while time.time() < end and not self.stop_requested:
            self.wait_while_borrowed()
            self.yield_to_people()
            name = self.rng.choices(names, weights)[0]
            began = time.time()
            try:
                detail = getattr(self, "a_" + name)() or {}
            except Abort:
                raise
            except Exception as error:
                self.input.release_all()
                self.errors.append({"t": round(began - self.started, 2), "action": name, "error": repr(error)})
                self.log("error", action=name, error=repr(error))
                detail = {"error": repr(error)}
            if detail.get("skipped"):
                self.skipped[name] += 1
            else:
                self.counts[name] += 1
            self.log("action", name=name, ms=round((time.time() - began) * 1000), **detail)
            steps += 1
            if steps % 8 == 0:
                self.resolve()
            if time.time() >= next_check:
                self.health()
                next_check = time.time() + self.args.check_every
        self.health("final")
        self.resolve()
        time.sleep(2)
        self.resolve(final=True)

    def teardown(self):
        try:
            self.input.release_all()
        except Exception:
            pass
        if self.agent:
            for name, stream in getattr(self, "streams", {}).items():
                try:
                    stream.poll()
                except Exception:
                    pass
                (self.out / f"host-{name}.bin").write_bytes(bytes(stream.data))
            try:
                self.agent.call("cleanup")
            except Exception as error:
                self.log("error", action="cleanup", error=repr(error))
        if self.viewer:
            try:
                if self.viewer.watching():
                    self.tailview("q")
                    time.sleep(1.5)
            except Exception:
                pass
            self.viewer.stop()
        if self.decoy:
            self.decoy_proc.terminate()
        try:
            self.input.close()
        except Exception:
            pass
        if self.agent:
            gone = None
            try:
                gone = wait_for(lambda: self.monitor not in self.host_monitors(), 15, "the screen to go")
            except Exception:
                pass
            self.log("teardown", screen_removed=bool(gone))
            self.agent.close()
            subprocess.run(["ssh", self.agent.ssh, f"python3 -c 'import shutil; shutil.rmtree(\"{REMOTE_DIR}\", True)'"],
                           timeout=30)

    def summary(self):
        s = {
            "seed": self.args.seed, "host": self.args.host, "display": self.args.display,
            "minutes": round((time.time() - self.started) / 60, 2),
            "actions": dict(self.counts), "skipped": dict(self.skipped), "notes": dict(self.notes),
            "checks": dict(self.checks), "failures": self.failures, "errors": self.errors,
            "input_latency_ms": percentiles(self.input_ms), "burst_ms": percentiles(self.burst_ms), "video_latency_ms": percentiles(self.video_ms),
            "pointer_error_pct": percentiles(self.pointer_err), "stalls": self.stalls, "lost": self.lost,
            "reconnects": self.reconnects, "paused_for_people_s": round(self.paused, 1),
            "remapper_restarts": self.remapper_restarts,
        }
        (self.out / "summary.json").write_text(json.dumps(s, indent=1, default=str))
        lines = [
            f"tailview stress: {s['minutes']} min on {s['host']} (seed {s['seed']})",
            f"actions: {sum(self.counts.values())} done, {sum(self.skipped.values())} skipped, "
            f"{len(self.errors)} errors, {self.reconnects} reconnects, "
            f"{self.paused:.0f} s paused while someone else used the host",
            f"checks: {self.checks.get('passed', 0)} passed, {self.checks.get('failed', 0)} failed",
            f"typed text: {len(self.input_ms) + len(self.burst_ms)} arrived, {len(self.lost)} lost, {len(self.stalls)} slower than "
            f"{self.args.stall_ms} ms",
            f"key to host terminal ms: {s['input_latency_ms']}",
            f"bursts of up to 200 letters at once, to the last one, ms: {s['burst_ms']}",
            f"key to picture change ms: {s['video_latency_ms']}",
            f"pointer error %: {s['pointer_error_pct']}",
            f"key remappers on the host: {len(self.remapper_restarts)} died or restarted",
        ]
        for restart in self.remapper_restarts:
            lines.append("remapper: " + json.dumps({k: v for k, v in restart.items() if k != "log"}))
            lines += ["  " + line for line in restart["log"][-8:]]
        for f in self.failures:
            lines.append("failure: " + json.dumps(f, default=str)[:400])
        for lost in self.lost[:20]:
            lines.append("lost: " + json.dumps(lost)[:300])
        text = "\n".join(lines)
        (self.out / "summary.txt").write_text(text + "\n")
        print(text, flush=True)
        return s


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--host", required=True, help="the host's name in the viewer's list")
    parser.add_argument("--ssh", help="how ssh reaches the host (default: --host)")
    parser.add_argument("--display", required=True, help="the agent display to run the viewer on, e.g. wayland-agent-009")
    parser.add_argument("--display-label", default="A screen of its own",
                        help="which of the host's rows to open; it must make a new screen")
    parser.add_argument("--viewer", default="tailview", help="the viewer binary")
    parser.add_argument("--minutes", type=float, default=5)
    parser.add_argument("--seed", type=int, default=None)
    parser.add_argument("--check-every", type=float, default=15, help="seconds between health checks")
    parser.add_argument("--stall-ms", type=float, default=1000, help="typed text slower than this is a stall")
    parser.add_argument("--lost-after", type=float, default=8, help="seconds before typed text counts as lost")
    parser.add_argument("--wait-unlock", type=float, default=900, help="seconds to wait for a locked host")
    parser.add_argument("--quiet", type=float, default=15,
                        help="seconds nobody else may touch the host before the run goes on")
    parser.add_argument("--wait-people", type=float, default=900,
                        help="seconds to wait for someone else to stop using the host")
    parser.add_argument("--out", help="where the run's records go")
    args = parser.parse_args()
    args.ssh = args.ssh or args.host
    if args.seed is None:
        args.seed = random.randrange(1 << 31)
    if not args.out:
        state = Path(os.environ.get("XDG_STATE_HOME", Path.home() / ".local/state"))
        args.out = str(state / "tailview-stress" / time.strftime("%Y%m%d-%H%M%S"))
    print(f"records in {args.out}", flush=True)
    stress = Stress(args)
    def stop(*_):
        stress.stop_requested = True
        STOP.set()
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    code = 0
    try:
        stress.setup()
        stress.run()
    except Abort as error:
        stress.log("error", action="run", error=str(error))
        print("stopped:", error, file=sys.stderr, flush=True)
        code = 2
    finally:
        stress.teardown()
        summary = stress.summary()
    if summary["failures"] or summary["lost"]:
        code = code or 1
    sys.exit(code)


if __name__ == "__main__":
    main()

