# Tailview

![Tailview listing the displays of three computers on a tailnet](docs/screenshot.png)

Tailview shows another computer's screen in a window of its own and lets you work it with your keyboard and mouse, over Tailscale. One native app does both sides: `tailview` is the viewer, and `tailview host` shares the computer it runs on. Only devices signed in to the same Tailscale account get in, so there are no passwords, tokens, or ports to open. It shows and works the Android phones and tablets on your tailnet too, with no app to install on them.

## Share a computer

Run `tailview host` inside the desktop session of the computer to share. It prints what it shares:

```
Sharing DP-1 3840×2160 on port 7450 as studio.
Encoding H265 and H264 on /dev/dri/renderD128 (VA-API).
```

To share from login on, run it as a systemd user service, in `~/.config/systemd/user/tailview-host.service`:

```ini
[Unit]
Description=Share this computer's screens with Tailview
After=graphical-session.target
PartOf=graphical-session.target

[Service]
ExecStart=%h/.local/bin/tailview host
Restart=on-failure

[Install]
WantedBy=graphical-session.target
```

Then `systemctl --user enable --now tailview-host`.

The host listens on port 7450. For each request it asks `tailscale whois` who is calling, and answers only devices of the account its own computer is signed in to; anyone else, including the local network, gets a 403 saying why. The answer is kept for ten minutes, so a device removed from the account is turned away within ten minutes. `tailview host --help` lists its options: another port, one address to listen on, the name viewers see, and which GPU encodes.

A host needs a wlroots desktop such as Hyprland, which lets programs copy the screen and type and point on it, a GPU that encodes H.265 or H.264 through VA-API or Vulkan, and the `tailscale` command. With several GPUs, it encodes on a dedicated card, like an NVIDIA one, before the one built into the processor, whichever of them draws the desktop. When the card can't, say because a language model fills its memory, that session goes on with the next one. `--render-node` names one instead, and `tailview gpus` tries each one and prints what it encodes.

Viewers' keys are typed on a keyboard the host makes in the kernel, through `/dev/uinput`, so a key remapper on the host, such as Kanata or keyd, maps them as it maps the host's own keys. Most systems let only root make one. This udev rule, in `/etc/udev/rules.d/70-tailview-uinput.rules`, lets the person at the screen make one too, as Steam's rule does for game controllers:

```
KERNEL=="uinput", SUBSYSTEM=="misc", TAG+="uaccess", OPTIONS+="static_node=uinput"
```

Without it, the host types on the desktop's virtual keyboard, which goes past any remapper, and says so when it starts.

## Watch one

Open Tailview from the app launcher (Super + Space). It asks `tailscale status` which of your computers are online and lists each one sharing its screen, with its displays, the main one first. Pick a display and press Return.

A host on Hyprland lists "A screen of its own" first. Watching it, the host makes a screen just for this window: as many pixels as the window has, at this computer's scale and refresh rate, so the picture is pixel for pixel with no black bars, and text comes out the size it is here. Full screen, the remote desktop takes the exact shape of this one. Resize the window and the screen follows, and the remote desktop lays itself out again. While someone watches it, the host's own monitors mirror it, so whoever sits there sees the same thing, with the window last in use in front; they get their settings, the window last in use, and the pointer back when the viewer leaves. A second viewer gets a screen of their own, which nothing mirrors. A host without a monitor works the same way, which is how to use a headless computer at the viewer's size.

Add a host the tailnet list doesn't show, such as one on another port, with A: its name or address on your tailnet, like `studio` or `http://studio:7460`. Hosts added by hand are kept in `~/.config/tailview/hosts.conf`.

| Key | Does |
| --- | --- |
| Up, Down | Pick a display |
| Return, Space | Watch it |
| Esc | Stop connecting |
| A | Add a host by its address |
| Delete | Remove a host added by hand |
| R | Look for hosts again |
| ? | Show or hide the shortcuts |
| Q | Quit |

While watching, every key goes to the remote computer except these, pressed with Caps Lock held:

