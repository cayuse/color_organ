#!/usr/bin/env python3
"""Paint the LED strip from a PC (pixel stream mode, see pixelstream.h).

    python3 tools/pixelpaint.py DEVICE                    interactive: type a picture, press Enter
    python3 tools/pixelpaint.py DEVICE "5*ffffff 10*red"  draw one picture and exit
    python3 tools/pixelpaint.py DEVICE --demo             moving rainbow until Ctrl-C
    python3 tools/pixelpaint.py DEVICE --demo --raw       the same as raw pixels, with a brightness wave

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

Timing - handled here on the PC, never sent to the device:

    ;                             end of a frame; the next one starts from a blank strip
    ~500                          hold this frame for 500 ms before the next one
    add ...                       at the start of a frame: paint over the previous frame

    "*red ~500 ; *green ~500 ; *blue ~500"      three frames, half a second each
    "*off ~300 ; add 10*red ~300 ; add @10 10*white ~300"     builds up in steps

--loop repeats the frames (--loop 5 = five times, --loop 0 = until Ctrl-C), --delay
sets the hold for frames without a ~, and --file reads the frames from a text file
(one frame per line, or ';' between them; lines starting with // are comments).
"""
import argparse
import colorsys
import json
import math
import re
import socket
import sys
import time
import urllib.request

PORT = 4210
MODE_STREAM = 8
FLAG_SHOW, FLAG_CLEAR, FLAG_RAW = 1, 2, 4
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
    """Text -> list of ops: ('px', rgb) | ('skip', n) | ('goto', n) | ('fill', rgb) | ('wait', ms)."""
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
            elif t == "~":
                take()
                ops.append(("wait", number("~")))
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


def parse_frames(text, default_hold_ms=0):
    """Text with ';' between frames -> list of (ops, hold in ms, clear first?)."""
    frames = []
    for part in text.split(";"):
        part = part.strip()
        if not part:
            continue
        clear = True
        if part.lower() == "add" or part.lower().startswith("add "):
            part, clear = part[3:], False
        elif part.lower() == "clear" or part.lower().startswith("clear "):
            part = part[5:]                  # a blank frame, optionally with a hold: "clear ~300"
        ops = parse_picture(part)
        waits = [arg for op, arg in ops if op == "wait"]
        frames.append((ops, sum(waits) if waits else default_hold_ms, clear))
    return frames


def read_frames_file(path):
    with open(path, encoding="utf-8") as f:
        lines = [ln for ln in f.read().splitlines() if not ln.strip().startswith("//")]
    return ";".join(lines)


def play(dev, frames, pixels, loops=1):
    """Send the frames with their holds. loops=0 repeats until Ctrl-C. Returns pixels in the last frame."""
    rendered = [(render(ops, pixels), hold, clear) for ops, hold, clear in frames]
    if loops != 1 and sum(hold for _, hold, _ in rendered) == 0:
        raise ValueError("a loop needs a hold somewhere (~500 in a frame, or --delay)")
    due = time.monotonic()                   # scheduled, so the holds do not drift
    n = 0
    while loops == 0 or n < loops:
        n += 1
        for k, (painted, hold, clear) in enumerate(rendered):
            dev.send(painted, clear)
            if hold:
                due = max(due, time.monotonic() - 1.0) + hold / 1000.0
                time.sleep(max(0.0, due - time.monotonic()))
    return len(rendered[-1][0]) if rendered else 0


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


