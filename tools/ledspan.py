#!/usr/bin/env python3
"""Light a span of LEDs and move it with the arrow keys (pixel stream mode).

    python3 tools/ledspan.py    (settings are just below; see docs/LEDSPAN.md)

    up / down      one more / one fewer LED lit
    right / left   slide the lit span along the string
    c              type a new colour (e.g. 00ff00)
    Enter          announce: l = first lit LED, r = last lit LED, t = how many are lit
    q              quit (the LEDs stay as they are)
"""
import json, os, socket, sys, termios, time, tty, urllib.request

# ---------------------------------------------------------------- settings
DEVICE = "192.168.17.128"   # IP address or name of the lights
COLOR  = "ffffff"           # colour of the lit LEDs, RRGGBB
TOTAL  = 200                # number of LEDs in the string
# --------------------------------------------------------------------------

PORT, MODE_STREAM = 4210, 8


def http(host, path):
    with urllib.request.urlopen(f"http://{host}{path}", timeout=5) as r:
        return r.read().decode()


def enter_stream_mode(host):
    """Switch the device to pixel stream mode."""
    for _ in range(20):
        st = json.loads(http(host, "/status?peek=1"))
        if st["mode"] == MODE_STREAM and not st["switching"] and st["stream_listening"]:
            if st["pixels"] < TOTAL:
                print(f"NOTE: the device is set to {st['pixels']} LEDs; anything past that will not light.")
            return
        if not st["switching"]:
            http(host, "/stream?switch=1&ajax=1")
        time.sleep(0.3)
    sys.exit("The device did not enter pixel stream mode.")


def packet(first, count, rgb):
    """Blank the strip, light `count` LEDs from `first`, show it."""
    runs = b""
    while count > 0:
        n = min(count, 255)
        runs += bytes([n, *rgb])
        count -= n
    return (b"LX" + bytes([3]) + first.to_bytes(2, "little") +
            (len(runs) // 4).to_bytes(2, "little") + runs + b"XL")


def parse_colour(text):
    """'00ff00' or '#00ff00' -> 3 bytes, or None if it is not six hex digits."""
    text = text.strip().lstrip("#")
    try:
        return bytes.fromhex(text) if len(text) == 6 else None
    except ValueError:
        return None


def main():
    host, total = DEVICE, TOTAL
    rgb = parse_colour(COLOR)
    if rgb is None or not 1 <= total <= 500:
        sys.exit("COLOR must be six hex digits (e.g. ff0000) and TOTAL between 1 and 500")

    enter_stream_mode(host)
    addr = (socket.gethostbyname(host), PORT)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    left, count = 0, 1
    rgb = [rgb]                                         # in a list so the key loop can replace it

    def draw(note=""):
        sock.sendto(packet(left, count, rgb[0]), addr)
        right = left + count - 1
        where = f"l={left}, r={right}, t={count}" if count else "nothing lit"
        print(f"{note:<14}{where}   (strip has {total}, indexes 0-{total - 1})")

    print(f"{total} LEDs. Arrows: up/down = more/fewer, left/right = slide. c = colour, Enter = announce, q = quit.")
    draw("start")

    fd = sys.stdin.fileno()
    saved = termios.tcgetattr(fd)
    try:
        tty.setcbreak(fd)
        while True:
            keys = os.read(fd, 64)                      # a held key can deliver several at once
            if not keys or b"q" in keys or b"\x03" in keys:
                break
            i = 0
            while i < len(keys):
                if keys[i:i + 2] in (b"\x1b[", b"\x1bO") and i + 2 < len(keys):
                    k, i = keys[i + 2:i + 3], i + 3
                    if k == b"A":                       # up: one more, as long as it fits
                        if left + count < total:
                            count += 1
                            draw("more")
                        else:
                            draw("at the end")
                    elif k == b"B":                     # down
                        if count > 0:
                            count -= 1
                            draw("fewer")
                        else:
                            draw("none left")
                    elif k == b"C":                     # right
                        if left + count < total:
                            left += 1
                            draw("right")
                        else:
                            draw("at the end")
                    elif k == b"D":                     # left
                        if left > 0:
                            left -= 1
                            draw("left")
                        else:
                            draw("at the start")
                else:
                    if keys[i:i + 1] in (b"\n", b"\r"):
                        draw(">>>")
                    elif keys[i:i + 1] in (b"c", b"C"):
                        termios.tcsetattr(fd, termios.TCSADRAIN, saved)   # normal typing for the prompt
                        try:
                            new = parse_colour(input("new colour (e.g. 00ff00): "))
                        except EOFError:
                            new = None
                        tty.setcbreak(fd)
                        if new is None:
                            draw("not a colour")
                        else:
                            rgb[0] = new
                            draw("colour " + new.hex())
                        break                           # drop anything typed before the prompt
                    i += 1
    finally:
        termios.tcsetattr(fd, termios.TCSADRAIN, saved)
    print("bye (the LEDs stay as they are)")


if __name__ == "__main__":
    main()
