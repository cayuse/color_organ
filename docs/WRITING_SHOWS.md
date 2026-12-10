# Writing shows for the pixel stream mode

A show is a list of **frames** (pictures of the whole strip) with a **hold**
(how long each stays up). `tools/pixelpaint.py` reads the show on your computer
and sends each frame to the device at the right moment. The device itself knows
nothing about the show: it just displays the last frame it was sent.

```
python3 tools/pixelpaint.py <device> --file shows/example.txt --loop
```

`<device>` is its IP address or name. The script switches the device to pixel
stream mode on its own. Ctrl-C stops the show; the last frame stays on the strip.

## 1. Draw one frame

A frame is a line of items, painted from the first bulb (pixel 0) onwards.

| Item | Paints |
|---|---|
| `red`, `ff0000`, `f00`, `#ff0000` | one pixel |
| `5*white` | five pixels |
| `3*(red green blue)` | the group, three times (groups can nest) |
| `*blue` | blue from here to the end of the strip |
| `+10` | nothing: skips ten pixels |
| `@100` | nothing: jumps to pixel 100 |

Colour names: `red green blue white warm yellow orange gold purple pink cyan
magenta`, and `off` (or `black`).

```
20*red 20*green *blue
25*(warm warm off off)
@50 10*white
*blue @0 5*white
```

The last line shows a handy trick: fill the whole strip first, then jump back
and paint details over it. Anything past the end of the strip is ignored, so a
show written for 200 bulbs still runs on 100.

Try frames at the interactive prompt before putting them in a file:

```
python3 tools/pixelpaint.py <device>
paint> 20*red 20*green *blue
```

## 2. Add time

| Item | Meaning |
|---|---|
| `~500` | hold this frame for 500 ms |
| `;` | end of the frame (in a file, a new line does the same) |
| `add` at the start of a frame | keep the previous frame and paint over it |
| `clear` | a blank frame |

Every frame starts from a blank strip unless it begins with `add`.

```
*red ~500 ; *green ~500 ; *blue ~500
clear ~300 ; add 20*green ~300 ; add @20 20*red ~300
```

A frame without a `~` is held for `--delay` milliseconds (0 if you do not give
one), so `--delay 250` is a quick way to set one speed for a whole show.

## 3. Put it in a file

One frame per line. Blank lines are ignored and lines starting with `//` are
comments. See `shows/example.txt`.

```
// two-colour chase
50*(red red off off) ~250
50*(off off blue blue) ~250
```

| Flag | Effect |
|---|---|
| `--file show.txt` | play the frames in the file |
| `--loop` | repeat until Ctrl-C |
| `--loop 5` | play five times, then stop |
| `--delay 250` | hold for frames without their own `~` |
| `--pixels 100` | pretend the strip has this many pixels (default: ask the device) |

A looped show needs a hold somewhere; the script refuses to loop frames that
all have a hold of 0.

## 4. Movement: generate the file

The language has no variables, so anything that moves is a lot of nearly
identical frames. Write those with a few lines of code instead of by hand. This
makes a white dot run down a 200-bulb strip on a dim blue background:

```python
with open("shows/runner.txt", "w") as f:
    for i in range(200):
        f.write(f"*000020 @{i} 3*white ~30\n")
```

Or skip the file and send frames straight from Python. A frame is a dictionary
of pixel number to (red, green, blue):

```python
import sys, time
sys.path.insert(0, "tools")
import pixelpaint

dev = pixelpaint.Device("<device>", pixelpaint.PORT)
pixels = dev.enter_stream_mode()          # switches the mode, returns the strip length
for step in range(pixels):
    frame = {i: (0, 0, 32) for i in range(pixels)}
    frame[step] = (255, 255, 255)
    dev.send(frame)                       # dev.send(frame, clear=False) paints over instead
    time.sleep(0.03)
```

## Brightness

Put a comma and a level after a colour to dim it. The level is in hex, one or
two digits; out of the box the scale is `0` (off) to `ff` (full):

```
*red,80                     the whole strip red at half brightness
5*gold,40 5*gold,80 5*gold  three steps up to full
3*(red green),20            a level on a group dims everything in it
```

Two hex digits per pixel is a lot to write by hand, so you can pick a smaller
scale. A line that says `levels 0-8` makes `0` off and `8` full for every frame
after it (`--levels 0-8` on the command line does the same for the whole run):

```
levels 0-8
*blue,1 ~200
*blue,2 ~200
*blue,4 ~200
*blue,8 ~200
```

The scale is written in decimal (`0-8`, `0-16`, `0-255`); the levels in the
frames are always hex, so a scale up to `0-15` needs only one digit (`red,0` to
`red,f`), and on `0-16` full is `red,10`. The script spreads your scale evenly
over the device's 0-255, and a level outside the scale is reported as an error.
A level is never mistaken for a colour: `red,green` and `red,f00` are still two
pixels. Brightness is worked out on the computer and sent as ordinary colours,
so it works with any firmware.

### A brightness for every pixel from Python (raw pixels, firmware 2.4.0 or newer)

`dev.send_raw()` takes a list with one entry per pixel, `(red, green, blue)` or
`(red, green, blue, intensity)`. Intensity 255 is the colour as given and 0 is
off, so a pixel can be faded without working out a new colour for it:

```python
if not dev.supports_raw():
    sys.exit("this firmware is too old for raw pixels")
for level in range(0, 256, 5):
    dev.send_raw([(255, 170, 0, level)] * pixels)     # the whole strip fades up in gold
    time.sleep(0.03)
```

Every pixel costs four bytes whatever its colour, and one network packet holds
365 of them; a longer strip is sent as two packets. `dev.send_raw(list, first=100,
clear=False)` paints only the pixels from 100 onwards and leaves the rest alone.
`python3 tools/pixelpaint.py <device> --demo --raw` shows it working.

## Good to know

- **Brightness.** Colours are scaled by the global brightness on the device's
  main page, so `ffffff` is only full white with the slider at 255.
- **Speed.** 30 frames a second (`~33`) is a safe target. Measured on a 200-bulb
  string: at 30 every frame was shown, at 60 all but one or two in 240, and
  asking for 100 gave about 90. A longer string is slower in proportion (the
  LEDs take 30 microseconds each), so 400 bulbs top out near 65.
- **The computer has to stay on.** The show runs on the PC. If the script stops,
  the strip keeps the last frame.
- **Not remembered.** After a restart or power cut the device returns to its
  last normal mode, not to pixel stream mode. Start the script again to resume.
- **Lost frames.** Frames travel over WiFi without acknowledgement, so one can
  occasionally go missing. With `add` frames that means a step of a build-up can
  be skipped until the show comes round again.
- **Packet format.** To drive the strip from something other than this script,
  see the top of `pixelstream.h`.