def encode_raw(pixels, first=0, clear=True):
    """List of (r, g, b) or (r, g, b, intensity), one per pixel from `first` -> list of raw datagrams.

    Raw packets (pixelstream::FLAG_RAW) carry every pixel on its own: four bytes,
    red green blue intensity. Intensity 255 (the default) is the colour as given,
    0 is off; the device multiplies it in. CLEAR on the first, SHOW on the last."""
    body = bytearray()
    for px in pixels:
        if len(px) not in (3, 4):
            raise ValueError("a raw pixel is (r, g, b) or (r, g, b, intensity)")
        body += bytes(px) if len(px) == 4 else bytes(px) + b"\xff"
    chunks = [body[k:k + MAX_RUNS * 4] for k in range(0, len(body), MAX_RUNS * 4)] or [b""]
    out = []
    for k, chunk in enumerate(chunks):
        flags = FLAG_RAW | (FLAG_CLEAR if clear and k == 0 else 0) | (FLAG_SHOW if k == len(chunks) - 1 else 0)
        start = first + k * MAX_RUNS
        if not 0 <= start <= 0xFFFF:
            raise ValueError("first pixel out of range")
        out.append(b"LX" + bytes([flags]) + start.to_bytes(2, "little")
                   + (len(chunk) // 4).to_bytes(2, "little") + bytes(chunk) + b"XL")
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

    def supports_raw(self):
        return bool(self.status().get("stream_raw"))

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

    def send_raw(self, pixels, first=0, clear=True):
        """One (r, g, b) or (r, g, b, intensity) per pixel, starting at pixel `first`."""
        for pkt in encode_raw(pixels, first, clear):
            self.sock.sendto(pkt, self.addr)


def demo(dev, pixels, fps, raw=False):
    print("Moving rainbow - Ctrl-C to stop (the last frame stays on the strip).")
    t = 0.0
    try:
        while True:
            frame = {}
            for i in range(pixels):
                r, g, b = colorsys.hsv_to_rgb((i / 60.0 + t) % 1.0, 1.0, 1.0)
                frame[i] = (int(r * 255), int(g * 255), int(b * 255))
            if raw:                              # same colours, brightness wave in the intensity byte
                dev.send_raw([frame[i] + (int(127.5 + 127.5 * math.sin(i / 8.0 - t * 20.0)),) for i in range(pixels)])
            else:
                dev.send(frame)
            t += 0.01
            time.sleep(1.0 / fps)
    except KeyboardInterrupt:
        print()


def interactive(dev, pixels, default_hold_ms):
    print(f"{pixels} pixels. Type a picture and press Enter; 'add <picture>' paints over the current one,")
    print("'clear' blanks the strip, 'loop <frames>' repeats until Ctrl-C, 'help' shows the language,")
    print("'quit' leaves (the picture stays).")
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
        loops = 1
        if word.startswith("loop "):
            line, loops = line[5:], 0
        try:
            frames = parse_frames(line, default_hold_ms)
            count = play(dev, frames, pixels, loops)
        except ValueError as e:
            print(f"  {e}")
            continue
        except KeyboardInterrupt:
            print("  stopped")
            continue
        print(f"  {count} pixels painted" + (f" (last of {len(frames)} frames)" if len(frames) > 1 else ""))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("device", help="IP address or host name of the device")
    ap.add_argument("picture", nargs="?", help="picture to draw (omit for interactive mode)")
    ap.add_argument("--demo", action="store_true", help="moving rainbow until Ctrl-C")
    ap.add_argument("--raw", action="store_true",
                    help="with --demo: send raw pixels (4 bytes each: r g b intensity) instead of runs; needs firmware 2.4.0")
    ap.add_argument("--fps", type=float, default=30.0, help="frame rate of --demo (default 30)")
    ap.add_argument("--file", help="read the frames from this text file instead of the command line")
    ap.add_argument("--loop", type=int, nargs="?", const=0, default=1, metavar="N",
                    help="play the frames N times; --loop alone (or 0) repeats until Ctrl-C")
    ap.add_argument("--delay", type=int, default=0, metavar="MS",
                    help="hold for frames that have no ~ of their own (default 0)")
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

    if args.loop < 0 or args.delay < 0:
        sys.exit("--loop and --delay cannot be negative")
    if args.raw and not args.demo:
        sys.exit("--raw goes with --demo (from Python, use Device.send_raw)")
    if args.raw and not args.no_switch and not dev.supports_raw():
        sys.exit("This firmware does not take raw pixel packets (needs 2.4.0 or newer).")
    if args.demo:
        demo(dev, pixels, max(1.0, min(args.fps, 60.0)), args.raw)
    elif args.picture is not None or args.file:
        try:
            text = read_frames_file(args.file) if args.file else args.picture
            frames = parse_frames(text, args.delay)
            if args.add and frames:
                frames[0] = (frames[0][0], frames[0][1], False)
            if not frames:
                frames = [([], 0, not args.add)]
            count = play(dev, frames, pixels, args.loop)
        except (ValueError, OSError) as e:
            sys.exit(str(e))
        except KeyboardInterrupt:
            sys.exit("\nstopped (the last frame stays on the strip)")
        print(f"{count} of {pixels} pixels painted" + (f" (last of {len(frames)} frames)" if len(frames) > 1 else ""))
    else:
        interactive(dev, pixels, args.delay)


if __name__ == "__main__":
    main()
