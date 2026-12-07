#!/usr/bin/env python3
"""Paint the LED strip from a PC (pixel stream mode, see pixelstream.h).

    python3 tools/pixelpaint.py DEVICE                    interactive: type a picture, press Enter
    python3 tools/pixelpaint.py DEVICE "5*ffffff 10*red"  draw one picture and exit
    python3 tools/pixelpaint.py DEVICE --demo             moving rainbow until Ctrl-C

DEVICE is the device's IP address or name (e.g. vmini1234.local). The script
switches the device to pixel stream mode by itself. Needs only Python 3.

The picture language - items separated by spaces, painted from pixel 0 onwards:

    ff0000  f00  #ff0000  red     one pixel (6 or 3 hex digits, or a colour name)
    5*ffffff                      five white pixels
    3*(red green blue)            the group three times (groups can nest)
    +10                           skip ten pixels (they stay as they are)
    @100                          jump to pixel 100
    *blue                         blue from here to the end of the strip

    "20*red 20*green *blue"   "@50 10*white"   "25*(warm warm off off)"
"""
import argparse
import colorsys
import json
import re
import socket
import sys
import time
import urllib.request

PORT = 4210
MODE_STREAM = 8
FLAG_SHOW, FLAG_CLEAR = 1, 2
MAX_RUNS = 365            # what fits one un-fragmented datagram (pixelstream::MAX_RUNS)
MAX_OPS = 200_000         # a typo like 99999999*red must not eat the PC's memory

COLOURS = {
    "off": (0, 0, 0), "black": (0, 0, 0), "white": (255, 255, 255), "warm": (255, 150, 50),
    "red": (255, 0, 0), "green": (0, 255, 0), "blue": (0, 0, 255), "yellow": (255, 200, 0),
    "orange": (255, 90, 0), "purple": (150, 0, 255), "pink": (255, 40, 120), "cyan": (0, 255, 255),
    "magenta": (255, 0, 255), "gold": (255, 170, 0),
}


# ---------------------------------------------------------------- picture language
def parse_colour(word):
    w = word.lower()
    if w in COLOURS:
        return COLOURS[w]
    h = w[1:] if w.startswith("#") else w
    if re.fullmatch(r"[0-9a-f]{6}", h):
        return (int(h[0:2], 16), int(h[2:4], 16), int(h[4:6], 16))
    if re.fullmatch(r"[0-9a-f]{3}", h):
        return tuple(int(c * 2, 16) for c in h)
    raise ValueError(f"'{word}' is not a colour (use ff8800, f80 or one of: {', '.join(sorted(COLOURS))})")


def parse_picture(text):
    """Text -> list of ops: ('px', rgb) | ('skip', n) | ('goto', n) | ('fill', rgb)."""
    tokens = re.findall(r"\(|\)|\*|@|\+|#?\w+|\S", text.replace(",", " "))
    pos = 0

    def peek(offset=0):
        return tokens[pos + offset] if pos + offset < len(tokens) else None

    def take():
        nonlocal pos
        pos += 1
        return tokens[pos - 1]

    def number(what):
        t = take() if peek() is not None else ""
        if not t.isdigit():
            raise ValueError(f"expected a number after {what}, got '{t or 'the end'}'")
        return int(t)

    def atom():
        t = take()
        if t == "(":
            ops = sequence(nested=True)
            if peek() != ")":
                raise ValueError("missing ')'")
            take()
            return ops
        return [("px", parse_colour(t))]

    def sequence(nested=False):
        ops = []
        while peek() is not None and peek() != ")":
            t = peek()
            if t == "@":
                take()
                ops.append(("goto", number("@")))
            elif t == "+":
                take()
                ops.append(("skip", number("+")))
            elif t == "*":
                take()
                if peek() is None:
                    raise ValueError("expected a colour after '*'")
                ops.append(("fill", parse_colour(take())))
            elif t.isdigit() and peek(1) == "*":
                count = int(take())
                take()
                if peek() is None:
                    raise ValueError(f"expected a colour or a group after '{count}*'")
                body = atom()
                if count * len(body) + len(ops) > MAX_OPS:
                    raise ValueError("that picture is far longer than any strip")
                ops.extend(body * count)
            else:
                ops.extend(atom())
        if peek() == ")" and not nested:
            raise ValueError("')' without '('")
        return ops

    return sequence()


def render(ops, pixels):
    """Ops -> {pixel index: rgb} for the pixels the picture paints."""
    out, cur = {}, 0
    for op, arg in ops:
        if op == "px":
            if 0 <= cur < pixels:
                out[cur] = arg
            cur += 1
        elif op == "skip":
            cur += arg
        elif op == "goto":
            cur = arg
        elif op == "fill":
            for i in range(max(cur, 0), pixels):
                out[i] = arg
            cur = max(cur, pixels)
    return out


