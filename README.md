# dmx_light_control

A small command-line DMX512 console for Windows that drives DMX lights through a
cheap FTDI-based USB-to-RS485 adapter ("Open DMX" style). You can set channels by
hand, save and recall scenes, and play timed sequences of scenes.

- [Requirements](#requirements)
- [Wiring](#wiring)
- [Starting the console](#starting-the-console)
- [Manual commands](#manual-commands)
- [Scenes](#scenes)
- [Sequences](#sequences)
- [Using several lights](#using-several-lights)
- [How it works](#how-it-works)
- [Troubleshooting](#troubleshooting)

## Requirements

- **Windows** with **Python 3.8+**. No extra Python packages are needed.
- **A USB-to-RS485 adapter built on an FTDI chip**, such as the FT232R. Boards sold as
  "USB to 485" with a green 3-pin screw terminal (A, B, GND) work. The chip's factory
  settings are fine: no firmware or EEPROM changes are needed.
- **FTDI's driver** (CDM / D2XX), which installs `ftd2xx.dll`. Windows usually installs
  it automatically; if not, get it from FTDI's website.

A plain USB-to-TTL or USB-to-RS232 adapter will **not** work: DMX needs an RS-485
signal.

## Wiring

Connect the adapter's terminal to the DMX input (XLR) of the first light:

| Adapter terminal | XLR pin | DMX signal |
|---|---|---|
| GND | 1 | Ground / shield |
| B (−) | 2 | Data − |
| A (+) | 3 | Data + |

- **Chain the lights:** connect each light's DMX OUT to the next light's DMX IN.
- **Terminate the chain:** put a 120 Ω terminator, or a resistor between pins 2 and 3,
  on the last light's OUT. This matters most with long cables or many lights.
- **If the lights don't react:** first check that GND and B aren't swapped, then try
  swapping A and B. Some boards print those two labels the wrong way round.
- **On each light:** select DMX mode and set its start address.

## Starting the console

```
python dmx.py
```

The console opens the first FTDI adapter it finds and starts sending at once, with
every channel at 0. Type commands at the `dmx>` prompt.

**Options:**

| Option | Meaning |
|---|---|
| `--scene <name>` | Load a scene as soon as it starts |
| `--play <name>` | Start a sequence as soon as it starts |
| `--serial <serial>` | Choose an adapter by its FTDI serial number (when several are plugged in) |

```
python dmx.py --scene warm
python dmx.py --play demo
```

Scene and sequence files named on the command line are checked before the adapter
opens, so a typo stops the program before the lights change.

**Only one program can use the adapter at a time.** Close QLC+, PuTTY or any other
`dmx.py` window first.

To exit, type `quit` or press **Ctrl+C**. Both black out all lights before closing.
Closing the window instead just stops the signal, and what the lights do then depends
on each light: some go dark, some hold their last look.

## Manual commands

**Channels** are numbered 1–512 and can be written as:

| You type | Channels |
|---|---|
| `5` | Channel 5 |
| `1-4` | Channels 1 to 4 |
| `1,3,7` | Channels 1, 3 and 7 |
| `1-3,10` | Channels 1, 2, 3 and 10 |

**Values** are `0`–`255`, or a percentage such as `50%`.

| Command | What it does | Example |
|---|---|---|
| `set <channels> <value>` | Set channels at once | `set 1 255`, `set 2-4 50%` |
| `fade <channels> <value> <secs>` | Fade channels to a value | `fade 1 0 2.5` |
| `show` | List channels that aren't 0, the frames sent, and what's playing | `show` |
| `blackout` | Set every channel to 0 | `blackout` |
| `scene <name> [secs]` | Load a scene, optionally fading over *secs* | `scene warm`, `scene blue 2` |
| `save <name>` | Save the current values as a scene | `save mylook` |
| `play <name>` | Run a sequence in the background | `play demo` |
| `stop` | Stop the running sequence | `stop` |
| `list` | List available scenes and sequences | `list` |
| `help` | Show the command summary | `help` |
| `quit` | Black out and exit (`exit` and `q` also work) | `quit` |

Fades run in the background, so the prompt returns at once. A `set` on a channel that
is fading cancels that channel's fade.

**Example session:**

```
dmx> set 1 255          # dimmer (on many lights) to full
dmx> set 2 255          # red to full
dmx> fade 3 128 2       # bring green to half over 2 seconds
dmx> show
1=255  2=255  3=128
[812 frames sent]
dmx> save orange
Saved ...\scenes\orange.scene
dmx> blackout
dmx> scene orange 3     # fade back to it over 3 seconds
```

**Finding out what a light's channels do.** If you don't have the manual, set the
light's address to 1 and test one channel at a time. Keep channel 1 up, because on
many lights it's the master dimmer and nothing shows while it's at 0:

```
dmx> set 1 255
dmx> set 2 255      # watch, then:
dmx> set 2 0
dmx> set 3 255      # and so on
```

Some channels change function depending on the value, for example "0–9 off, 10–255
strobe". A slow sweep shows where the light's behaviour changes:

```
dmx> fade 7 255 10
```

## Scenes

A scene is a saved look: a value for each channel. Scenes are text files ending in
`.scene` in the `scenes` folder.

### Scene file format

One `<channels> <value>` pair per line, written the same way as in `set`. Text after
`#` is a comment.

```
# scenes/warm.scene
1 60%       # dimmer
2 255       # red
3 160       # green
4 60        # blue
```

- **Unlisted channels go to 0.** A scene is a complete look, not a change on top of
  what's showing.
- **Later lines win.** If a channel appears twice, the later line's value is used.
- **`blackout` is built in:** it's an all-zero scene that needs no file.

### Creating a scene

- **Easiest:** set up the look in the console, then `save <name>`. This writes
  `scenes/<name>.scene` and **overwrites** a file of that name without asking.
- **By hand:** create `scenes/<name>.scene` in any text editor.

Names may use only letters, digits, `-` and `_`.

### Using a scene

```
dmx> scene warm         # switch instantly
dmx> scene warm 2       # fade from the current look over 2 seconds
```

Or at startup: `python dmx.py --scene warm`.

## Sequences

A sequence plays scenes one after another, each with a fade time and a hold time.
Sequences are text files ending in `.seq` in the `scenes` folder.

### Sequence file format

One step per line: `<scene> <fade secs> <hold secs>`. Each step fades into its scene,
then holds it. An optional last line `loop` makes the sequence repeat until `stop`.

```
# scenes/demo.seq
warm      2    3     # fade to warm over 2 s, hold 3 s
red       1    2
blue      1    2
blackout  2    1
loop
```

- **Steps:** each one names a scene file (without `.scene`) or the built-in `blackout`.
- **Instant changes:** use a fade of `0`.
- **Without `loop`:** the sequence plays once and the lights stay on the last scene.
- **Comments:** text after `#` is ignored.

### Running a sequence

```
dmx> play demo          # starts in the background; the prompt stays usable
dmx> show               # shows e.g. [playing 'demo': step 2/4 (red)]
dmx> stop               # stop; lights keep their current values
```

Or at startup: `python dmx.py --play demo`.

- **Checked before playing:** `play` loads every scene in the sequence first. A missing
  scene or bad value gives an error with the file name and line number, and nothing
  starts. A sequence that's already running carries on.
- **Starting another sequence** stops the current one.
- **Manual commands still work during a sequence,** but the next step overwrites them.
- **`stop` during a fade:** the fade in progress finishes, then everything holds.

## Using several lights

Each light uses a block of consecutive channels starting at its **DMX address**. Give
each light its own block so the blocks don't overlap: the next light's address is the
previous address plus that light's channel count.

Example with three types of light using 8, 7 and 4 channels:

| Lights | Channels each | Addresses | Channels used |
|---|---|---|---|
| Type A ×4 | 8 | 1, 9, 17, 25 | 1–32 |
| Type B ×6 | 7 | 33, 40, 47, 54, 61, 68 | 33–74 |
| Type C ×2 | 4 | 75, 79 | 75–82 |

Here light B2's red channel would be its address plus the red channel's position minus
1. For example, if red is the 2nd channel, B2's red is channel 40 + 2 − 1 = 41.

- **Set every light of a type to the same channel mode,** so they all use the same
  number of channels.
- **Lights at the same address** do exactly the same thing. That's useful when you
  never need them to differ.
- **Leaving gaps** (for example starting each type at 1, 101, 201) makes addresses
  easier to remember and leaves room to add lights.

A scene for several lights just lists every channel involved, so it can help to add
comments naming the lights:

```
# scenes/stage_blue.scene
# A1-A4 (8 ch: dimmer red green blue white strobe mode macro)
1,9,17,25 255       # dimmers
4,12,20,28 255      # blue
# C1-C2 (4 ch: dimmer red green blue)
75,79 255
78,82 255
```

## How it works

- **Background sender:** a thread sends the whole 512-channel universe in a loop,
  about 40 times a second. Commands only change the values it sends next, so lights
  always get the continuous signal DMX expects.
- **Each frame** is a *break* (the line held low for about 0.2 ms), a start code of
  `0`, then 512 channel bytes, at 250,000 baud with 8 data bits, no parity and 2 stop
  bits.
- **Pacing:** the sender waits for each frame (about 23 ms) to finish before the next
  break, so frames aren't cut short.
- **Fades** are worked out by the sending thread on every frame.
- **Sequences** run in their own thread, which applies each step's scene and waits.
- **Values live only in memory,** apart from scenes you save, and every run starts at
  all zeros.

The adapter is controlled through FTDI's `ftd2xx.dll` using Python's `ctypes`, not
through its COM port, because the COM port can't produce DMX's break timing reliably.

## Troubleshooting

| Problem | What to check |
|---|---|
| `Could not open FTDI adapter (status 3)` | Another program has the adapter open (QLC+, PuTTY, another `dmx.py`), or it's unplugged. |
| `Could not find module 'ftd2xx.dll'` | Install FTDI's D2XX/CDM driver. |
| Commands work but the lights don't react | Check the wiring (GND/B swapped is common), try swapping A and B, check each light is in DMX mode at the right address, and raise the dimmer channel. |
| The light flickers or acts randomly | Add a 120 Ω terminator on the last light, check the cables, and make sure lights' channel blocks don't overlap. |
| `Error: scene not found` | The file must be `scenes/<name>.scene` next to `dmx.py`; type the name without `.scene`. |
| `Error: <file> line N: ...` | Fix that line in the scene or sequence file; nothing was applied. |