| Key | Does |
| --- | --- |
| Caps + Return | Give this computer its shortcuts back, or send them again |
| Caps + F | Full screen |
| Caps + Q | Disconnect |
| Caps + M | Leave the sound to the computer you watch, or play it here again |
| Caps + S | Show or hide the numbers: codec, size, frame rate, bitrate, round trip, how long keys take there and back, decode time, and lost packets |

Caps Lock still works on the remote computer, also where a remapper there makes it Escape or a modifier: Tailview sends it along with the first key that isn't one of these, or when you let go of it after a tap. Held on its own and let go of, it does nothing.

`~/.config/tailview/shortcuts.conf` sets other keys, with a line for each one to change. `none` turns one off, and the remote computer gets its keys:

```ini
shortcuts-here=Ctrl+Alt+Z
full-screen=Caps+F
disconnect=Caps+Backspace
sound=Caps+U
numbers=none
```

A shortcut is one key with any of Caps, Ctrl, Alt, Shift, and Super before it. The next session goes by what the file says then, and `?` in the list shows what is set. Where nothing remaps Caps Lock on this computer, pressing it for a shortcut also turns capitals on or off here; the ones with Ctrl or Alt don't.

Super chords, Super+Tab included, reach the remote desktop because Tailview asks Hyprland to stop acting on its own shortcuts while the window has focus. Only a binding made to ignore that request still acts here. Caps + Return hands the shortcuts back to Hyprland without disconnecting, to switch workspaces while the picture keeps coming. If a launcher or switcher takes the keys from the window anyway, the keys you were holding are let go of on the remote computer.

A key remapper on this computer, such as Kanata or keyd, should leave Tailview's window alone, so each key reaches the remote computer as you pressed it and the remote's own remapper maps it. Otherwise both computers map each key, one after the other. With Kanata, that takes a layer that maps every key to itself, switched to while a window with the app ID `tailview` has focus. While this computer has its shortcuts back, the window's title starts with `⌂ `, so the remapper can bring back the ones it makes itself.

### Sound

What the computer you watch plays comes out of this one. While someone watches it, its desktop plays to a speaker called Tailview, so its own speakers are quiet; when the last viewer leaves, it goes back to the one it had. That takes three seconds, so a viewer that reconnects doesn't make it switch twice, or some twenty when the viewer dies without a goodbye. Tailview's speaker has a volume of its own there, which the desktop remembers, and the volume keys, going to that computer like every other key, change it.

Caps + M leaves the sound to the computer itself, for as long as you watch, and takes it again. Someone at the computer can also pick another output there, which stays picked. Two windows on one computer play the sound once, and two computers that watch the same one each play it.

Both sides need PipeWire, which Omarchy and most desktops have. A host started with `--no-sound` keeps its sound to itself.

### Clipboard

What is copied on either computer can be pasted on the other, for as long as you watch: text, its formatting as HTML, and pictures such as screenshots. The newest copy counts, whoever made it. What is on this computer's clipboard when you open Tailview counts as copied then, so you can copy something here, open the other computer, and paste it there. What came from the other computer can still be pasted after you close the window.

A password that its program marks as one, as KeePassXC does, goes along marked, so a clipboard history can leave it out. It leaves the other computer's clipboard when its program takes it off this one's, and when you stop watching. While the host is locked, what is on its clipboard stays there.

Copied files don't go along, and neither does anything larger than 32 MB. Both desktops have to let programs at the clipboard in the background (`ext-data-control`), as Hyprland, Sway, and KDE Plasma do and GNOME doesn't. A host started with `--no-clipboard` keeps its clipboard to itself.

## Watch an Android device

Android phones and tablets that are online on your tailnet are in the list as well. Tailview reaches them with Android's own remote access for developers, wireless debugging, so the device needs nothing but Tailscale and that setting, and this computer needs the `adb` command (`android-tools` on Arch). Android 11 or later has wireless debugging.

The first time, on the device:

1. In Settings, under About phone, tap Build number seven times. That turns on Developer options.
2. Under Developer options, turn on Wireless debugging and tap it to open its page.
3. Pick the device in Tailview. When it asks for a code, tap Pair device with pairing code on that page and type the six digits.

