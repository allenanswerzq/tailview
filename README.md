# Tailview

![Tailview listing the displays of three computers on a tailnet](docs/screenshot.png)

Tailview shows another computer's screen in a window of its own and lets you work it with your keyboard and mouse, over Tailscale. One 3 MB native app does both sides: `tailview` is the viewer, and `tailview host` shares the computer it runs on. Only devices signed in to the same Tailscale account get in, so there are no passwords, tokens, or ports to open.

## Share a computer

Run `tailview host` inside the desktop session of the computer to share. It prints what it shares:

```
Sharing DP-1 3840×2160 on port 7450 as studio, in H265 and H264 from /dev/dri/renderD128.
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

A host needs a wlroots desktop such as Hyprland, which lets programs copy the screen and type and point on it, a GPU that encodes H.265 or H.264 through VA-API, and the `tailscale` command.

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

While watching, every key goes to the remote computer except these, pressed with Ctrl+Alt+Shift held:

| Key | Does |
| --- | --- |
| Q | Disconnect |
| Z | Give the desktop its shortcuts back, or take them again |
| F | Full screen |
| S | Show or hide the numbers: codec, size, frame rate, bitrate, round trip, decode time, and lost packets |

Super chords, Super+Tab included, reach the remote desktop because Tailview asks Hyprland to stop acting on its own shortcuts while the window has focus. Only a binding made to ignore that request still acts here. Ctrl+Alt+Shift+Z hands the shortcuts back to Hyprland without disconnecting, to switch workspaces while the picture keeps coming. If a launcher or switcher takes the keys from the window anyway, the keys you were holding are let go of on the remote computer.

A key remapper on this computer, such as Kanata or keyd, should leave Tailview's window alone, so each key reaches the remote computer as you pressed it and the remote's own remapper maps it. Otherwise both computers map each key, one after the other. With Kanata, that takes a layer that maps every key to itself, switched to while a window with the app ID `tailview` has focus.

## How it works

The two sides speak WebRTC. The viewer posts an offer to the host's `/api/offer`, the host answers with a video track and data channels for input, and the picture flows directly between the two computers over Tailscale. `GET /api/status` lists the host's displays and codecs, which is how the viewer finds hosts.

On the host, the screen goes from the compositor to the network without the CPU touching a pixel:

- The compositor copies each changed frame into a GPU buffer (wlr-screencopy into a dmabuf), with the pointer drawn in.
- VA-API scales it to fit the viewer's screen, converts it to YUV, and encodes it as H.265 or H.264. Tailview tries the GPU's fixed-function encoder first, which keeps up with a 60 Hz screen where the shader-assisted one does a third of that, and falls back on GPUs without one.
- When encoding takes longer than a frame, the next copy starts while the current frame encodes.
- [libdatachannel](https://github.com/paullouisageneau/libdatachannel) packs the frames into RTP, resends packets the viewer reports lost, and makes a fresh keyframe when the viewer asks for one.
- Keys arrive as physical key codes. The host types them on a kernel keyboard of its own for each viewer, which its key remapper and its layout treat as one more keyboard. Without access to `/dev/uinput`, it types them on a virtual keyboard that carries the desktop's own keymap, so the layout still decides what they type. Pointer moves, clicks, and wheel turns go through a virtual pointer.

A screen of the viewer's own is a headless output Hyprland makes on the host's request socket, `TAILVIEW-1` and up, with a monitor rule set first so it starts at the viewer's size, scale, and refresh rate. Its size is the nearest Hyprland can make, no larger than the window: a whole number of logical pixels at a scale in 120ths, and even pixels for the encoder, within the largest picture the GPU's encoder says it takes. The host's own monitors are the ones the kernel lists as connectors; their settings are saved inside Hyprland while they mirror the screen, so a host that dies still leaves them to the next one to give back. Hyprland applies a monitor's settings on its next frame, so the host waits for each change to show in Hyprland's monitor list, and gives the monitors their settings back before the screen goes: a screen that goes while every other monitor mirrors it leaves Hyprland with no monitor in use, and focusing a window then, as Omarchy does when a monitor goes, crashes Hyprland. Windows are carried by their addresses, which stay the same while Omarchy renumbers workspaces by monitor. A viewer that drops out and reconnects finds its screen, and the windows on it, for as long as the host waits for a dropped viewer.

On the viewer, Tailview's own RTP receiver puts the stream back together, asks for lost packets again, and asks for a keyframe after a loss it can't repair rather than showing a smeared picture. libavcodec decodes each frame with VA-API on the GPU, or on the CPU without one, and hands it to a Qt Quick `VideoOutput`. Pointer moves go on a fast unordered channel, with one resend on the reliable channel when the pointer stops, so the last position always lands; clicks, drags, and keys go on the reliable channel. The viewer also listens on a Wayland keyboard of its own for the compositor moving the keys away from its window: Qt hears of that only when the window stops being the active one, and a launcher that takes the keys over it doesn't make it stop.

Both sides link libav themselves because a remote screen needs one picture out for each frame in, with nothing queued between them; the `ffmpeg` command buffers frames, and every buffered frame is latency. libdatachannel is fetched at a pinned version and built into the binary, because Arch packages a version older than the media API Tailview uses.

On a MacBook with Intel Iris Plus graphics, the first picture shows 300 to 550 ms after Return, the host encodes a 2560×1600 frame in about 21 ms, and the viewer decodes a 4K H.265 frame in about 5 ms. A host with a Radeon 610M streams 1080p at 30 fps and 4K at about 15 fps.

## Probe

`tailview probe` watches a display without a window and prints what came through as JSON, to check a host, its codecs, or this computer's decoder. It can also type and point, to check input:

```sh
tailview probe http://studio:7450 --seconds 5
tailview probe http://studio:7450 --codec h264 --max 1920x1080 --png /tmp/frame.png
tailview probe http://studio:7450 --point 0.5,0.5 --type 'hello from tailview'
tailview probe http://studio:7450 --screen 1600x1000 --scale 1.25 --resize 1280x800
```

`tailview probe --help` lists its options.

## Build

On Arch, with `qt6-base qt6-declarative qt6-multimedia qt6-wayland qt6-svg ffmpeg libva libdrm mesa libxkbcommon wayland wayland-protocols openssl cmake git` installed:

```sh
bin/build
bin/test
cmake --install build --prefix ~/.local
```

The last line puts Tailview in the app launcher for your user.

## Limits

- No sound, clipboard, or file transfer.
- The viewer is this app only; there is no browser or phone viewer.
- Linux only. Sharing also needs a wlroots desktop such as Hyprland and a VA-API encoder, so a GNOME or KDE computer can watch but can't share.
- A screen of the viewer's own needs Hyprland; other wlroots desktops share their real displays only. Hyprland before 0.57 is spoken to with keywords, which hasn't been tried.
- The pointer is part of the picture, so it moves at the picture's pace, one round trip behind your hand.

## License

MIT
