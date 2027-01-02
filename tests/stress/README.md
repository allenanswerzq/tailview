# Tailview stress test

Uses Tailview the way a restless person would, then checks that it keeps up.
It runs a viewer on an agent display of this computer, so your own screen is
left alone. It opens a screen of its own on the host, goes to an empty
workspace there, and places two terminals on it that log every byte they
receive. Then it mixes these things in random order until the time runs out:

- typing, bursts of hundreds of keys, mashing several keys at once, and holding
  keys down so they repeat
  (a burst stands for what the host gets after a network stall: every key
  typed during the stall, all at once)
- navigation keys and Ctrl, Alt and Shift chords
- Super+Space, Super+Alt+Space and Super+Semicolon menus, each opened, moved
  through and closed with Escape
- Super+Tab, Super chords that Kanata turns into Ctrl, and Caps Lock held for
  arrow keys
- pointer glides, clicks, double and triple clicks, drags with and without
  Alt, and smooth and notched scrolling
- moving the focus to another local window and back, sometimes while a key or
  modifier is still held
- Tailview's own chords with Caps Lock: S for the numbers, Return for
  shortcuts, F for fullscreen, which resizes the host's screen, and Q to
  disconnect, after which the harness reconnects

Every 15 seconds it stops and checks six things:

- the viewer still shows the host
- no key is held down on the host's Tailview keyboard or Kanata keyboard
- no key remapper on the host (Kanata, keyd, kmonad or xremap) died or
  restarted; if one did, the check keeps what its service logged
- a typed marker reaches the host's terminal whole, and how long that took
- the picture in the viewer changes
- the pointer lands on the host where the viewer pointed

When a check fails, it saves evidence and checks again after 5 and 15
seconds, so a hiccup can be told apart from a lasting failure. If the failure
lasts, it does what a person would: clicks back into the window, then
reconnects. Typed text is also tracked between checks, so text that arrives
late (a stall) or never arrives is counted.

## Running it

Pick a free agent display (hypr-watch agents) and the host's name as the
viewer lists it:

    tests/stress/stress.py --host HOST \
        --display wayland-agent-NNN --minutes 10

Useful options:

- --ssh NAME when ssh reaches the host under a different name
- --seed N to repeat a run's choices
- --check-every S to change the time between checks
- --stall-ms MS to change how slow counts as a stall
- --out DIR to choose where the records go

By default, records go to ~/.local/state/tailview-stress/DATE-TIME/.

The host needs python3, grim, alacritty and ssh access. Reading held keys
needs the input group or passwordless sudo there. The viewer machine needs
hyprctl, hypr-ui and grim for its agent display.

Leave your own Tailview window alone while a run is going. The host has one
keyboard focus for all of its screens, so your keys could reach the test
terminals, and the test's keys could reach your windows.

It sends nothing while you borrow its agent display, or while someone uses
the host itself: the pointer moving off the test screen, or a window
elsewhere taking the focus. It starts again after 15 quiet seconds
(--quiet), and gives up after 15 minutes (--wait-people).

## What it never does

- Type while the host is locked. Keys sent to a lock screen count as failed
  password attempts, so it waits for someone to unlock it.
- Send input before the viewer has made a new screen on the host. If the row
  it opened shows an existing screen instead, it disconnects and stops.
- Press anything bound in the host's Hyprland. It reads the bindings when it
  starts, checks every chord against them, and for Super chords also checks
  the Ctrl chord that Kanata may turn them into. The menu chords are the only
  exception, and those are always closed with Escape.
- Press Ctrl+Alt with Delete, Backspace or a function key; the terminal keys
  that start search, vi mode, hints or a new window; or anything that pastes
  the clipboard.
- Click in the top 8% of the screen, where the bar is.
- Type or click while a menu or launcher is open on the test screen. It
  closes it with Escape first, and if a window outside the test ends up with
  the focus, it puts the focus back on its terminal.

## What it writes

- summary.txt and summary.json: counts, check results, failures, lost and
  stalled text, and the latency of key to host terminal, key to picture
  change, and pointer error
- events.jsonl: every action and check, with times measured from the start
- failure-NN/: for each failed check, the host's windows, layers, held keys,
  Tailview's journal, and pictures of both the viewer and the host's screen
- host-sink.bin and host-decoy.bin: every byte the host's terminals received
- viewer.log and agent.err: output from the viewer and the host helper

Exit status is 0 when everything passed, 1 when a check failed or text was
lost, and 2 when the run could not start or had to stop.

## The pieces

- stress.py: the runner, on the viewer's machine
- agent.py: copied to the host and run over ssh. It answers questions about
  Hyprland, the lock, held keys, the terminals and the journal, and sends no
  input.
- sink.py: the logging terminal program, run on both machines
- windows.py: the window test, below; show.py is what it has terminals on the
  host show
- wlinput.py: a keyboard and pointer for a Wayland display in plain Python.
  It uses the compositor's own keymap, so keys arrive as a real keyboard's
  would.
- badlink.py: the bad network test, below
- loss.py: the lost pictures test, below
- sound.py: the sound test, below
- clipboard.py: the clipboard test, below

## Moving windows about

stress.py leaves the host's own shortcuts alone. windows.py presses them:

    tests/stress/windows.py --host HOST \
        --display wayland-agent-NNN --seconds 60 --restart

