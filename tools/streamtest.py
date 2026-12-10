#!/usr/bin/env python3
"""Measure how many pixel stream packets really reach a device.

    python3 tools/streamtest.py DEVICE

DEVICE is the device's IP address or name (e.g. vmini1234.local). Needs only
Python 3 and this one file; works with firmware 2.3.0 or newer.

What it does: switches the device to pixel stream mode, sends frames of random
(dim) colours at several speeds, and after each speed asks the device how many
packets it accepted. Sent minus accepted is what got lost on the way. At the end
it puts the device back in the mode it was in and prints a summary; send the
whole output back if you want it looked at.

Every pixel gets its own colour, so a frame is four bytes per pixel: 400 bulbs
are two network packets, exactly like a real full-colour show. The strip will
flicker in dim random colours for a bit over a minute.

Do not run a show or pixelpaint at the same time: the device counts those
packets too and the numbers would be wrong.

    --pixels N     pretend the strip has N bulbs (default: ask the device)
    --seconds S    how long each speed runs (default 15)
    --rates LIST   frames per second to try (default 5,15,30,60)
    --level N      brightest random value, 1-255 (default 40: dim, easy on the power supply)
    --stay         leave the device in pixel stream mode afterwards
"""
import argparse
import json
import random
import socket
import sys
import time
import urllib.request

PORT, MODE_STREAM = 4210, 8
FLAG_SHOW, FLAG_CLEAR = 1, 2
MAX_RUNS = 365            # runs in one un-fragmented datagram (pixelstream::MAX_RUNS)
MODE_NAMES = {0: "off", 1: "color organ", 2: "cycler", 4: "single color", 6: "roofline", 7: "roofline show", 8: "pixel stream"}
MODE_URLS = {0: "/off?switch=1&ajax=1", 1: "/colororgan?switch=1&ajax=1", 2: "/cycler?switch=1&ajax=1",
             4: "/singlecolor?switch=1&ajax=1", 6: "/roofline?switch=1&ajax=1", 7: "/roofline?show=1&ajax=1"}


def random_frame(pixels, level, rng):
    """One frame, every pixel a random colour -> list of datagrams (CLEAR on the first, SHOW on the last)."""
    out = []
    starts = list(range(0, pixels, MAX_RUNS))
    for k, start in enumerate(starts):
        count = min(MAX_RUNS, pixels - start)
        body = bytearray()
        for _ in range(count):
            body += bytes((1, rng.randint(0, level), rng.randint(0, level), rng.randint(0, level)))
        flags = (FLAG_CLEAR if k == 0 else 0) | (FLAG_SHOW if k == len(starts) - 1 else 0)
        out.append(b"LX" + bytes([flags]) + start.to_bytes(2, "little") + count.to_bytes(2, "little") + bytes(body) + b"XL")
    return out


class Device:
    def __init__(self, device, udp_port):
        self.http_host = device                               # may carry :port (used by the self-test)
        self.addr = (socket.gethostbyname(device.split(":")[0]), udp_port)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.http_ms = []

    def http(self, path):
        t0 = time.monotonic()
        with urllib.request.urlopen(f"http://{self.http_host}{path}", timeout=8) as r:
            text = r.read().decode("utf-8", "replace")
        self.http_ms.append((time.monotonic() - t0) * 1000.0)
        return text

    def status(self):
        last = None
        for _ in range(4):                                    # a weak link can lose the question too
            try:
                return json.loads(self.http("/status?peek=1"))
            except (OSError, ValueError) as e:
                last = e
                time.sleep(1.0)
        raise OSError(f"no answer from the device ({last})")

    def enter_stream_mode(self):
        for _ in range(25):
            st = self.status()
            if st.get("stream_port") is None:
                sys.exit("This firmware has no pixel stream mode (needs 2.3.0 or newer).")
            if st["mode"] == MODE_STREAM and not st["switching"] and st["stream_listening"]:
                return st
            if not st["switching"]:
                self.http("/stream?switch=1&ajax=1")
            time.sleep(0.3)
        sys.exit("The device did not enter pixel stream mode.")


