#!/usr/bin/env python3
"""The stress test's hands and eyes on the host, run there over ssh.

Reads one JSON request per line on stdin and answers one JSON line on
stdout: {"id": n, "op": "...", ...} -> {"id": n, "ok": true, "result": ...}.
It talks to Hyprland over its socket, starts and reads the sink windows,
and reports which keys the kernel holds down on the keyboards Tailview and
Kanata type on. Nothing here sends input; the viewer does that.
"""

import base64
import fcntl
import glob
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import threading
import time
import socket

HERE = os.path.dirname(os.path.abspath(__file__))
SINK_PREFIX = "tvstress-"
# Layers that stay up on their own; anything else on the screen (a menu, a
# launcher, a switcher) takes the keys.
PASSIVE_LAYERS = ("omarchy-background", "omarchy-bar", "omarchy-notifications", "omarchy-screensaver",
                  "wallpaper", "hyprpaper", "notifications", "waybar", "swaync-notification-window", "mako")
# Key remappers that read the keyboards Tailview types on. If one of them
# dies, keys go through unmapped until it is back, and the ones it held are lost.
REMAPPERS = ("kanata", "keyd", "kmonad", "xremap")
REMAPPER_NEWS = re.compile(r"error|warn|panic|exited|failed|restart|starting|killed|signal", re.I)


class Hyprland:
    def __init__(self):
        # It can be too busy to answer for a moment, as when a screen comes or goes.
        deadline = time.time() + 5
        while not (folder := self._find()):
            if time.time() > deadline:
                raise RuntimeError("no running Hyprland answers")
            time.sleep(0.1)
        self.folder = folder
        self.lua = self.request("eval return 1").strip() == "ok"

    @staticmethod
    def _find():
        root = os.path.join(os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}"), "hypr")
        wanted = os.environ.get("HYPRLAND_INSTANCE_SIGNATURE")
        folders = [os.path.join(root, wanted)] if wanted else []
        # Agent displays get folders of their own; the desktop is the one
        # without a suffix, the newest when Hyprland restarted.
        folders += sorted((f for f in glob.glob(os.path.join(root, "*")) if "-agent-" not in os.path.basename(f)),
                          key=os.path.getmtime, reverse=True)
        for folder in folders:
            path = os.path.join(folder, ".socket.sock")
            try:
                with socket.socket(socket.AF_UNIX) as s:
                    s.settimeout(2)
                    s.connect(path)
                return folder
            except OSError:
                continue
        return None

    def request(self, command):
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(5)
            # Ten may wait to be answered; a screen that comes or goes has scripts of the desktop's own
            # fill the queue for a moment.
            deadline = time.time() + 5
            while True:
                try:
                    s.connect(os.path.join(self.folder, ".socket.sock"))
                    break
                except BlockingIOError:
                    if time.time() > deadline:
                        raise
                    time.sleep(0.01)
            s.sendall(command.encode())
            chunks = []
            while True:
                data = s.recv(65536)
                if not data:
                    break
                chunks.append(data)
        return b"".join(chunks).decode(errors="replace")

    def json(self, what):
        return json.loads(self.request("j/" + what))

    def dispatch(self, lua, legacy):
        reply = self.request(("eval hl.dispatch(" + lua + ")") if self.lua else ("dispatch " + legacy)).strip()
        if reply != "ok":
            raise RuntimeError(f"Hyprland said {reply!r}")
        return reply


def quoted(text):
    return '"' + text.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n") + '"'


def workspace_name(workspace):
    return str(workspace.get("name") if isinstance(workspace, dict) else workspace)


