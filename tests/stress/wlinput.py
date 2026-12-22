"""A keyboard and a pointer on one Wayland display, from Python alone.

Talks the Wayland wire protocol itself, so it needs nothing installed. The
keyboard is a zwp_virtual_keyboard_v1 that carries the compositor's own
keymap, so a key sent as a Linux key code reaches apps as the scan code a
real keyboard gives (wtype makes up its own keymap, and with it scan codes
that name other keys). The pointer is a zwlr_virtual_pointer_v1.
"""

import array
import os
import socket
import struct
import time

# Linux key codes (linux/input-event-codes.h).
KEYS = {
    "Escape": 1, "1": 2, "2": 3, "3": 4, "4": 5, "5": 6, "6": 7, "7": 8, "8": 9, "9": 10, "0": 11,
    "Minus": 12, "Equal": 13, "Backspace": 14, "Tab": 15,
    "q": 16, "w": 17, "e": 18, "r": 19, "t": 20, "y": 21, "u": 22, "i": 23, "o": 24, "p": 25,
    "BracketLeft": 26, "BracketRight": 27, "Enter": 28, "ControlLeft": 29,
    "a": 30, "s": 31, "d": 32, "f": 33, "g": 34, "h": 35, "j": 36, "k": 37, "l": 38,
    "Semicolon": 39, "Quote": 40, "Backquote": 41, "ShiftLeft": 42, "Backslash": 43,
    "z": 44, "x": 45, "c": 46, "v": 47, "b": 48, "n": 49, "m": 50,
    "Comma": 51, "Period": 52, "Slash": 53, "ShiftRight": 54, "AltLeft": 56, "Space": 57, "CapsLock": 58,
    "F1": 59, "F2": 60, "F3": 61, "F4": 62, "F5": 63, "F6": 64, "F7": 65, "F8": 66, "F9": 67, "F10": 68,
    "F11": 87, "F12": 88, "ControlRight": 97, "AltRight": 100,
    "Home": 102, "Up": 103, "PageUp": 104, "Left": 105, "Right": 106, "End": 107, "Down": 108,
    "PageDown": 109, "Insert": 110, "Delete": 111, "MetaLeft": 125, "MetaRight": 126,
}

# The real modifiers of an XKB keymap, in the order every keymap numbers them.
SHIFT, LOCK, CONTROL, MOD1, MOD2, MOD3, MOD4, MOD5 = (1 << i for i in range(8))
MODIFIER_OF = {
    KEYS["ShiftLeft"]: SHIFT, KEYS["ShiftRight"]: SHIFT,
    KEYS["ControlLeft"]: CONTROL, KEYS["ControlRight"]: CONTROL,
    KEYS["AltLeft"]: MOD1, KEYS["AltRight"]: MOD1,
    KEYS["MetaLeft"]: MOD4, KEYS["MetaRight"]: MOD4,
}

# The characters a US keyboard types, as (key, shifted).
_SHIFTED = {
    "!": "1", "@": "2", "#": "3", "$": "4", "%": "5", "^": "6", "&": "7", "*": "8", "(": "9", ")": "0",
    "_": "Minus", "+": "Equal", "{": "BracketLeft", "}": "BracketRight", ":": "Semicolon", '"': "Quote",
    "~": "Backquote", "|": "Backslash", "<": "Comma", ">": "Period", "?": "Slash",
}
_PLAIN = {
    "-": "Minus", "=": "Equal", "[": "BracketLeft", "]": "BracketRight", ";": "Semicolon", "'": "Quote",
    "`": "Backquote", "\\": "Backslash", ",": "Comma", ".": "Period", "/": "Slash",
    " ": "Space", "\n": "Enter", "\r": "Enter", "\t": "Tab",
}


def key_for(char):
    """The key and whether Shift is held to type char, or None."""
    if char.isascii() and char.isalpha():
        return char.lower(), char.isupper()
    if char.isascii() and char.isdigit():
        return char, False
    if char in _PLAIN:
        return _PLAIN[char], False
    if char in _SHIFTED:
        return _SHIFTED[char], True
    return None


BTN_LEFT, BTN_RIGHT, BTN_MIDDLE = 0x110, 0x111, 0x112
BUTTONS = {"left": BTN_LEFT, "right": BTN_RIGHT, "middle": BTN_MIDDLE}


class WaylandError(RuntimeError):
    pass


def _string(text):
    data = text.encode() + b"\0"
    return struct.pack("=I", len(data)) + data + b"\0" * (-len(data) % 4)


def _read_string(payload, offset):
    (length,) = struct.unpack_from("=I", payload, offset)
    text = payload[offset + 4:offset + 4 + length - 1].decode(errors="replace")
    return text, offset + 4 + length + (-length % 4)


