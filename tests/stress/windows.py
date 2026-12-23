#!/usr/bin/env python3
"""Moves windows through Tailview as a person does, and times every press.

stress.py leaves the desktop's own shortcuts alone. This presses them: it
snaps, focuses and sends away windows, changes workspace, drags with the
pointer and types, all mixed and without the pauses that would let a
backlog clear. A watcher on the host notes when each thing happened there, so
a press that did nothing, came late, or came later and later shows up. Then
it checks the picture: how many a second come while a window keeps changing,
and that the last one is what the host shows. With --restart it restarts the
host's service and does it all again on the connection that comes back.

README.md says how to run it. Exit status is 0 when everything passed.
"""

import argparse
import json
import os
import random
import re
import subprocess
import sys
import time
from pathlib import Path

import stress
from stress import Abort, percentiles, wait_for

# Super and Shift with these put a floating window on one half of the screen.
SNAP = {"Left": "j", "Right": "k"}
BACK = {"Left": "Right", "Right": "Left"}
FOCUS = {"Left": "h", "Right": "l", "Up": "k", "Down": "j"}


def toward(at, other):
    """Which way the other window lies, side by side or stacked."""
    if at[0] != other[0]:
        return "Right" if other[0] > at[0] else "Left"
    return "Down" if other[1] > at[1] else "Up"


