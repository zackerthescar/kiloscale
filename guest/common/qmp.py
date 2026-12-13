# SPDX-License-Identifier: GPL-2.0-or-later
"""Minimal synchronous QMP client + helpers for driving guests (screendump, keys, mouse)."""
import json
import socket
import time

# Measured on Mac OS X 10.6/10.7 guests with usb-tablet + -vga std (and OVMF GOP 1024x768):
# the HID driver stretches the 0..32767 range, guest_px = a*requested_px + b.
DEFAULT_CAL = (1.177, -91.4, 1.178, -69.6)

# QKeyCode names for characters
_SHIFT = {c: k for c, k in zip('~!@#$%^&*()_+{}|:"<>?', '`1234567890-=[]\\;\',./')}
_NAMES = {" ": "spc", "\n": "ret", "\t": "tab", "-": "minus", "=": "equal", "[": "bracket_left",
          "]": "bracket_right", "\\": "backslash", ";": "semicolon", "'": "apostrophe",
          "`": "grave_accent", ",": "comma", ".": "dot", "/": "slash"}


class QMP:
    def __init__(self, path, timeout=30):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(timeout)
        end = time.time() + timeout
        while True:
            try:
                self.s.connect(path)
                break
            except OSError:
                if time.time() > end:
                    raise
                time.sleep(0.2)
        self.f = self.s.makefile("rw")
        self.f.readline()  # greeting
        self.cmd("qmp_capabilities")
        self.events = []

    def cmd(self, name, **args):
        self.f.write(json.dumps({"execute": name, "arguments": args}) + "\n")
        self.f.flush()
        while True:
            r = json.loads(self.f.readline())
            if "event" in r:
                self.events.append(r)
                continue
            if "error" in r:
                raise RuntimeError("%s: %s" % (name, r["error"]))
            return r.get("return")

    def hmp(self, line):
        return self.cmd("human-monitor-command", **{"command-line": line})

    def screendump(self, path, fmt="png"):
        self.cmd("screendump", filename=path, format=fmt)
        return path

    def _key(self, names, down):
        return [{"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": n}}}
                for n in names]

    def press(self, *names, hold=0.15):
        """Press a chord, e.g. press('ctrl','alt','delete')."""
        self.cmd("input-send-event", events=self._key(names, True))
        time.sleep(hold)
        self.cmd("input-send-event", events=self._key(reversed(names), False))

    def type(self, text, delay=0.04):
        for ch in text:
            names = []
            if ch.isupper():
                names = ["shift", ch.lower()]
            elif ch in _SHIFT:
                k = _SHIFT[ch]
                names = ["shift", _NAMES.get(k, k)]
            else:
                names = [_NAMES.get(ch, ch)]
            self.press(*names)
            time.sleep(delay)

    def move(self, x, y, w=1024, h=768):
        """Absolute pointer move in screen pixels (usb-tablet, 0..32767)."""
        # self.cal = (ax, bx, ay, by): guest_px = a * requested_px + b  (measured per guest OS)
        ax, bx, ay, by = getattr(self, "cal", DEFAULT_CAL)
        x = min(max((x - bx) / ax, 0), w - 1)
        y = min(max((y - by) / ay, 0), h - 1)
        ev = [{"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / (w - 1))}},
              {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / (h - 1))}}]
        self.cmd("input-send-event", events=ev)

    def click(self, x, y, button="left", w=1024, h=768, double=False):
        self.move(x, y, w, h)
        time.sleep(0.1)
        for _ in range(2 if double else 1):
            for d in (True, False):
                self.cmd("input-send-event", events=[
                    {"type": "btn", "data": {"down": d, "button": button}}])
                time.sleep(0.05)

    def quit(self):
        try:
            self.cmd("quit")
        except Exception:
            pass
