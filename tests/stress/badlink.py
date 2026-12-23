#!/usr/bin/env python3
"""Makes the connection to a Tailview host bad on purpose, and checks that the
viewer notices and gets over it.

Runs "tailview probe" against the host, finds the UDP port the host's side
of that one session uses, and has tc netem on the host slow down or drop
what the host sends from that port only, in phases: fine, lossy as Wi-Fi is,
slow, blackouts of 3 and 4 seconds, a long blackout. Nothing else on the host's network is
touched, and the host's network is put back as it was when this ends,
however it ends. Then it lays what was done beside what the viewer noticed,
and checks:

- lossy: lost packets came again, so the viewer had nothing to say
- slow: the viewer said the link was slow
- the short blackouts: the viewer said it stalled, and got over it without
  starting over or calling the link slow after
- the long blackout: the viewer said it stalled, then started over, and
  watched again

The host needs "sudo -n tc" and ssh access. Its screen should be awake, or
--wake keeps it so by nudging the pointer, which types nothing.
"""

import argparse
import json
import re
import shlex
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

# What each phase does to what the host sends, and for how long.
PHASES = [
    ("fine", "delay 0ms loss 0%", 6),
    ("lossy", "loss 4%", 12),
    ("fine", "delay 0ms loss 0%", 4),
    ("slow", "delay 300ms", 10),
    ("fine", "delay 0ms loss 0%", 6),
    ("short blackout", "loss 100%", 3),
    ("fine", "delay 0ms loss 0%", 8),
    ("4 s blackout", "loss 100%", 4),
    ("fine", "delay 0ms loss 0%", 8),
    ("long blackout", "loss 100%", 12),
    ("fine", "delay 0ms loss 0%", 10),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", required=True, help="the host, as Tailscale names it")
    parser.add_argument("--port", type=int, default=7450, help="the host's Tailview port")
    parser.add_argument("--ssh", help="how ssh reaches the host, when not by --host")
    parser.add_argument("--iface", default="tailscale0", help="the host's interface to the viewer")
    parser.add_argument("--screen", default="1280x800", help="the screen the host makes for the probe")
    parser.add_argument("--wake", type=float, default=2, help="nudge the pointer this often, 0 for never")
    parser.add_argument("--tailview", default=str(ROOT / "build" / "tailview"), help="the tailview to run")
    args = parser.parse_args()
    ssh = args.ssh or args.host

    def on_host(command, check=True):
        return subprocess.run(["ssh", ssh, command], capture_output=True, text=True, check=check, timeout=20)

    total = sum(seconds for _, _, seconds in PHASES) + 15
    command = [args.tailview, "probe", f"http://{args.host}:{args.port}", "--screen", args.screen, "-s", str(total)]
    if args.wake > 0:
        command += ["--wake", str(args.wake)]
    started = time.monotonic()
    probe = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    port = threading.Event()
    found = {}

    def read():
        for line in probe.stderr:
            print(f"  viewer {time.monotonic() - started:6.1f}s  {line.rstrip()}", flush=True)
            match = re.search(r"Connected from \S+ \(\w+\) to \S+:(\d+) \(", line)
            if match and "port" not in found:
                found["port"] = int(match.group(1))
                port.set()

    reader = threading.Thread(target=read, daemon=True)
    reader.start()
    if not port.wait(30):
        probe.kill()
        sys.exit("The probe never connected.")

    tc = "sudo -n tc"
    dev = shlex.quote(args.iface)
    cleaned = threading.Event()

    def clean():
        if not cleaned.is_set():
            cleaned.set()
            on_host(f"{tc} qdisc del dev {dev} root 2>/dev/null; true", check=False)

    def stop(*_):
        clean()
        probe.kill()
        sys.exit(1)

    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, stop)
    # Four bands: what the system sends goes in the first three as before, and
    # only this session's port in the fourth, where netem is.
    setup = (f"{tc} qdisc add dev {dev} root handle 1: prio bands 4 priomap 1 2 2 2 1 2 0 0 1 1 1 1 1 1 1 1 && "
             f"{tc} qdisc add dev {dev} parent 1:4 handle 40: netem delay 0ms && "
             f"{tc} filter add dev {dev} parent 1: protocol ip prio 1 u32 match ip sport {found['port']} 0xffff "
             f"flowid 1:4")
    done = []
    try:
        result = on_host(setup, check=False)
        if result.returncode:
            sys.exit(f"tc on the host failed: {result.stderr.strip()}")
        print(f"Slowing what the host sends from port {found['port']} on {args.iface}", flush=True)
        for name, netem, seconds in PHASES:
            on_host(f"{tc} qdisc change dev {dev} parent 1:4 handle 40: netem {netem}")
            begin = time.monotonic() - started
            print(f"phase {begin:6.1f}s  {name} ({netem}) for {seconds} s", flush=True)
            time.sleep(seconds)
            done.append((name, begin, time.monotonic() - started))
    finally:
        clean()

    out, _ = probe.communicate(timeout=total + 30)
    reader.join(5)
    try:
        summary = json.loads(out)
    except json.JSONDecodeError:
        sys.exit(f"The probe said no JSON: {out!r}")

    # The probe's times count from its own start, a moment after ours.
    events = []
    for entry in summary.get("links", []):
        seconds = entry["ms"] / 1000
        if "link" in entry:
            events.append((seconds, "link", entry["link"]))
        elif "state" in entry:
            events.append((seconds, "state", entry["state"]))
    print("\nWhat the viewer noticed:")
    for seconds, kind, what in events:
        print(f"  {seconds:6.1f}s  {kind} {what}")

    def window(name):
        return next((begin, end) for phase, begin, end in done if phase == name)

    def seen(kind, what, begin, end):
        return [s for s, k, w in events if k == kind and w == what and begin <= s <= end]

    checks = []
    begin, end = window("lossy")
    troubles = [what for s, kind, what in events if kind == "link" and what != "fine" and begin <= s <= end + 1]
    checks.append(("the lossy stretch went by unseen", not troubles))
    begin, end = window("slow")
    checks.append(("the viewer said the link was slow while it was", bool(seen("link", "slow", begin, end + 1))))
    for name in ("short blackout", "4 s blackout"):
        begin, end = window(name)
        checks.append((f"the {name} showed as a stall", bool(seen("link", "stalled", begin, end + 1))))
        checks.append(("and passed without starting over", not seen("state", "Reconnecting", begin, end + 4)))
        checks.append(("and wasn't taken for slowness after", not seen("link", "slow", begin, end + 6)))
    begin, end = window("long blackout")
    checks.append(("the long blackout showed as a stall", bool(seen("link", "stalled", begin, end))))
    restarts = seen("state", "Reconnecting", begin, end + 2)
    checks.append(("and the viewer started over", bool(restarts)))
    checks.append(("and watched again", bool(restarts) and bool(seen("state", "Streaming", restarts[0], 1e9))))
    checks.append(("the probe ended without an error", "error" not in summary))
    print()
    for what, ok in checks:
        print(f"  {'ok  ' if ok else 'FAIL'}  {what}")
    print(f"\nRound trip {summary.get('pingMs')} ms (best {summary.get('bestPingMs')} ms), "
          f"{summary.get('reconnects', 0)} restarts, {summary.get('lost')} packets lost for good")
    sys.exit(0 if all(ok for _, ok in checks) else 1)


if __name__ == "__main__":
    main()