For --seconds it snaps, focuses and sends away windows, changes workspace,
points and types, mixed, with only the short gaps a busy person leaves. A
watcher on the host notes when each thing happened there. Then it goes
through these, one after the other:

- 40 snaps, 11 a second
- windows dragged with Alt and the pointer, which have to stay under it
- focus shortcuts with the pointer resting on the other window: the keys have
  to stay where the shortcut put them, also after a nudge, a click and a
  scroll, and the pointer here has to be where the host's is
- new windows, which have to keep the keys
- the last picture, compared with the host's screen
- the time from a key to the picture that shows it, less the time this test
  takes to look
- how many pictures a second come while the screen never stops changing

It fails when a shortcut did nothing, was undone, or came later than
--late-ms, when shortcuts come later at the end than at the start, when typed
text is lost, when the host's desktop stops answering for half a second, or
when the pictures come later than --seen-ms or fewer than --fps a second. The
last one depends on the host's GPU and on what else it draws, such as an
animated wallpaper; 40 is more than a host that misses every other frame of a
60 Hz screen can reach. --restart then restarts the host's service, expects
the viewer to come back by itself, and does it all again. --only runs some of
the parts, --viewer tries another build of the viewer, and --seed repeats a
run's choices.

The shortcuts are those of the moonpie desktop: Super+Shift+J and K snap,
Super+B then H, J, K or L focuses, and Super+B or Super+Shift with a number
changes workspace. The records, with windows.json for the results, go to
~/.local/state/tailview-stress/windows-DATE-TIME/.

An agent display ignores a viewer that asks to move the pointer, so there the
part with the resting pointer fails after the nudge. Run it in a Hyprland of
its own instead, nested in the agent display with a folder of its own as
XDG_RUNTIME_DIR, and pass --display that one's WAYLAND_DISPLAY.

## A bad network

badlink.py makes the connection to a host bad on purpose and checks that
the viewer notices and gets over it. It runs `tailview probe`, which has
the host make a screen and types nothing, finds the port the host's side of
that one session uses, and has `tc netem` on the host delay or drop what
the host sends from that port only, in phases: fine, 4% of packets lost, 300
ms slower, blackouts of 3 and 4 seconds, and one of 12. It checks that the
viewer had nothing to say about the lost packets, which come again, that it
said the link was slow while it was, that the short blackouts showed as stalls
and passed without starting the session over or being taken for slowness
after, and that the long one showed as a stall, started the session over,
and watched again. Whatever happens, the host's network is put back as it
was when it ends.

    tests/stress/badlink.py --host HOST

--port picks a host on another port, --ssh how ssh reaches it, --iface the
host's interface to this computer (tailscale0), and --wake how often to
nudge the host's pointer so its screen stays awake. The host needs
passwordless `sudo tc` and ssh access. The probe's own log goes to
probe.log in ~/.local/state/tailview, beside the viewer's.

## Lost pictures

loss.py needs no other computer. It shares an agent display, with a window on
it that never holds still, and watches it with tailview probe, over a
network of their own that nothing else is in and that loses packets in
bursts: a third to all of them for up to a second, then a few seconds with
hardly any lost, as Wi-Fi does. No picture may stay lost for longer than
--patience seconds, and the session may not have to start over.

    tests/stress/loss.py --display wayland-agent-NNN \
        --hyprland SIGNATURE-agent-NNN --bursts 40 --seed 2

Give it more than one tailview and they all watch at the same time over the
same link, which shows whether a change made a difference:

    tests/stress/loss.py --display ... --hyprland ... \
        ~/.nix-profile/bin/tailview build/tailview

--verbose adds what each viewer logged. The link needs no root: the test has
a network and mount namespace of its own (unshare).

## Sound

sound.py needs no other computer either, and makes no sound. It runs a host
on one agent display and the real viewer window on another, each with a
PipeWire of its own that has one silent speaker, plays a tone on the host, and
records what the viewer's speaker gets. The tone has to come at its pitch and
without a break, the host's sound has to turn to Tailview and back when it
should, also on Caps+M and when the viewer dies, and both have to get over
their PipeWire starting over. It also prints what sound and picture cost each
side.

    tests/stress/sound.py --host-display wayland-agent-NNN \
        --display wayland-agent-MMM --seconds 60

The viewer's display can't be one you have borrowed, since its window gets no
keys there. --host and --viewer try other builds, and --keep leaves the
recordings and logs in a folder. It needs pipewire, wireplumber, dbus-daemon
and grim.

## The clipboard

clipboard.py needs no other computer either. It copies and pastes with wl-copy
and wl-paste on a host and on the computer that watches it, both ways: text,
HTML, a large picture, one that is too large, files, which stay where they
are, many copies in a row, a password that is cleared again, with one window
open and with two, across a restart of the host, and after the window closed.
It counts how often something is put on each clipboard, so a copy that goes
around in circles shows.

    tests/stress/clipboard.py --host-display wayland-agent-NNN \
        --display wayland-agent-MMM

Agent displays keep programs without the keys away from their clipboard, so
it runs a Hyprland in each of the two and the Tailview in that. Your own
clipboard is never touched. --hyprland picks which Hyprland, --host and
--viewer try another build on one side, and --old is for a version that
didn't share its clipboard yet: the two have to get along, and nothing may
travel. --keep leaves the logs in a folder.