# ---------------------------------------------------------------- wire format
def encode(painted, clear=True):
    """{index: rgb} -> list of datagrams. CLEAR on the first, SHOW on the last."""
    packets, first, runs, nxt = [], None, [], None      # runs: [count, r, g, b]

    def flush():
        nonlocal first, runs
        if first is not None:
            packets.append((first, runs))
        first, runs = None, []

    for i in sorted(painted):
        rgb = painted[i]
        if first is not None and i == nxt and runs[-1][1:] == list(rgb) and runs[-1][0] < 255:
            runs[-1][0] += 1
        else:
            if first is None or i != nxt or len(runs) >= MAX_RUNS:
                flush()
                first = i
            runs.append([1, *rgb])
        nxt = i + 1
    flush()
    if not packets:
        packets = [(0, [])]
    out = []
    for k, (start, rs) in enumerate(packets):
        flags = (FLAG_CLEAR if clear and k == 0 else 0) | (FLAG_SHOW if k == len(packets) - 1 else 0)
        body = bytes(b for run in rs for b in run)
        out.append(b"LX" + bytes([flags]) + start.to_bytes(2, "little") + len(rs).to_bytes(2, "little") + body + b"XL")
    return out


# ---------------------------------------------------------------- device
class Device:
    def __init__(self, host, port):
        self.host = host
        self.addr = (socket.gethostbyname(host), port)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    def http(self, path):
        with urllib.request.urlopen(f"http://{self.host}{path}", timeout=5) as r:
            return r.read().decode("utf-8", "replace")

    def status(self):
        return json.loads(self.http("/status?peek=1"))

    def enter_stream_mode(self):
        st = self.status()
        if st.get("stream_port") is None:
            sys.exit("This firmware has no pixel stream mode (needs 2.3.0 or newer).")
        if st["mode"] != MODE_STREAM or st["switching"]:
            self.http("/stream?switch=1&ajax=1")
            deadline = time.time() + 5
            while time.time() < deadline:        # the strip shows red for a second while it switches
                time.sleep(0.3)
                st = self.status()
                if st["mode"] == MODE_STREAM and not st["switching"] and st["stream_listening"]:
                    break
            else:
                sys.exit("The device did not enter pixel stream mode.")
        return st["pixels"]

    def send(self, painted, clear=True):
        for pkt in encode(painted, clear):
            self.sock.sendto(pkt, self.addr)


def demo(dev, pixels, fps):
    print("Moving rainbow - Ctrl-C to stop (the last frame stays on the strip).")
    t = 0.0
    try:
        while True:
            frame = {}
            for i in range(pixels):
                r, g, b = colorsys.hsv_to_rgb((i / 60.0 + t) % 1.0, 1.0, 1.0)
                frame[i] = (int(r * 255), int(g * 255), int(b * 255))
            dev.send(frame)
            t += 0.01
            time.sleep(1.0 / fps)
    except KeyboardInterrupt:
        print()


def interactive(dev, pixels):
    print(f"{pixels} pixels. Type a picture and press Enter; 'add <picture>' paints over the current one,")
    print("'clear' blanks the strip, 'help' shows the language, 'quit' leaves (the picture stays).")
    while True:
        try:
            line = input("paint> ").strip()
        except (EOFError, KeyboardInterrupt):
            print()
            return
        if not line:
            continue
        word = line.lower()
        if word in ("quit", "exit", "q"):
            return
        if word == "help":
            print(__doc__)
            continue
        clear = True
        if word == "clear":
            line = ""
        elif word.startswith("add "):
            line, clear = line[4:], False
        try:
            painted = render(parse_picture(line), pixels)
        except ValueError as e:
            print(f"  {e}")
            continue
        dev.send(painted, clear)
        print(f"  {len(painted)} pixels painted")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("device", help="IP address or host name of the device")
    ap.add_argument("picture", nargs="?", help="picture to draw (omit for interactive mode)")
    ap.add_argument("--demo", action="store_true", help="moving rainbow until Ctrl-C")
    ap.add_argument("--fps", type=float, default=30.0, help="frame rate of --demo (default 30)")
    ap.add_argument("--add", action="store_true", help="paint over the current picture instead of clearing it")
    ap.add_argument("--port", type=int, default=PORT, help=f"UDP port (default {PORT})")
    ap.add_argument("--pixels", type=int, help="strip length (default: ask the device)")
    ap.add_argument("--no-switch", action="store_true",
                    help="do not talk HTTP to the device; assume it is already in pixel stream mode (needs --pixels)")
    args = ap.parse_args()

    try:
        dev = Device(args.device, args.port)
        if args.no_switch:
            if not args.pixels:
                sys.exit("--no-switch needs --pixels")
            pixels = args.pixels
        else:
            pixels = dev.enter_stream_mode()
            pixels = args.pixels or pixels
    except OSError as e:
        sys.exit(f"Cannot reach {args.device}: {e}")

    if args.demo:
        demo(dev, pixels, max(1.0, min(args.fps, 60.0)))
    elif args.picture is not None:
        try:
            painted = render(parse_picture(args.picture), pixels)
        except ValueError as e:
            sys.exit(str(e))
        dev.send(painted, clear=not args.add)
        print(f"{len(painted)} of {pixels} pixels painted")
    else:
        interactive(dev, pixels)


if __name__ == "__main__":
    main()