def _now_ms():
    return int(time.monotonic() * 1000) & 0xFFFFFFFF


class Display:
    """One connection to a compositor, with a keyboard and a pointer on it."""

    def __init__(self, name=None):
        name = name or os.environ.get("WAYLAND_DISPLAY", "wayland-0")
        path = name if name.startswith("/") else os.path.join(os.environ["XDG_RUNTIME_DIR"], name)
        self._socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._socket.connect(path)
        self._next_id = 2
        self._handlers = {1: self._display_event}
        self._buffer = b""
        self._fds = []
        self._globals = {}
        self._keymap = None
        self._held_keys = set()
        self._held_buttons = set()
        self._modifiers = 0

        registry = self._new(self._registry_event)
        self._send(1, 1, struct.pack("=I", registry))
        self.roundtrip()

        seat_name, seat_version = self._find("wl_seat")
        self._seat = self._bind(seat_name, "wl_seat", min(seat_version, 5), lambda *_: None)
        # The compositor's keymap: Linux key codes then mean here what they
        # mean on a real keyboard.
        keyboard = self._new(self._keyboard_event)
        self._send(self._seat, 1, struct.pack("=I", keyboard))
        self.roundtrip()
        if self._keymap is None:
            raise WaylandError("the compositor sent no keymap")

        manager_name, _ = self._find("zwp_virtual_keyboard_manager_v1")
        manager = self._bind(manager_name, "zwp_virtual_keyboard_manager_v1", 1, lambda *_: None)
        self._keyboard = self._new(lambda *_: None)
        self._send(manager, 0, struct.pack("=II", self._seat, self._keyboard))
        fd = os.memfd_create("tailview-stress-keymap")
        os.write(fd, self._keymap)
        self._send(self._keyboard, 0, struct.pack("=II", 1, len(self._keymap)), fds=[fd])
        os.close(fd)

        pointer_name, pointer_version = self._find("zwlr_virtual_pointer_manager_v1")
        pointers = self._bind(pointer_name, "zwlr_virtual_pointer_manager_v1", min(pointer_version, 2),
                              lambda *_: None)
        outputs = [(name, version) for name, (interface, version) in self._globals.items() if interface == "wl_output"]
        # New object ids go out in the order they were taken, so the output
        # comes before the pointer that uses it.
        if pointer_version >= 2 and len(outputs) == 1:
            # On the display's one output, absolute moves cover that output.
            output = self._bind(outputs[0][0], "wl_output", min(outputs[0][1], 4), lambda *_: None)
            self._pointer = self._new(lambda *_: None)
            self._send(pointers, 2, struct.pack("=III", self._seat, output, self._pointer))
        else:
            self._pointer = self._new(lambda *_: None)
            self._send(pointers, 0, struct.pack("=II", self._seat, self._pointer))
        self.roundtrip()

    # The wire.

    def _new(self, handler):
        object_id = self._next_id
        self._next_id += 1
        self._handlers[object_id] = handler
        return object_id

    def _send(self, object_id, opcode, payload=b"", fds=()):
        message = struct.pack("=II", object_id, ((8 + len(payload)) << 16) | opcode) + payload
        if fds:
            self._socket.sendmsg([message], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", fds))])
        else:
            self._socket.sendall(message)

    def _bind(self, name, interface, version, handler):
        object_id = self._new(handler)
        self._send(2, 0, struct.pack("=I", name) + _string(interface) + struct.pack("=II", version, object_id))
        return object_id

    def _find(self, interface):
        for name, (found, version) in self._globals.items():
            if found == interface:
                return name, version
        raise WaylandError(f"the compositor has no {interface}")

    def _receive(self):
        fds = array.array("i")
        data, ancillary, _, _ = self._socket.recvmsg(65536, socket.CMSG_LEN(16 * fds.itemsize))
        if not data:
            raise WaylandError("the compositor closed the connection")
        for level, kind, cmsg in ancillary:
            if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                fds.frombytes(cmsg[:len(cmsg) - len(cmsg) % fds.itemsize])
        self._fds.extend(fds)
        self._buffer += data
        while len(self._buffer) >= 8:
            object_id, word = struct.unpack_from("=II", self._buffer)
            size = word >> 16
            if len(self._buffer) < size:
                break
            payload = self._buffer[8:size]
            self._buffer = self._buffer[size:]
            handler = self._handlers.get(object_id)
            if handler:
                handler(word & 0xFFFF, payload)

    def roundtrip(self):
        done = []
        callback = self._new(lambda opcode, payload: done.append(True))
        self._send(1, 0, struct.pack("=I", callback))
        while not done:
            self._receive()

    def _display_event(self, opcode, payload):
        if opcode == 0:
            object_id, code = struct.unpack_from("=II", payload)
            message, _ = _read_string(payload, 8)
            raise WaylandError(f"object {object_id}, error {code}: {message}")

    def _registry_event(self, opcode, payload):
        if opcode == 0:
            (name,) = struct.unpack_from("=I", payload)
            interface, offset = _read_string(payload, 4)
            (version,) = struct.unpack_from("=I", payload, offset)
            self._globals[name] = (interface, version)

    def _keyboard_event(self, opcode, payload):
        if opcode == 0:  # keymap: format, fd, size
            _, size = struct.unpack_from("=II", payload)
            fd = self._fds.pop(0)
            try:
                self._keymap = os.pread(fd, size, 0).rstrip(b"\0") + b"\0"
            finally:
                os.close(fd)

    # The keyboard.

    def key(self, name, pressed):
        code = KEYS[name] if isinstance(name, str) else name
        if pressed == (code in self._held_keys):
            return
        (self._held_keys.add if pressed else self._held_keys.discard)(code)
        self._send(self._keyboard, 1, struct.pack("=III", _now_ms(), code, 1 if pressed else 0))
        modifier = MODIFIER_OF.get(code)
        if modifier:
            held = 0
            for other in self._held_keys:
                held |= MODIFIER_OF.get(other, 0)
            if held != self._modifiers:
                self._modifiers = held
                self._send(self._keyboard, 2, struct.pack("=IIII", held, 0, 0, 0))
        self.flush()

    def tap(self, name, hold=0.0):
        self.key(name, True)
        if hold:
            time.sleep(hold)
        self.key(name, False)

    def chord(self, *names, hold=0.02):
        """Presses the keys in order and lets go of them in reverse."""
        for name in names:
            self.key(name, True)
            time.sleep(0.01)
        time.sleep(hold)
        for name in reversed(names):
            self.key(name, False)
            time.sleep(0.01)

    def type(self, text, gap=0.012):
        for char in text:
            found = key_for(char)
            if not found:
                continue
            name, shifted = found
            if shifted:
                self.key("ShiftLeft", True)
            self.tap(name)
            if shifted:
                self.key("ShiftLeft", False)
            time.sleep(gap)

    @property
    def held(self):
        return set(self._held_keys) | {f"button:{b}" for b in self._held_buttons}

    # The pointer.

    def move(self, dx, dy):
        self._send(self._pointer, 0, struct.pack("=Iii", _now_ms(), int(dx * 256), int(dy * 256)))
        self._send(self._pointer, 4)
        self.flush()

    def move_to(self, x, y, width, height):
        """Puts the pointer at x, y of a width by height space spanning the output."""
        x = max(0, min(int(x), int(width) - 1))
        y = max(0, min(int(y), int(height) - 1))
        self._send(self._pointer, 1, struct.pack("=IIIII", _now_ms(), x, y, int(width), int(height)))
        self._send(self._pointer, 4)
        self.flush()

    def button(self, name, pressed):
        code = BUTTONS[name] if isinstance(name, str) else name
        if pressed == (code in self._held_buttons):
            return
        (self._held_buttons.add if pressed else self._held_buttons.discard)(code)
        self._send(self._pointer, 2, struct.pack("=III", _now_ms(), code, 1 if pressed else 0))
        self._send(self._pointer, 4)
        self.flush()

    def click(self, name="left", count=1):
        for _ in range(count):
            self.button(name, True)
            time.sleep(0.03)
            self.button(name, False)
            time.sleep(0.06)

    def scroll(self, dy=0.0, dx=0.0, discrete=False):
        """Scrolls by pixels, or by wheel notches when discrete."""
        now = _now_ms()
        self._send(self._pointer, 5, struct.pack("=I", 0 if discrete else 1))  # wheel, finger
        for axis, value in ((0, dy), (1, dx)):
            if not value:
                continue
            if discrete:
                steps = int(value)
                self._send(self._pointer, 7, struct.pack("=IIii", now, axis, int(steps * 15 * 256), steps))
            else:
                self._send(self._pointer, 3, struct.pack("=IIi", now, axis, int(value * 256)))
        if not discrete:
            for axis, value in ((0, dy), (1, dx)):
                if value:
                    self._send(self._pointer, 6, struct.pack("=II", now, axis))
        self._send(self._pointer, 4)
        self.flush()

    def release_all(self):
        for code in list(self._held_buttons):
            self.button(code, False)
        for code in sorted(self._held_keys, key=lambda c: c in MODIFIER_OF):
            self.key(code, False)

    def flush(self):
        # Reads what the compositor said, so its replies never fill the socket.
        self._socket.setblocking(False)
        try:
            while True:
                self._receive()
        except (BlockingIOError, InterruptedError):
            pass
        finally:
            self._socket.setblocking(True)

    def close(self):
        try:
            self.release_all()
            self.roundtrip()
        finally:
            self._socket.close()