def delta(after, before, key):
    return (after[key] - before[key]) & 0xFFFFFFFF            # the device's counters are 32-bit


def run_rate(dev, pixels, fps, seconds, level, rng):
    """Send frames at `fps` for `seconds`; return the numbers for that run."""
    before = dev.status()
    frames = max(1, int(round(fps * seconds)))
    sent = 0
    start = due = time.monotonic()
    for _ in range(frames):
        for pkt in random_frame(pixels, level, rng):
            dev.sock.sendto(pkt, dev.addr)
            sent += 1
        due += 1.0 / fps
        time.sleep(max(0.0, due - time.monotonic()))
    took = time.monotonic() - start
    time.sleep(1.0)                                           # let the last packets arrive and be counted
    after = dev.status()
    return {
        "fps": fps, "real_fps": frames / took, "frames": frames, "sent": sent,
        "accepted": delta(after, before, "stream_packets"), "rejected": delta(after, before, "stream_rejected"),
        "shown": delta(after, before, "stream_frames"), "rssi": after.get("rssi"),
        "last_error": after.get("stream_last_error"), "reboot": after["uptime_s"] < before["uptime_s"],
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("device", help="IP address or host name of the device")
    ap.add_argument("--pixels", type=int, help="strip length to test with (default: ask the device)")
    ap.add_argument("--seconds", type=float, default=15.0, help="how long each speed runs (default 15)")
    ap.add_argument("--rates", default="5,15,30,60", help="frames per second to try (default 5,15,30,60)")
    ap.add_argument("--level", type=int, default=40, help="brightest random value, 1-255 (default 40)")
    ap.add_argument("--stay", action="store_true", help="leave the device in pixel stream mode afterwards")
    ap.add_argument("--port", type=int, default=PORT, help=f"UDP port (default {PORT})")
    ap.add_argument("--seed", type=int, default=4210, help=argparse.SUPPRESS)
    args = ap.parse_args()

    try:
        rates = [float(x) for x in args.rates.split(",") if x.strip()]
    except ValueError:
        sys.exit("--rates is a list of numbers, e.g. 5,15,30,60")
    if not rates or min(rates) <= 0 or max(rates) > 200:
        sys.exit("--rates must be between 0 and 200 frames a second")
    if not 1 <= args.level <= 255 or not 0.5 <= args.seconds <= 600:
        sys.exit("--level is 1-255 and --seconds is 0.5-600")

    try:
        dev = Device(args.device, args.port)
        first = dev.status()
    except OSError as e:
        sys.exit(f"Cannot reach {args.device}: {e}")
    was_mode = first["mode"]
    pixels = args.pixels or first["pixels"]
    if not 1 <= pixels <= 5000:
        sys.exit("--pixels must be between 1 and 5000")
    per_frame = len(random_frame(pixels, 1, random.Random(0)))
    print(f"Device {first.get('host', '?')}  firmware {first.get('fw', '?')}  set to {first['pixels']} pixels  "
          f"was in mode {was_mode} ({MODE_NAMES.get(was_mode, '?')})")
    print(f"WiFi signal {first.get('rssi')} dBm  wifi drops since boot {first.get('wifi_drops')}  "
          f"abnormal resets {first.get('abnormal_resets')}  up {first.get('uptime_s')} s")
    print(f"Testing with {pixels} pixels = {per_frame} packet{'s' if per_frame != 1 else ''} per frame, "
          f"{args.seconds:g} s at each of {len(rates)} speeds.")
    if pixels > first["pixels"]:
        print(f"NOTE: the device is set to {first['pixels']} pixels; the extra ones are sent and counted but not lit.")
    print()

    rng = random.Random(args.seed)
    results, problem = [], None
    try:
        before_all = dev.enter_stream_mode()
        print(f"{'asked':>7} {'real':>7} {'frames':>7} {'packets':>8} {'accepted':>9} {'rejected':>9} {'LOST':>6} {'lost %':>7} {'signal':>7}")
        for fps in rates:
            r = run_rate(dev, pixels, fps, args.seconds, args.level, rng)
            r["lost"] = max(0, r["sent"] - r["accepted"] - r["rejected"])
            results.append(r)
            print(f"{r['fps']:>5g}/s {r['real_fps']:>5.1f}/s {r['frames']:>7} {r['sent']:>8} {r['accepted']:>9} {r['rejected']:>9} "
                  f"{r['lost']:>6} {100.0 * r['lost'] / r['sent']:>6.2f}% {str(r['rssi']):>5}dB"
                  + ("   DEVICE RESTARTED" if r["reboot"] else "")
                  + ("   more accepted than sent: is something else sending?" if r["accepted"] > r["sent"] else ""))
        after_all = dev.status()
    except KeyboardInterrupt:
        problem = "stopped by Ctrl-C"
    except OSError as e:
        problem = f"lost contact with the device: {e}"
    finally:
        if not args.stay and was_mode in MODE_URLS:
            try:
                dev.http(MODE_URLS[was_mode])
                print(f"\nDevice put back in mode {was_mode} ({MODE_NAMES.get(was_mode, '?')}).")
            except OSError:
                print(f"\nCould NOT put the device back in mode {was_mode}; choose it on the device's web page.")
        else:
            print("\nThe device is left in pixel stream mode.")

    if problem:
        print(f"\nTest incomplete: {problem}.")
    if not results:
        sys.exit(1)

    sent = sum(r["sent"] for r in results)
    lost = sum(r["lost"] for r in results)
    rejected = sum(r["rejected"] for r in results)
    p = lost / sent
    http = sorted(dev.http_ms)
    print("\nSummary")
    print(f"  packets sent {sent}, lost {lost} ({100.0 * p:.2f}%), rejected by the device {rejected}"
          + (f" (last reason: {results[-1]['last_error']})" if rejected else ""))
    print(f"  a {per_frame}-packet picture sent once arrives whole about {100.0 * (1.0 - p) ** per_frame:.1f}% of the time;"
          f" sent three times, at least one copy arrives whole {100.0 * (1.0 - (1.0 - (1.0 - p) ** per_frame) ** 3):.2f}% of the time")
    print(f"  web requests to the device took {http[0]:.0f}-{http[-1]:.0f} ms (middle {http[len(http) // 2]:.0f} ms)")
    if not problem:
        print(f"  during the test: wifi drops {delta(after_all, before_all, 'wifi_drops')}, "
              f"abnormal resets {after_all.get('abnormal_resets')}, lowest free memory {after_all.get('heap_min_free')}")
    slow = [r for r in results if r["fps"] <= 15]
    fast = [r for r in results if r["fps"] > 15]
    slow_p = sum(r["lost"] for r in slow) / max(1, sum(r["sent"] for r in slow))
    fast_p = sum(r["lost"] for r in fast) / max(1, sum(r["sent"] for r in fast))
    print("\nWhat it means")
    if lost == 0 and rejected == 0:
        print("  Nothing was lost. If the lights still misbehave, the network is not the cause: look at the")
        print("  pixel count and colour order on the device's page, and at the LED wiring and power.")
    else:
        if rejected:
            print("  Some packets arrived damaged or were not ours (rejected). Is another program sending to the device?")
        if slow and fast and fast_p > 4 * slow_p + 0.002:
            print("  Loss rises with speed: the link (or the device) cannot keep up at the faster rates. Slower shows will be cleaner.")
        elif lost:
            print("  Packets are lost even at slow speeds: that is the WiFi link itself (distance, walls, interference),")
            print("  not the speed of the show.")
        rssi = [r["rssi"] for r in results if isinstance(r["rssi"], (int, float))]
        if rssi and min(rssi) <= -75:
            print(f"  The signal is weak ({min(rssi)} dBm; -67 or better is comfortable). Moving the access point or the device's")
            print("  antenna, or adding an access point nearer the lights, should help more than any software change.")
    sys.exit(0 if not problem else 1)


if __name__ == "__main__":
    main()
