# Tailview

![Tailview listing the displays of three computers on a tailnet](docs/screenshot.png)

Tailview shows another computer's screen in a window of its own and lets you work it with your keyboard and mouse. It watches [TailRemote](https://github.com/LewisOrton/tailremote) hosts over Tailscale, the same hosts TailRemote's browser viewer watches, from a 3 MB native app that opens at once, decodes on the GPU, and sends Super shortcuts to the remote desktop while it has the keyboard.

## Use

Open Tailview from the app launcher (Super + Space). It asks `tailscale status` which computers on your tailnet are online and lists each one that answers as a TailRemote host, with its displays, the main one first. Pick a display and press Return.

Add a host the tailnet doesn't find, such as one in Direct mode on your local network, with A: its address and the token from its Direct mode settings. Hosts added by hand are kept in `~/.config/tailview/hosts.conf`, which only you can read, because it holds their tokens.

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

Super chords reach the remote desktop because Tailview asks Hyprland to stop acting on its own shortcuts while the window has focus. Ctrl+Alt+Shift+Z hands them back to Hyprland without disconnecting, to switch workspaces while the picture keeps coming.

## How it works

Tailview makes the same requests as TailRemote's browser viewer, so a host needs no change for it. Three pieces replace the browser:

- [libdatachannel](https://github.com/paullouisageneau/libdatachannel) opens the WebRTC connection (ICE, DTLS, and SRTP). Tailview posts its offer to the host's `/api/offer` and sends input on the data channels the browser viewer uses.
- Tailview's own RTP receiver puts the H.264 or H.265 stream back together. It asks the host to resend lost packets, reports when each packet arrived so the host's encoder can pick its bitrate, and asks for a fresh keyframe after a loss it can't repair, rather than showing a smeared picture.
- libavcodec decodes each frame with VA-API on the GPU, or on the CPU without one, and hands it to a Qt Quick `VideoOutput`.

The decoder links libavcodec itself because a remote screen needs one picture out for each frame in, with nothing queued between them; the `ffmpeg` command buffers frames, and every buffered frame is latency. libdatachannel is fetched at a pinned version and built into the binary, because Arch packages a version older than the media API Tailview uses.

Keys travel as physical key codes, so the remote computer's keyboard layout decides what they type. Pointer moves go on the fast unordered channel, with one resend on the reliable channel when the pointer stops, so the last position always lands; clicks, drags, and keys go on the reliable channel.

On a MacBook watching a 4K display over Tailscale, the first picture shows about 250 ms after Return, and each H.265 frame decodes on the GPU in about 5 ms.

## Probe

`tailview probe` watches a display without a window and prints what came through as JSON, to check a host, its codecs, or this computer's decoder:

`~sh
tailview probe https://studio.example.ts.net:7443 --seconds 5
tailview probe http://192.168.1.20:7444 --token "$TOKEN" --codec h264 --png /tmp/frame.png
`~

`tailview probe --help` lists its options.

## Build

On Arch, with `qt6-base qt6-declarative qt6-multimedia qt6-wayland qt6-svg ffmpeg wayland wayland-protocols openssl cmake git` installed:

`~sh
bin/build
bin/test
cmake --install build --prefix ~/.local
`~

The last line puts Tailview in the app launcher for your user.

## Limits

- No sound yet. The host can send it, but Tailview doesn't play it.
- The TailRemote hosts this was tested against stream their main screen when asked for one of Hyprland's hidden `AGENT-NNN` displays, so those entries show the main screen. That's in the host, not in Tailview.

## License

MIT