def is_locked():
    """True or False, or None when no lock service answers."""
    env = dict(os.environ)
    env.setdefault("OMARCHY_PATH", "/usr/share/omarchy")
    env["PATH"] = env["OMARCHY_PATH"] + "/bin:" + env.get("PATH", "")
    if shutil.which("omarchy-shell", path=env["PATH"]):
        try:
            out = subprocess.run(["omarchy-shell", "lock", "isLocked"], env=env, capture_output=True, text=True,
                                 timeout=5).stdout.strip()
            if out in ("true", "false"):
                return out == "true"
        except (OSError, subprocess.TimeoutExpired):
            pass
    try:
        session = os.environ.get("XDG_SESSION_ID") or ""
        out = subprocess.run(["loginctl", "show-session", session, "-p", "LockedHint", "--value"],
                             capture_output=True, text=True, timeout=5).stdout.strip()
        if out in ("yes", "no"):
            return out == "yes"
    except (OSError, subprocess.TimeoutExpired):
        pass
    return None


# Which keys the kernel holds down on an input device (EVIOCGKEY).
def _eviocgkey(length):
    return (2 << 30) | (length << 16) | (ord("E") << 8) | 0x18


def held_keys(names=("Tailview keyboard", "kanata")):
    found = []
    for event in sorted(glob.glob("/sys/class/input/event*")):
        try:
            with open(os.path.join(event, "device/name")) as f:
                name = f.read().strip()
        except OSError:
            continue
        if not any(wanted.lower() in name.lower() for wanted in names):
            continue
        node = "/dev/input/" + os.path.basename(event)
        entry = {"device": name, "node": node}
        try:
            fd = os.open(node, os.O_RDONLY | os.O_NONBLOCK)
            try:
                buf = bytearray(96)
                fcntl.ioctl(fd, _eviocgkey(len(buf)), buf)
            finally:
                os.close(fd)
            entry["held"] = [i for i in range(len(buf) * 8) if buf[i // 8] >> (i % 8) & 1]
        except OSError as error:
            entry["error"] = str(error)
        found.append(entry)
    return found


class Agent:
    def __init__(self):
        self.hypr = Hyprland()
        self.dir = os.environ.get("TVSTRESS_DIR", HERE)
        self.watch = None

    # Looking.

    def op_hello(self, req):
        return {"pid": os.getpid(), "time": time.time(), "lua": self.hypr.lua, "hyprland": self.hypr.folder,
                "host": socket.gethostname(), "viewer_hosts": self._host_pids()}

    def op_time(self, req):
        return time.time()

    def _host_pids(self):
        out = subprocess.run(["pgrep", "-f", "tailview host"], capture_output=True, text=True).stdout
        return [int(p) for p in out.split() if p.strip().isdigit() and int(p) != os.getpid()]

    def op_state(self, req):
        h = self.hypr
        monitors = h.json("monitors")
        by_id = {m["id"]: m["name"] for m in monitors}
        clients = h.json("clients")
        active = h.json("activewindow") or {}
        cursor = h.json("cursorpos")
        layers = h.json("layers")
        result = {
            "time": time.time(),
            "monitors": [{
                "name": m["name"], "id": m["id"], "x": m["x"], "y": m["y"], "width": m["width"],
                "height": m["height"], "scale": m["scale"], "focused": m.get("focused"),
                "dpms": m.get("dpmsStatus"), "workspace": workspace_name(m.get("activeWorkspace", {})),
                "workspace_id": (m.get("activeWorkspace") or {}).get("id"), "reserved": m.get("reserved"),
            } for m in monitors],
            "active": {
                "address": active.get("address"), "class": active.get("class"),
                "title": (active.get("title") or "")[:60],
                "monitor": by_id.get(active.get("monitor"), active.get("monitor")),
                "workspace": workspace_name(active.get("workspace", {})),
            } if active.get("address") else None,
            "cursor": cursor,
            "clients": [{
                "address": c["address"], "class": c.get("class"), "title": (c.get("title") or "")[:60],
                "monitor": by_id.get(c.get("monitor"), c.get("monitor")),
                "workspace": workspace_name(c.get("workspace", {})), "at": c.get("at"), "size": c.get("size"),
                "pid": c.get("pid"), "floating": c.get("floating"), "fullscreen": c.get("fullscreen"),
            } for c in clients],
            "layers": {
                name: [{"namespace": l.get("namespace"), "level": level}
                       for level, items in (info.get("levels") or {}).items() for l in items]
                for name, info in layers.items()
            },
        }
        if req.get("locked", True):
            result["locked"] = is_locked()
        return result

    def op_focus(self, req):
        """The cheap look before typing: what has the keys, and which layers sit on a monitor."""
        h = self.hypr
        active = h.json("activewindow") or {}
        monitors = {m["id"]: m["name"] for m in h.json("monitors")}
        layers = h.json("layers")
        monitor = req.get("monitor")
        busy = []
        for level, items in ((layers.get(monitor) or {}).get("levels") or {}).items():
            # What lies under the windows, such as a wallpaper, takes no keys from them.
            if int(level) < 2:
                continue
            for layer in items:
                if layer.get("namespace") not in PASSIVE_LAYERS:
                    busy.append(layer.get("namespace"))
        return {
            "address": active.get("address"), "class": active.get("class"),
            "monitor": monitors.get(active.get("monitor"), active.get("monitor")),
            "layers": busy, "cursor": h.json("cursorpos"), "time": time.time(),
        }

    def op_binds(self, req):
        return [{"modmask": b.get("modmask"), "key": b.get("key"), "keycode": b.get("keycode"),
                 "submap": b.get("submap") or "", "mouse": b.get("mouse"),
                 "description": b.get("description")} for b in self.hypr.json("binds")]

    def op_locked(self, req):
        return is_locked()

    def op_keys(self, req):
        """Held keys need the input group or root; sudo -n when this user has neither."""
        try:
            entries = held_keys()
            if entries and all("error" not in e for e in entries):
                return entries
        except OSError:
            pass
        out = subprocess.run(["sudo", "-n", sys.executable, os.path.abspath(__file__), "--keys"],
                             capture_output=True, text=True, timeout=10)
        if out.returncode != 0:
            raise RuntimeError("held keys: " + (out.stderr.strip() or "sudo failed"))
        return json.loads(out.stdout)

    # Acting.

    def op_focus_window(self, req):
        address = "address:" + req["address"]
        return self.hypr.dispatch(f"hl.dsp.focus({{ window = {quoted(address)} }})", "focuswindow " + address)

    def op_focus_monitor(self, req):
        return self.hypr.dispatch(f"hl.dsp.focus({{ monitor = {quoted(req['monitor'])} }})",
                                  "focusmonitor " + req["monitor"])

    def op_move_window(self, req):
        address = "address:" + req["address"]
        workspace = str(req["workspace"])
        return self.hypr.dispatch(
            f"hl.dsp.window.move({{ workspace = {quoted(workspace)}, window = {quoted(address)} }})",
            f"movetoworkspacesilent {workspace},{address}")

    def op_empty_workspace(self, req):
        """Shows a workspace with no window but the test's own on a monitor, so nobody's window is in the way."""
        mine = set(req.get("mine") or ())
        taken = {(c.get("workspace") or {}).get("id") for c in self.hypr.json("clients") if c["address"] not in mine}
        monitor = next(m for m in self.hypr.json("monitors") if m["name"] == req["monitor"])
        was = free = monitor["activeWorkspace"]["id"]
        while free in taken:
            free += 1
        if free != was:
            self.op_focus_monitor(req)
            self.hypr.dispatch(f"hl.dsp.focus({{ workspace = {quoted(str(free))} }})", f"workspace {free}")
        return {"was": was, "now": free}

    def op_close_window(self, req):
        address = "address:" + req["address"]
        return self.hypr.dispatch(f"hl.dsp.window.close({{ window = {quoted(address)} }})",
                                  "closewindow " + address)

    def op_cursor(self, req):
        x, y = int(req["x"]), int(req["y"])
        return self.hypr.dispatch(f"hl.dsp.cursor.move({{ x = {x}, y = {y} }})", f"movecursor {x} {y}")

    def op_launch_sink(self, req):
        """Opens a terminal that logs every byte it gets, on a monitor's workspace."""
        name = req["name"]
        cls = SINK_PREFIX + name
        log = os.path.join(self.dir, name + ".log")
        terminal = req.get("terminal") or "alacritty"
        command = f"{terminal} --class {cls} -e python3 {os.path.join(self.dir, 'sink.py')} {log}"
        before = {c["address"] for c in self.hypr.json("clients")}
        self.op_focus_monitor({"monitor": req["monitor"]})
        self.hypr.dispatch(f"hl.dsp.exec_cmd({quoted(command)})", "exec " + command)
        deadline = time.time() + float(req.get("timeout", 10))
        while time.time() < deadline:
            for c in self.hypr.json("clients"):
                if c.get("class") == cls and c["address"] not in before:
                    return {"address": c["address"], "class": cls, "log": log, "pid": c.get("pid")}
            time.sleep(0.1)
        raise RuntimeError(f"no {cls} window appeared")

    def op_sink_read(self, req):
        path = os.path.join(self.dir, req["name"] + ".log")
        offset = int(req.get("offset", 0))
        try:
            with open(path, "rb") as f:
                f.seek(offset)
                data = f.read()
        except FileNotFoundError:
            return {"lines": [], "offset": offset}
        # Only whole lines; a half-written one waits for the next read.
        end = data.rfind(b"\n") + 1
        lines = []
        for line in data[:end].decode(errors="replace").splitlines():
            stamp, _, rest = line.partition(" ")
            try:
                lines.append([float(stamp), rest])
            except ValueError:
                continue
        return {"lines": lines, "offset": offset + end}

    def op_shot(self, req):
        """The monitor's picture, as a small JPEG in base64."""
        env = dict(os.environ)
        env.setdefault("WAYLAND_DISPLAY", req.get("display") or "wayland-1")
        out = subprocess.run(["grim", "-t", "jpeg", "-q", "70", "-s", str(req.get("scale", 0.5)),
                              "-o", req["monitor"], "-"], capture_output=True, env=env, timeout=10)
        if out.returncode != 0:
            raise RuntimeError("grim: " + out.stderr.decode(errors="replace").strip())
        return base64.b64encode(out.stdout).decode()

    def op_journal(self, req):
        since = req.get("since")
        lines = []
        for pid in self._host_pids():
            command = ["journalctl", "--user", f"_PID={pid}", "--no-pager", "-o", "short-iso-precise"]
            if since:
                command += ["--since", "@" + str(int(since))]
            out = subprocess.run(command, capture_output=True, text=True, timeout=10).stdout
            lines += out.splitlines()[-int(req.get("lines", 200)):]
        return lines

    def op_remappers(self, req):
        """The running key remappers' process ids, and the time here."""
        pids = {}
        for name in REMAPPERS:
            out = subprocess.run(["pgrep", "-x", name], capture_output=True, text=True).stdout
            found = sorted(int(p) for p in out.split() if p.isdigit())
            if found:
                pids[name] = found
        return {"time": time.time(), "pids": pids}

    def op_remapper_log(self, req):
        """What the remappers' services said since a time on this host's clock: errors, exits, starts."""
        lines = []
        for name in req.get("names") or REMAPPERS:
            for scope in ([], ["--user"]):
                command = ["journalctl", *scope, "-u", name, "--no-pager", "-o", "short-iso-precise"]
                if req.get("since"):
                    command += ["--since", "@" + str(int(req["since"]))]
                try:
                    out = subprocess.run(command, capture_output=True, text=True, timeout=10).stdout
                except subprocess.TimeoutExpired:
                    continue
                lines += [line for line in out.splitlines()
                          if not line.startswith("-- ") and REMAPPER_NEWS.search(line) and line not in lines]
        return sorted(lines)[-int(req.get("lines", 40)):]

    # Watching, for windows.py: what changed on the desktop, and when.

    def op_watch_start(self, req):
        """Notes every change of the windows, the focus, the pointer and a monitor's workspace, as it happens."""
        self.op_watch_stop({})
        self.watch = {"on": True, "entries": [], "slowest": 0.0}
        threading.Thread(target=self._watch, args=(self.watch, req["monitor"]), daemon=True).start()
        deadline = time.time() + 5
        while not self.watch["entries"] and time.time() < deadline:
            time.sleep(0.01)
        return len(self.watch["entries"])

    def _watch(self, watch, monitor):
        h, before = self.hypr, None
        while watch["on"]:
            began = time.time()
            try:
                clients = h.json("clients")
                active = (h.json("activewindow") or {}).get("address")
                cursor = h.json("cursorpos")
                screen = next((m for m in h.json("monitors") if m["name"] == monitor), {})
            except (OSError, ValueError):
                time.sleep(0.05)
                continue
            now = {"windows": {c["address"]: [c["at"], c["size"], workspace_name(c.get("workspace", {}))]
                               for c in clients},
                   "active": active, "cursor": [cursor["x"], cursor["y"]],
                   "workspace": workspace_name(screen.get("activeWorkspace", {})),
                   "screen": screen and [screen["x"], screen["y"], screen["width"] / screen["scale"],
                                        screen["height"] / screen["scale"]]}
            watch["slowest"] = max(watch["slowest"], time.time() - began)
            if now != before:
                before = now
                watch["entries"].append(dict(now, t=time.time(), n=len(watch["entries"])))
            time.sleep(0.002)

    def op_watch_read(self, req):
        entries = self.watch["entries"]
        return entries[-1:] if req.get("last") else entries[int(req["after"]) + 1:]

    def op_watch_stop(self, req):
        """Ends the watch; the longest the desktop took to answer, in seconds."""
        if self.watch:
            self.watch["on"] = False
            return self.watch["slowest"]

    def op_launch(self, req):
        """Opens a terminal that runs one of the programs in show.py on a monitor, with the keys going to it unless focus is false."""
        name = req["name"]
        cls = SINK_PREFIX + name
        command = f"alacritty --class {cls} -e python3 {os.path.join(self.dir, 'show.py')} {name}"
        self.op_focus_monitor({"monitor": req["monitor"]})
        self.hypr.dispatch(f"hl.dsp.exec_cmd({quoted(command)})", "exec " + command)
        deadline = time.time() + 10
        while time.time() < deadline:
            for c in self.hypr.json("clients"):
                if c.get("class") == cls:
                    if req.get("focus", True):
                        self.op_focus_window({"address": c["address"]})
                    return {"address": c["address"], "at": c["at"], "size": c["size"]}
            time.sleep(0.05)
        raise RuntimeError(f"no {cls} window appeared")

    def op_close(self, req):
        for c in self.hypr.json("clients"):
            if c.get("class") == SINK_PREFIX + req["name"]:
                self.op_close_window({"address": c["address"]})

    def op_window(self, req):
        for c in self.hypr.json("clients"):
            if c["address"] == req["address"]:
                return {"at": c["at"], "size": c["size"], "title": c.get("title")}

    def op_thumb(self, req):
        """The monitor's picture, small, as a PPM in hex."""
        env = dict(os.environ)
        env.setdefault("WAYLAND_DISPLAY", "wayland-1")
        out = subprocess.run(["grim", "-t", "ppm", "-s", "0.25", "-o", req["monitor"], "-"], capture_output=True,
                             env=env, timeout=10)
        if out.returncode != 0:
            raise RuntimeError("grim: " + out.stderr.decode(errors="replace").strip())
        return out.stdout.hex()

    def op_cleanup(self, req):
        closed = []
        for c in self.hypr.json("clients"):
            if (c.get("class") or "").startswith(SINK_PREFIX):
                try:
                    self.op_close_window({"address": c["address"]})
                    closed.append(c["address"])
                except RuntimeError:
                    pass
        return closed


def serve():
    agent = Agent()
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        req = json.loads(line)
        reply = {"id": req.get("id")}
        try:
            reply["result"] = getattr(agent, "op_" + req["op"])(req)
            reply["ok"] = True
        except Exception as error:  # Every failure goes back as an answer.
            reply["ok"] = False
            reply["error"] = f"{type(error).__name__}: {error}"
        sys.stdout.write(json.dumps(reply) + "\n")
        sys.stdout.flush()


if __name__ == "__main__":
    if sys.argv[1:] == ["--keys"]:
        print(json.dumps(held_keys()))
    else:
        serve()