class Windows(stress.Stress):
    def __init__(self, args):
        super().__init__(args)
        self.results = []
        self.times = {}
        self.missed = []
        self.done = 0

    def check(self, name, ok, **detail):
        self.results.append({"check": name, "ok": bool(ok), **detail})
        print(("ok    " if ok else "FAIL  ") + name + "  " + json.dumps(detail, default=str), flush=True)

    # Timing.

    def seen(self, want, sent, timeout=3.0):
        """When the host first showed what want asks for, on our clock."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            for entry in self.agent.call("watch_read", after=self.mark):
                if want(entry):
                    self.mark = entry["n"]
                    return entry["t"] - self.agent.offset - sent
            time.sleep(0.01)
        return None

    def latest(self):
        last = self.agent.call("watch_read", after=-1, last=True)[-1]
        self.mark = last["n"]
        # The host moves its screens about when another viewer comes or goes.
        self._screen = last["screen"] or self._screen
        return last

    def press(self, *names, hold=0.03):
        """A shortcut as fingers press it; the moment its last key went down."""
        for name in names[:-1]:
            self.input.key(name, True)
            time.sleep(self.rng.uniform(0.0, 0.012))
        sent = time.time()
        self.input.key(names[-1], True)
        time.sleep(hold)
        for name in reversed(names):
            self.input.key(name, False)
        return sent

    def timed(self, kind, want, sent, **detail):
        before = self.mark
        took = self.seen(want, sent)
        self.done += 1
        if took is None:
            self.missed.append({"kind": kind, "at": round(time.time() - self.began, 1), **detail})
            self.log("missed", what=kind, before=before, since=self.agent.call("watch_read", after=before),
                     now=self.latest(), **detail)
            return False
        self.log("took", what=kind, ms=round(took * 1000, 1), **detail)
        self.times.setdefault(kind, []).append((sent - self.began, took * 1000))
        return True

    # What a person does.

    def of(self, entry, name):
        return entry["windows"].get(self.windows[name]["address"])

    def focused(self):
        now = self.latest()
        return next((n for n in self.windows if self.windows[n]["address"] == now["active"]), None), now

    def side(self, entry, name):
        """The half of the screen a window has its middle in."""
        at, size = self.of(entry, name)[:2]
        screen = entry["screen"] or self._screen
        return "Left" if at[0] + size[0] / 2 < screen[0] + screen[2] / 2 else "Right"

    @staticmethod
    def spot(entry, fx, fy):
        """A place on the host's screen, given how far across and down it is."""
        x, y, w, h = entry["screen"] or (0, 0, 0, 0)
        return x + fx * w, y + fy * h

    def do_snap(self):
        """Super+Shift+J or K puts the window on the other half."""
        name, now = self.focused()
        if not name:
            return self.refocus()
        was = self.of(now, name)[:2]
        to = BACK[self.side(now, name)]
        sent = self.press("MetaLeft", "ShiftLeft", SNAP[to])
        self.timed("snap", lambda e: self.of(e, name) and self.of(e, name)[:2] != was, sent, to=to)

    def do_focus(self):
        """Super+B then H or L, which the host's Kanata turns into one chord."""
        name, now = self.focused()
        if not name:
            return self.refocus()
        other = "decoy" if name == "sink" else "sink"
        if self.side(now, name) == self.side(now, other):
            return self.do_snap()
        side = FOCUS[toward(self.of(now, name)[0], self.of(now, other)[0])]
        self.press("MetaLeft", "b")
        time.sleep(0.04)
        sent = self.press(side)
        if self.timed("focus", lambda e: e["active"] == self.windows[other]["address"], sent, side=side):
            # And it stays: nobody moved the pointer, so nothing may take it back.
            time.sleep(0.3)
            mark, now = self.mark, self.latest()
            if now["active"] != self.windows[other]["address"]:
                self.missed.append({"kind": "focus went back", "at": round(time.time() - self.began, 1)})
                self.log("missed", what="focus went back", since=self.agent.call("watch_read", after=mark))

    @staticmethod
    def digits(home):
        """The keys for another workspace and for this one; Omarchy numbers each screen's from 1, 11, 21 on."""
        here = str(int(home) % 10)
        return ("8" if here != "8" else "9"), here

    def do_workspace(self):
        home = was = self.latest()["workspace"]
        for key in self.digits(home):
            self.press("MetaLeft", "b")
            time.sleep(0.04)
            sent = self.press(key)
            if not self.timed("workspace", lambda e, was=was: e["workspace"] != was, sent, key=key):
                break
            was = self.latest()["workspace"]
        self.rehome_view(home)

    def do_send(self):
        """Sends a window to another workspace and fetches it back."""
        name, now = self.focused()
        if not name:
            return self.refocus()
        home = was = now["workspace"]
        for key in self.digits(home):
            sent = self.press("MetaLeft", "ShiftLeft", key)
            if not self.timed("send", lambda e, was=was: self.of(e, name) and self.of(e, name)[2] != was, sent, key=key):
                break
            time.sleep(0.05)
            was = self.of(self.latest(), name)[2]
        self.rehome_view(home)

    def do_pointer(self):
        """The pointer moves and stops; the host's follows."""
        x, y, w, h = self.geo
        self.mark = self.latest()["n"]
        fx, fy = self.rng.uniform(0.1, 0.9), self.rng.uniform(0.15, 0.9)
        self.glide(x + w * fx, y + h * fy, steps=self.rng.randint(6, 16))
        sent = time.time()
        self.timed("pointer", lambda e: all(abs(a - b) < 4 for a, b in zip(e["cursor"], self.spot(e, fx, fy))), sent,
                   goal=[round(fx, 3), round(fy, 3)])

    def do_type(self):
        name, _ = self.focused()
        if not name:
            return self.refocus()
        text = "".join(self.rng.choice(stress.LETTERS) for _ in range(self.rng.randint(6, 14)))
        for char in text:
            self.input.tap(char, hold=0.008)
            time.sleep(self.rng.uniform(0.01, 0.06))
        self.expect(name, text, time.time(), "typed between shortcuts")

    def refocus(self):
        self.note("refocus")
        self.agent.call("focus_window", address=self.windows["sink"]["address"])
        time.sleep(0.2)

    def rehome_view(self, home):
        """There and back again should end where it began."""
        now = self.latest()["workspace"]
        if now != home:
            self.missed.append({"kind": "back to the workspace", "at": round(time.time() - self.began, 1),
                                "began_on": home, "ended_on": now})
            self.note("view_away", began_on=home, ended_on=now)
            self.agent.call("focus_window", address=self.windows["sink"]["address"])
            time.sleep(0.3)

    # The parts of a run.

    def mixed(self, seconds, label):
        """Everything at once, with only the short gaps a busy person leaves."""
        self.times, self.missed, self.done = {}, [], 0
        self.input_ms, self.lost, self.stalls = [], [], []
        self.began = time.time()
        kinds = ["snap"] * 6 + ["focus"] * 4 + ["pointer"] * 4 + ["type"] * 3 + ["send"] * 2 + ["workspace"] * 2
        while time.time() - self.began < seconds:
            self.wait_while_borrowed()
            self.latest()
            self.yield_to_people()
            getattr(self, "do_" + self.rng.choice(kinds))()
            time.sleep(self.rng.uniform(0.05, 0.3))
        self.resolve()
        time.sleep(1.5)
        self.resolve(final=True)
        every = [ms for values in self.times.values() for _, ms in values]
        self.check(label + ": every shortcut and move took", not self.missed and self.done > seconds / 2,
                   done=self.done, missed=self.missed[:6])
        for kind, values in sorted(self.times.items()):
            print("      " + kind.ljust(10) + json.dumps(percentiles([ms for _, ms in values])), flush=True)
        spread = percentiles(every) or {"p95": 1e9, "max": 1e9}
        self.check(label + ": they happened at once", spread["p95"] < self.args.late_ms, ms=spread)
        third = seconds / 3
        early = [ms for v in self.times.values() for at, ms in v if at < third]
        late = [ms for v in self.times.values() for at, ms in v if at > 2 * third]
        if early and late:
            a, b = percentiles(early)["p50"], percentiles(late)["p50"]
            self.check(label + ": no later at the end than at the start", b < a + 20, start_ms=a, end_ms=b)
        self.check(label + ": what was typed arrived whole", not self.lost, texts=len(self.input_ms),
                   ms=percentiles(self.input_ms), lost=self.lost[:3])
        held = [k for k in self.agent.call("keys") if k.get("held")]
        self.check(label + ": no key was left held", not held, held=held)

    def rapid(self, label, count=40, gap=0.09):
        """Super and Shift held, the window thrown from side to side as fast as a finger goes."""
        name, now = self.focused()
        if not name:
            self.refocus()
            name, now = self.focused()
        address = self.windows[name]["address"]
        mark, to = now["n"], BACK[self.side(now, name)]
        self.input.key("MetaLeft", True)
        self.input.key("ShiftLeft", True)
        time.sleep(0.03)
        sent = []
        for _ in range(count):
            sent.append(time.time())
            self.input.tap(SNAP[to], hold=0.03)
            to = BACK[to]
            time.sleep(max(0.0, sent[-1] + gap - time.time()))
        self.input.key("ShiftLeft", False)
        self.input.key("MetaLeft", False)
        time.sleep(1.5)
        side, moves = self.side(now, name), []
        for entry in self.agent.call("watch_read", after=mark):
            if address in entry["windows"] and self.side(entry, name) != side:
                side = BACK[side]
                moves.append(entry["t"] - self.agent.offset)
        took = [(m - s) * 1000 for s, m in zip(sent, moves)]
        self.check(label + f": {count} snaps, {1 / gap:.0f} a second, each took and none lagged",
                   len(moves) == count and max(took) < self.args.late_ms, snaps=len(moves), ms=percentiles(took))

    def drags(self, label, count=6):
        """Alt and the left button pull a window about; it has to stay under the pointer."""
        self.times, self.missed, self.done = {}, [], 0
        self.began = time.time()
        for _ in range(count):
            name, now = self.focused()
            if not name:
                self.refocus()
                continue
            (ax, ay), (aw, ah) = self.of(now, name)[:2]
            x, y, w, h = self.geo
            sx, sy, sw, sh = self._screen
            self.glide(x + (ax + aw / 2 - sx) / sw * w, y + (ay + ah / 2 - sy) / sh * h, steps=6)
            time.sleep(0.1)
            self.input.key("AltLeft", True)
            time.sleep(0.03)
            self.input.button("left", True)
            time.sleep(0.1)
            # The click takes the window on top there, by the spot it hit.
            name, now = self.focused()
            if not name:
                self.input.button("left", False)
                self.input.key("AltLeft", False)
                self.refocus()
                continue
            grip = [self.of(now, name)[0][i] - now["cursor"][i] for i in (0, 1)]
            for _ in range(3):
                self.latest()
                fx, fy = self.rng.uniform(0.3, 0.7), self.rng.uniform(0.35, 0.7)
                self.glide(x + w * fx, y + h * fy, steps=12)
                sent = time.time()

                def under(e):
                    window, want = self.of(e, name), self.spot(e, fx, fy)
                    return window and all(abs(window[0][i] - grip[i] - want[i]) < 6 for i in (0, 1))
                self.timed("drag", under, sent, goal=[round(fx, 3), round(fy, 3)])
            self.input.button("left", False)
            self.input.key("AltLeft", False)
            time.sleep(0.4)
        took = percentiles([ms for v in self.times.values() for _, ms in v])
        self.check(label + ": a dragged window stays under the pointer",
                   not self.missed and took and took["p95"] < self.args.late_ms, ms=took, missed=self.missed[:4])

    def follows(self, label, count=12):
        """The pointer rests on one window while a shortcut gives the other the keys. The desktop takes
        its pointer along, and the hand that touches the mouse next goes on from there: no nudge, click
        or scroll may give the keys back to the window the hand left."""
        wrong = []
        for i in range(count):
            name, now = self.focused()
            if not name:
                self.refocus()
                continue
            other = "decoy" if name == "sink" else "sink"
            if self.side(now, name) == self.side(now, other):
                self.do_snap()
                time.sleep(0.2)
                now = self.latest()
            x, y, w, h = self.geo
            sx, sy, sw, sh = self._screen
            (ax, ay), (aw, ah) = self.of(now, name)[:2]
            self.glide(x + (ax + aw * self.rng.uniform(0.2, 0.8) - sx) / sw * w,
                       y + (ay + ah * self.rng.uniform(0.2, 0.8) - sy) / sh * h, steps=5)
            time.sleep(0.4)
            now = self.latest()
            self.press("MetaLeft", "b")
            time.sleep(0.04)
            self.press(FOCUS[toward(self.of(now, name)[0], self.of(now, other)[0])])
            time.sleep(0.4)
            for what, touch in (("rested", lambda: None), ("nudged", lambda: self.input.move(3, 2)),
                                ("clicked", lambda: self.input.click()),
                                ("scrolled", lambda: self.input.scroll(1, discrete=True)),
                                ("nudged back", lambda: self.input.move(-3, -2))):
                touch()
                time.sleep(0.2)
                now = self.latest()
                (ax, ay), (aw, ah) = self.of(now, other)[:2]
                cx, cy = now["cursor"]
                here = self.local.json("cursorpos")
                seen = self.spot(now, (here["x"] - x) / w, (here["y"] - y) / h)
                apart = max(abs(seen[0] - cx), abs(seen[1] - cy))
                if (now["active"] != self.windows[other]["address"] or apart > 4
                        or not (ax <= cx <= ax + aw and ay <= cy <= ay + ah)):
                    wrong.append({"try": i, "after": what, "keys_stayed": now["active"] == self.windows[other]["address"],
                                  "host_pointer": [cx, cy], "pointer_here": [round(v) for v in seen]})
                    break
        self.check(label + ": the pointer goes along with the keys", not wrong, tries=count, window=self.geo,
                   screen=self._screen, wrong=wrong[:4])

    def opened(self, label, count=3):
        """A window that opens away from the pointer gets the keys and keeps them."""
        kept = 0
        for _ in range(count):
            name, now = self.focused()
            if not name:
                self.refocus()
                name, now = self.focused()
            (ax, ay), (aw, ah) = self.of(now, name)[:2]
            fx, fy = ((ax + aw / 2 - self._screen[0]) / self._screen[2], (ay + ah / 2 - self._screen[1]) / self._screen[3])
            x, y, w, h = self.geo
            self.glide(x + w * fx, y + h * fy, steps=5)
            time.sleep(0.3)
            window = self.agent.call("launch", name="flash", monitor=self.monitor, focus=False)
            time.sleep(0.8)
            kept += self.latest()["active"] == window["address"]
            self.agent.call("close", name="flash")
            time.sleep(0.5)
        self.check(label + ": a new window keeps the keys", kept == count, kept=kept, of=count)
        self.refocus()

    def flash(self, label, count=30):
        """A key pressed here, until the window here shows what it did there."""
        address = self.agent.call("launch", name="flash", monitor=self.monitor)["address"]
        wait_for(lambda: self.agent.call("window", address=address)["title"] == "0 keys", 15,
                 "the terminal to be ready", step=0.1)
        time.sleep(0.5)
        window = self.agent.call("window", address=address)
        self.refresh_geometry()
        x, y, w, h = self.geo
        sx, sy, sw, sh = self._screen
        spot = (round(x + (window["at"][0] + window["size"][0] / 2 - sx) / sw * w),
                round(y + (window["at"][1] + window["size"][1] / 2 - sy) / sh * h), 4, 4)

        def white():
            return self.local.shot(spot)[-1] > 127
        def keep(name):
            for side, picture in (("host", bytes.fromhex(self.agent.call("thumb", monitor=self.monitor))),
                                  ("here", self.local.shot(self.viewer.geometry()))):
                (Path(self.args.out) / f"{name}-{side}.ppm").write_bytes(picture)
        if white():
            keep("not-black")
            self.note("not_black", spot=spot, window=window, after=self.agent.call("window", address=address))
        took, looks, unseen = [], [], []
        for i in range(count):
            was, sent = white(), time.time()
            self.input.tap("x", hold=0.02)
            while time.time() - sent < 3:
                look = time.time()
                if white() != was:
                    # It was there when this look began, or came while it did. The look itself, which
                    # takes longer than the picture, is this test's and not a wait of anyone's.
                    took.append((look - sent) * 1000)
                    looks.append((time.time() - look) * 1000)
                    break
            else:
                # Whose fault: the keys were another window's, the terminal never drew, or the picture never came.
                now = self.agent.call("state")
                unseen.append({"key": i + 1, "terminal_got": self.agent.call("window", address=address)["title"],
                               "keys_went_to": now["active"], "host_pointer": now.get("cursor"),
                               "link": self.viewer.window().get("title")})
                self.note("unseen", **unseen[-1])
                keep(f"unseen-{i + 1}")
            time.sleep(self.rng.uniform(0.05, 0.25))
        self.agent.call("close", name="flash")
        time.sleep(0.6)
        spread = percentiles(took)
        self.check(label + ": from a key to the picture", len(took) == count and spread["p95"] < self.args.seen_ms,
                   ms=spread, each_look_ms=percentiles(looks), unseen=unseen[:4])
        self.refocus()

    def smooth(self, label):
        """Pictures a second while the screen keeps changing, as the viewer counts them."""
        path = Path(self.args.out) / "state/tailview/viewer.log"
        self.agent.call("launch", name="busy", monitor=self.monitor)
        time.sleep(1)
        before = len(path.read_text().splitlines())
        # The viewer says how many came every ten seconds; the second time, all of them were busy ones.
        rates = wait_for(lambda: (r := re.findall(r"\] (\d+) fps,", "\n".join(
            path.read_text().splitlines()[before:]))) and len(r) >= 2 and r, 40, "the viewer's numbers")
        self.agent.call("close", name="busy")
        time.sleep(0.6)
        self.check(label + ": the picture keeps up with a screen that never stops", int(rates[1]) >= self.args.fps,
                   pictures_a_second=int(rates[1]))
        self.refocus()

    def settled(self, label):
        """After it all stops, the viewer shows what the host does."""
        time.sleep(1.0)
        size = "64x40!"
        here = subprocess.run(["magick", "ppm:-", "-resize", size, "-depth", "8", "rgb:-"],
                              input=self.local.shot(self.viewer.geometry()), capture_output=True).stdout
        there = bytes.fromhex(self.agent.call("thumb", monitor=self.monitor))
        shot = subprocess.run(["magick", "ppm:-", "-resize", size, "-depth", "8", "rgb:-"], input=there,
                              capture_output=True).stdout
        apart = sum(abs(a - b) for a, b in zip(here, shot)) / max(1, len(shot)) if len(here) == len(shot) else 255
        self.check(label + ": the last picture is what the host shows", apart < 12, difference_of_255=round(apart, 1))

    def all(self, label):
        self.agent.sync_clock(9)
        self.agent.call("watch_start", monitor=self.monitor)
        self.refresh_geometry()
        for name, key in (("decoy", "k"), ("sink", "j")):
            self.agent.call("focus_window", address=self.windows[name]["address"])
            time.sleep(0.3)
            self.press("MetaLeft", "ShiftLeft", key)
            time.sleep(0.3)
        only = self.args.only and self.args.only.split(",")
        if not only or "mixed" in only:
            self.mixed(self.args.seconds, label)
        for part in ("rapid", "drags", "follows", "opened", "settled"):
            if not only or part in only:
                getattr(self, part)(label)
        slowest = self.agent.call("watch_stop") * 1000
        self.check(label + ": the host's desktop never stopped", slowest < 500, longest_answer_ms=round(slowest))
        for part in ("flash", "smooth"):
            if not only or part in only:
                getattr(self, part)(label)

    def restart(self):
        """The host's service goes and comes back; the viewer has to follow by itself."""
        old = self.viewer.window().get("title")
        before = self.host_monitors()

        def shape(monitor):
            return monitor["width"], monitor["height"], monitor["scale"]
        shapes = sorted(shape(m) for name, m in before.items() if name.startswith("TAILVIEW-"))
        subprocess.run(["ssh", self.args.ssh, "systemctl --user restart tailview-host"], check=True, timeout=30)
        began = time.time()
        wait_for(lambda: shape(before[self.monitor]) in map(shape, self.host_monitors().values())
                 and self.viewer.watching(), 30, "the viewer to come back after the host restarted")
        back = time.time() - began
        # Other viewers come back too, in any order, and the screens are named in that order.
        wait_for(lambda: sorted(shape(m) for name, m in self.host_monitors().items()
                                if name.startswith("TAILVIEW-")) == shapes, 30, "every viewer's screen to come back")
        self.monitor = next(name for name, m in self.host_monitors().items()
                            if name.startswith("TAILVIEW-") and shape(m) == shape(before[self.monitor]))
        geo = self.viewer.geometry()
        time.sleep(2.0)
        moving = self.local.picture(geo)
        self.check("the viewer came back by itself after the host restarted", bool(moving) and self.viewer.watching(),
                   seconds=round(back, 1), title=old, screen=self.monitor)
        self.rehome()
        time.sleep(0.6)

    def run(self):
        self.all("fresh")
        if self.args.restart:
            self.restart()
            self.all("after a restart")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--host", required=True, help="the host's name, as the viewer's list shows it")
    parser.add_argument("--ssh", help="how ssh reaches the host (default: --host)")
    parser.add_argument("--display", required=True, help="the agent display to run the viewer on")
    parser.add_argument("--display-label", default="A screen of its own")
    parser.add_argument("--viewer", default="tailview", help="the viewer binary")
    parser.add_argument("--seconds", type=float, default=60, help="how long to mix everything")
    parser.add_argument("--late-ms", type=float, default=80, help="a shortcut slower than this is late")
    parser.add_argument("--seen-ms", type=float, default=100, help="a key seen to act later than this is late")
    parser.add_argument("--fps", type=float, default=40, help="the fewest pictures a second that will do")
    parser.add_argument("--only", help="just these parts, by name: mixed,rapid,drags,follows,opened,settled,flash,smooth")
    parser.add_argument("--restart", action="store_true", help="also restart the host's service and go again")
    parser.add_argument("--seed", type=int, default=None)
    parser.add_argument("--stall-ms", type=float, default=1000)
    parser.add_argument("--lost-after", type=float, default=8)
    parser.add_argument("--wait-unlock", type=float, default=60)
    parser.add_argument("--quiet", type=float, default=15)
    parser.add_argument("--wait-people", type=float, default=300)
    parser.add_argument("--out")
    args = parser.parse_args()
    args.ssh = args.ssh or args.host
    args.seed = args.seed if args.seed is not None else random.randrange(1 << 31)
    state = Path(os.environ.get("XDG_STATE_HOME", Path.home() / ".local/state"))
    args.out = args.out or str(state / "tailview-stress" / ("windows-" + time.strftime("%Y%m%d-%H%M%S")))
    print(f"records in {args.out}, seed {args.seed}", flush=True)
    # The viewer under test keeps its log with the run's records.
    os.environ["XDG_STATE_HOME"] = args.out + "/state"
    test = Windows(args)
    code = 0
    try:
        test.setup()
        test.run()
    except Abort as error:
        print("stopped:", error, file=sys.stderr, flush=True)
        code = 2
    finally:
        test.teardown()
    (Path(args.out) / "windows.json").write_text(json.dumps(test.results, indent=1, default=str))
    # Two desktops may show the pictures in different ways: say which was tried.
    log = Path(args.out) / "state/tailview/viewer.log"
    for how in sorted(set(re.findall(r"The pictures are drawn .*", log.read_text() if log.exists() else ""))):
        print(how, flush=True)
    bad = [r for r in test.results if not r["ok"]]
    print(f"{len(test.results) - len(bad)} of {len(test.results)} checks passed", flush=True)
    sys.exit(code or (1 if bad else 0))


if __name__ == "__main__":
    main()
