# ledspan: find LED positions with the arrow keys

`tools/ledspan.py` lights a group of LEDs and lets you grow, shrink and slide it
from the keyboard, printing the position as you go. It is for working out where
things are on the string: which LED is at the corner of the roof, how many
cover a window, and so on.

It uses the pixel stream mode and switches the device to it on its own.

## Set it up

Edit the three settings at the top of `tools/ledspan.py`:

| Setting | Meaning |
|---|---|
| `DEVICE` | IP address or name of the lights |
| `COLOR` | starting colour of the lit LEDs, as `RRGGBB` |
| `TOTAL` | number of LEDs in the string (1-500) |

Then run it from a terminal (Linux or macOS):

```
python3 tools/ledspan.py
```

## Keys

| Key | Does |
|---|---|
| Up | one more LED lit (added on the right) |
| Down | one fewer LED lit |
| Right / Left | slide the whole lit group one LED along the string |
| `c` | type a new colour, e.g. `00ff00`, then Enter |
| Enter | announce the position (a line marked `>>>`) |
| `q` | quit; the LEDs stay as they are |

Holding a key repeats it.

## Reading the output

Every keypress prints a line like this:

```
right         l=9, r=19, t=11   (strip has 200, indexes 0-199)
```

- `l` is the first lit LED and `r` the last. **Indexes start at 0**, so the
  first LED on the string is 0.
- `t` is how many are lit (`r - l + 1`).

These are the same numbers the show language uses: the group above is
`@9 11*white` in `tools/pixelpaint.py` (see [WRITING_SHOWS.md](WRITING_SHOWS.md)).

## Good to know

- The group stops at the ends of the string; it does not wrap round.
- If the device's own pixel count (main web page) is lower than `TOTAL`, the
  script says so at start: LEDs past the device's count will not light.
- Colours are scaled by the device's global brightness.
- Leaving the script does not change the mode. Pick another mode in the web UI
  to go back to a normal show.