From then on the device knows this computer, and a pick in the list is enough while wireless debugging is on. Android turns it off when the device restarts or leaves its Wi-Fi network; a Quick settings tile for it, under Developer options, turns it back on. To do without Wi-Fi, tick "Keep it reachable without Wi-Fi" along with the code: until the device restarts, it then listens on adb's fixed port, 5555, on every network it joins, for computers it knows. That turns on its USB debugging too.

"Android screen" is what the device shows. "A screen of its own", from Android 10 on, is one more screen made for this window, at its size and scale, that apps open on while the device goes on showing what it did.

| On this computer | On the device |
| --- | --- |
| Left button, drag | A finger |
| Ctrl + drag | Two fingers, to zoom and turn |
| Wheel | Scrolls |
| Right button | Back |
| Middle button | Home |
| Forward button | Recent apps |
| Keys | A keyboard plugged into the device, with the layout set there |
| Any click or key while its screen is asleep | Wakes it |

Text copied on either can be pasted on the other. The device gets what was copied here when you use its window, since Android shows on its screen what is put on its clipboard.

## When the picture stops

While you watch, the host sends a heartbeat twice a second, saying how many pictures it has sent and whether its session is locked and its screen asleep, and the viewer pings it every second on the channel the keys take. So a picture that holds still has a reason, and a notice over it says which:

| Notice | Means |
| --- | --- |
| No answer from *host* for *n* s | Nothing from the host for longer than its heartbeats ever take on this connection. Keys and clicks made meanwhile are left out, so they don't all land at once later; keys and buttons the host already has down are still let go of. A notice says how many were left out. After six seconds the viewer starts the session over, which takes under a second and keeps a screen of its own as it was. |
| The picture from *host* got lost | The host sent pictures that never showed; the viewer asks for a fresh one every second, and after five seconds without starts the session over, which keeps a screen of its own as it was. |
| The screen on *host* is asleep | The host's screen is off, so it sends no pictures. Moving the pointer wakes a computer's; an Android device's takes a click or a key. A screen that is asleep when you start watching opens without a picture. |
| The connection to *host* is slow | Keys take well longer there and back than this connection's best, or more packets are lost than it usually loses. |
| *host* is locked | The host's session is locked. |
| What you type goes to another screen on *host* | Something on the host gave another of its screens the keys, such as a shortcut there or whoever sits at it. A click in the picture brings them back. |

The host types each key and click as soon as it comes, in order. Keys that the network delivers late and all at once keep the time that was between them, up to 20 ms, so the host's key remapper still tells a sequence of keys from keys pressed together, and a click or move right behind a key waits five milliseconds for the remapper to pass the key on, so it can't act before the key; nothing else waits.

Both sides keep a log in `~/.local/state/tailview/`: `viewer.log` on the viewer, `host.log` on the host, which also goes to the service's journal (`journalctl --user -u tailview-host`). Each is kept under 8 MB, with the one before it as `.1`. A session's lines start with the same tag on both computers, the first eight characters of its id, so `grep` for the tag on each to put the two sides together. They say how the connection went (its states, the network path, every change of notice and why, heartbeats that came late, keyframes asked for, resizes and how long they took), what the host's desktop did (locked, unlocked, screens asleep or awake, its own loop held up), and every ten seconds the numbers: pictures, bitrate, packets lost and recovered, round trips, and the keys the host paced or its desktop refused. `TAILVIEW_DEBUG=1` adds Qt's debug messages.

## How it works

The two sides speak WebRTC. The viewer posts an offer to the host's `/api/offer`, the host answers with a video track and data channels for input, and the picture flows directly between the two computers over Tailscale. `GET /api/status` lists the host's displays and codecs, which is how the viewer finds hosts.

On the host, the screen goes from the compositor to the network without the CPU touching a pixel:

- The compositor copies each changed frame into a GPU buffer (wlr-screencopy into a dmabuf), with the pointer drawn in.
- The GPU scales it to fit the viewer's screen, converts it to YUV, and encodes it as H.265 or H.264: through VA-API, or through Vulkan where VA-API doesn't encode, as on NVIDIA's cards. A card reads the copy straight from the memory of the GPU that draws the desktop, so the CPU never touches a pixel. With VA-API, Tailview tries the GPU's fixed-function encoder first, which keeps up with a 60 Hz screen where the shader-assisted one does a third of that, and falls back on GPUs without one.
- When encoding takes longer than a frame, the next copy starts while the current frame encodes.
- Each viewer's copying and encoding runs in a process of its own (`tailview-screen`), since a graphics driver keeps the memory it took until its process ends. When a driver crashes, the host starts that process again on the next GPU, and the viewer stays connected.
- [libdatachannel](https://github.com/paullouisageneau/libdatachannel) packs the frames into RTP, resends packets the viewer reports lost, and makes a fresh keyframe when the viewer asks for one.
- Keys arrive as physical key codes. The host types them on a kernel keyboard of its own for each viewer, which its key remapper and its layout treat as one more keyboard. Without access to `/dev/uinput`, it types them on a virtual keyboard that carries the desktop's own keymap, so the layout still decides what they type. Pointer moves, clicks, and wheel turns go through a virtual pointer.
- A desktop has one keyboard focus for all its screens. So that each of several windows types on the screen it shows, the host gives that screen the focus when its window gets the keyboard, and before the first key from it after another one typed. When a screen goes, its viewer gone, the desktop puts another in use, and the host gives the focus back to the screen that had it.
- The host's pointer follows the viewer's only when the viewer's moves. A shortcut that gives another window the keys takes the desktop's pointer along; a viewer that repeated where its own rests would bring it back, and on a desktop where the keys follow the pointer, the keys with it. After a key, and when the focus or the screens change, the host asks Hyprland where its pointer is and tells the viewer if the desktop moved it.
- Keys, clicks, and the host's heartbeats go on a reliable data channel (SCTP). Its resends wait twice as long each time nothing answers, up to ten seconds by default, which after an outage of a few seconds held the keys back for seconds more while the picture moved again. Both sides cap the wait at a second, so keys flow again within a second of the network coming back. A single lost key is sent again after 50 ms on a quick connection, where the default would hold it for 200.

Hyprland paints a window with a `no_screen_share` rule, as desktops give password managers, black in every copy of the screen, and the viewer's picture is one. So that whoever watches can use such a window, the host lifts the rule for the windows on a screen while someone watches it, and gives it back when the window leaves that screen, the viewer leaves, or the host stops. It lists what it lifted in Hyprland's own folder, so if the host dies, the next one gives the rule back.

What is copied goes on a data channel of its own. Each side says when something is copied there, with an id and how long ago, and the other one asks for it if what it has is older. A clip goes in pieces of 16 KB, a few at a time: as soon as they take 10 ms longer than the quickest one, fewer go at once, so a large picture never fills the connection and the keys don't wait behind it. What Tailview puts on a clipboard carries its id (`application/x-tailview-clip`), which every Tailview knows it by, so nothing goes around in circles with several windows open or computers that watch each other. On Wayland, what a program copied goes when that program does; so a viewer that closes leaves what it had put there to `tailview-clipboard`, a small program that ends with the next copy.

The host's speaker is a PipeWire stream that takes sound, which the host makes when the first viewer wants it and sets as the desktop's configured default, since a speaker made with a high priority loses to one the user picked once. The setting it had is put back after. Should the host die, its speaker is gone, and WirePlumber turns to the one it knows from before. The sound goes as Opus at 128 kbit/s, ten milliseconds to a packet, and each packet carries the one before it as well (RFC 2198), so a single lost packet is never missed. While nothing plays, nothing is sent.

A screen of the viewer's own is a headless output Hyprland makes on the host's request socket, `TAILVIEW-1` and up, with a monitor rule set first so it starts at the viewer's size, scale, and refresh rate. Its size is the nearest Hyprland can make, no larger than the window: a whole number of logical pixels at a scale in 120ths, and even pixels for the encoder, within the largest picture the GPU's encoder says it takes. The host's own monitors are the ones the kernel lists as connectors; their settings are saved inside Hyprland while they mirror the screen, so a host that dies still leaves them to the next one to give back. Hyprland applies a monitor's settings on its next frame, so the host waits for each change to show in Hyprland's monitor list, and gives the monitors their settings back before the screen goes: a screen that goes while every other monitor mirrors it leaves Hyprland with no monitor in use, and focusing a window then, as Omarchy does when a monitor goes, crashes Hyprland. Windows are carried by their addresses, which stay the same while Omarchy renumbers workspaces by monitor. A viewer that drops out and reconnects finds its screen, and the windows on it, for as long as the host waits for a dropped viewer.

On the viewer, Tailview's own RTP receiver puts the stream back together, asks for lost packets again, and asks for a keyframe after a loss it can't repair rather than showing a smeared picture. libavcodec decodes each frame with VA-API on the GPU, or on the CPU without one. Pointer moves go on a fast unordered channel, with one resend on the reliable channel when the pointer stops, so the last position always lands; clicks, drags, and keys go on the reliable channel. When the host's desktop moves its pointer, the viewer moves its own to the same place (pointer-warp), so the next touch goes on from where the pointer is seen. The viewer also listens on a Wayland keyboard of its own for the compositor moving the keys away from its window: Qt hears of that only when the window stops being the active one, and a launcher that takes the keys over it doesn't make it stop.

The viewer plays each packet of sound as late as the latest ones of the last ten to twenty seconds needed, from 10 to 120 ms, so it waits hardly at all on a good network and longer on a bad one. What still comes too late is guessed from what was before. The two computers' clocks never run quite alike, so it has PipeWire play up to half a percent faster or slower to stay with the host, too little to hear. After five seconds without sound, the speaker may rest. A computer that is watched itself plays what it watches on its real speaker, past the Tailview one, or two computers watching each other would send the same sound around.

The viewer hands each decoded frame to the compositor where it lies in the GPU's memory, on a surface of its own over the window (a subsurface with a linux-dmabuf buffer, a viewport for its size, and color-representation for its colors). The window then draws only the list and the notices, on the CPU, and never loads OpenGL, which would keep some 100 MB of buffers and shaders. The notices over the picture are small windows over that surface. A compositor that doesn't take the frames, or a GPU that doesn't decode both H.264 and H.265, gets a window drawn with OpenGL, which draws the frames from the same place. Setting `QSG_RHI_BACKEND=opengl` asks for that too.

Tailview is four programs, so each process loads only the libraries it needs. `tailview` is the viewer, and becomes one of the next two when asked: `tailview-host`, which answers viewers and has neither a window nor a codec, and `tailview-screen`, which copies and encodes one screen and has no network. `tailview-clipboard` keeps what was copied once the viewer is closed. Those three are in `libexec/tailview`. The host keeps the `tailview-screen` it came with open, so an update while it runs doesn't mix versions.

They give memory back. Under the picture the viewer's window is black, and the memory Qt keeps for that is emptied once the compositor has copied it; it reads as the same black. When a session ends, the viewer closes its decoder. And three seconds after a program or a session starts, or a session ends, what glibc would keep for the next time goes back to the system, and so does the code of the program and its libraries: most of it ran once, such as the compiler in a graphics driver, and what runs again comes back from the system's file cache. Code a driver wrote to itself stays. Threads share two heaps, where glibc would give each its own, and large blocks stay off them, so a decoder that is replaced leaves no holes.

The encoding process takes only what it uses of a GPU. It loads the Vulkan driver of the GPU that encodes and no other maker's, and opens one queue to convert and one to encode, with the few extensions that takes, where FFmpeg opens all of them, which costs 75 MB with NVIDIA's driver. Intel's driver clears 75 MB of tables for an encoder and uses the first entry, so the pages that still hold zeros go back to the system. The buffers the desktop copies its screen into come from a short-lived process (`tailview-screen buffers`), because making them takes Mesa with its compiler, some 30 MB that it never lets go of; the buffers themselves are the kernel's. A screen that gets smaller goes on with the buffers it has. NVIDIA's driver keeps some hundred bytes of every picture for as long as the GPU is open, which a day of watching makes hundreds of megabytes: once the process has grown by 8 MB, a second encoder opens the GPU anew while the first goes on, and takes over with a keyframe.

Both sides link libav themselves because a remote screen needs one picture out for each frame in, with nothing queued between them; the `ffmpeg` command buffers frames, and every buffered frame is latency. FFmpeg and libdatachannel are fetched at pinned versions and built in. Arch's FFmpeg brings some sixty libraries for codecs Tailview never uses, and each Tailview process would load them all; the one built in has two decoders and six encoders. [A small patch](patches/ffmpeg-memory.patch) keeps it from making tables for decoding on the CPU when the GPU does, and from setting aside three bytes a pixel for an encoded picture. Arch's libdatachannel is older than the media API Tailview uses.

On an Android device runs the server of [scrcpy](https://github.com/Genymobile/scrcpy), which Tailview carries at a pinned version. It copies the 730 KB file there through adb each time and starts it with the rights of adb's shell; the server deletes the file and ends with the connection. It sends the screen as H.264 from the device's own encoder, and Tailview decodes and shows it the way it does a computer's. Touches and keys go back on a second connection, and a third one is asked every second for a line, which tells how the link is doing, and every other second whether the screen is on. Tailview speaks to the local adb server itself, and has it let go of the device afterwards if it wasn't connected to it before.

Wireless debugging listens on a port Android picks anew each time and announces only on the local network, where a tailnet can't hear it. So Tailview tries 5555 and the port that worked last, and then knocks on every port Android picks from, 30000 to 61000, which takes three to seven seconds, and longer when the device is asleep. The port that takes the pairing code is found the same way.

Watching a 1080p screen that never stops changing, the viewer on a MacBook takes 66 MB, libraries it shares with other programs included. The computer it watches, with a GeForce RTX 5070, takes 19 MB for the host and 55 to 65 MB for each viewer's `tailview-screen`.

On a MacBook with Intel Iris Plus graphics, the first picture shows 300 to 550 ms after Return, the host encodes a 2560×1600 frame in about 21 ms, and the viewer decodes a 4K H.265 frame in about 5 ms. A host with a Radeon 610M streams a 1080p screen that never stops changing at about 57 fps, and a 4K one at 30. A GeForce RTX 5070 encodes a 2544×1528 screen drawn by the GPU in the processor in about 5 ms a frame, other work on the card or not.

## Probe

`tailview probe` watches a display without a window and prints what came through as JSON, to check a host, its codecs, or this computer's decoder. It can also type and point, to check input:

```sh
tailview probe http://studio:7450 --seconds 5
tailview probe http://studio:7450 --codec h264 --max 1920x1080 --png /tmp/frame.png
tailview probe http://studio:7450 --point 0.5,0.5 --type 'hello from tailview'
tailview probe http://studio:7450 --screen 1600x1000 --scale 1.25 --resize 1280x800
tailview probe http://studio:7450 --sound /tmp/heard.wav
```

`tailview probe --help` lists its options.

## Build

On Arch, with `qt6-base qt6-declarative qt6-wayland qt6-svg x264 x265 libva libdrm mesa libxkbcommon wayland wayland-protocols libpipewire opus openssl glslang nasm base-devel cmake git` installed:

```sh
bin/build
bin/test
cmake --install build --prefix ~/.local
```

The last line puts Tailview in the app launcher for your user.

## Limits

- No file transfer, for computers and Android devices alike. Android devices share copied text only, and no sound.
- Sound goes one way: the microphone here doesn't reach the computer you watch.
- The viewer is this app only; there is no browser or phone viewer.
- Computers have to run Linux. Sharing also needs a wlroots desktop such as Hyprland and a GPU that encodes through VA-API or Vulkan, so a GNOME or KDE computer can watch but can't share.
- On a computer, a screen of the viewer's own needs Hyprland; other wlroots desktops share their real displays only. Hyprland before 0.57 is spoken to with keywords, which hasn't been tried.
- While someone watches a screen, other programs on the host that copy it also see the windows a rule keeps out of screen captures. Panels and menus with such a rule (layers) stay black.
- The pointer is part of the picture, so it moves at the picture's pace, one round trip behind your hand.

## License

MIT. The scrcpy server it carries for Android devices is under the Apache License 2.0, in [licenses/scrcpy](licenses/scrcpy). FFmpeg, built in with x264 and x265, is under the GNU General Public License, version 2 or later, in [licenses/ffmpeg](licenses/ffmpeg), which a binary of Tailview as a whole comes under too.
