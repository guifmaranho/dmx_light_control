"""Interactive DMX512 console for FTDI-based USB-to-RS485 adapters (Open DMX style).

A background thread keeps sending the full 512-channel universe ~40 times a second;
the prompt only changes the values it sends. Run:  python dmx.py   (then type 'help').

Scenes (.scene) and sequences (.seq) live in the 'scenes' folder next to this script.
"""
import argparse
import ctypes as C
import re
import threading
import time
from pathlib import Path

FT_OPEN_BY_SERIAL_NUMBER = 1
FRAME_TIME = 513 * 44e-6 + 0.001  # 513 bytes x 11 bits @ 250 kbaud, plus margin
SCENE_DIR = Path(__file__).resolve().parent / "scenes"
NAME_RE = re.compile(r"^[A-Za-z0-9_-]+$")

HELP = """\
Channels:  5   1-4   1,3,7   1-3,10      Values:  0-255  or  0%-100%
  set <channels> <value>            e.g.  set 1 255   set 2-4 50%
  fade <channels> <value> <secs>    e.g.  fade 1 0 2.5
  show                              list channels that are not 0 (and what is playing)
  blackout                          all channels to 0
Scenes and sequences (files in the 'scenes' folder):
  scene <name> [secs]               load <name>.scene, optionally fading over secs
  save <name>                       save current values to <name>.scene (overwrites)
  play <name>                       run <name>.seq in the background
  stop                              stop the running sequence (lights keep current values)
  list                              list available scenes and sequences
  help                              this text
  quit                              blackout and exit"""


class DmxOut:
    def __init__(self, serial=None):
        self.d = C.WinDLL("ftd2xx.dll")
        self.h = C.c_void_p()
        if serial:
            st = self.d.FT_OpenEx(serial.encode(), FT_OPEN_BY_SERIAL_NUMBER, C.byref(self.h))
        else:
            st = self.d.FT_Open(0, C.byref(self.h))
        if st != 0:
            raise SystemExit(f"Could not open FTDI adapter (status {st}). "
                             "Is it plugged in, and closed in QLC+/PuTTY/other apps?")
        self._check(self.d.FT_ResetDevice(self.h), "reset")
        self._check(self.d.FT_SetBaudRate(self.h, 250000), "baud rate")
        self._check(self.d.FT_SetDataCharacteristics(self.h, 8, 2, 0), "8N2")  # 8 bits, 2 stop, no parity
        self._check(self.d.FT_SetFlowControl(self.h, 0, 0, 0), "flow control")
        self.d.FT_ClrRts(self.h)
        self.d.FT_Purge(self.h, 3)

        self.levels = [0.0] * 513          # index 0 = start code, 1..512 = channels
        self.fades = {}                    # ch -> (start_val, end_val, t0, duration)
        self.lock = threading.Lock()
        self.running = True
        self.frames = 0
        self.thread = threading.Thread(target=self._loop, daemon=True)
        self.thread.start()

    def _check(self, status, what):
        if status != 0:
            raise SystemExit(f"FTDI error {status} while setting {what}")

    def _loop(self):
        buf = (C.c_ubyte * 513)()
        written = C.c_ulong()
        while self.running:
            t = time.perf_counter()
            with self.lock:
                for ch, (a, b, t0, dur) in list(self.fades.items()):
                    k = min(1.0, (t - t0) / dur)
                    self.levels[ch] = a + (b - a) * k
                    if k >= 1.0:
                        del self.fades[ch]
                for i in range(1, 513):
                    buf[i] = int(round(self.levels[i]))
            buf[0] = 0  # DMX start code
            self.d.FT_SetBreakOn(self.h)       # BREAK: line low >= 88 us
            time.sleep(0.0002)
            self.d.FT_SetBreakOff(self.h)      # Mark-after-break comes from USB turnaround
            if self.d.FT_Write(self.h, buf, 513, C.byref(written)) != 0:
                print("\n[write error - adapter unplugged?]")
                self.running = False
                break
            self.frames += 1
            # Don't start the next BREAK until this frame has left the wire.
            while time.perf_counter() - t < FRAME_TIME + 0.0002:
                time.sleep(0.001)

    def set(self, chans, value):
        with self.lock:
            for ch in chans:
                self.fades.pop(ch, None)
                self.levels[ch] = value

    def fade(self, chans, value, secs):
        self.apply({ch: value for ch in chans}, secs)

    def apply(self, targets, secs=0.0):
        """Move each channel in targets {ch: value} to its value, fading over secs."""
        now = time.perf_counter()
        with self.lock:
            for ch, value in targets.items():
                if secs <= 0:
                    self.fades.pop(ch, None)
                    self.levels[ch] = value
                else:
                    self.fades[ch] = (self.levels[ch], value, now, secs)

    def snapshot(self):
        with self.lock:
            return [int(round(v)) for v in self.levels]

    def close(self):
        self.set(range(1, 513), 0)
        time.sleep(0.15)                   # let a few blackout frames go out
        self.running = False
        self.thread.join(timeout=1)
        self.d.FT_Close(self.h)


# ---------- parsing ----------

def parse_channels(text):
    chans = []
    for part in text.split(","):
        if "-" in part:
            a, b = (int(x) for x in part.split("-", 1))
            chans.extend(range(min(a, b), max(a, b) + 1))
        else:
            chans.append(int(part))
    bad = [c for c in chans if not 1 <= c <= 512]
    if bad:
        raise ValueError(f"channel out of range 1-512: {bad[0]}")
    return chans


def parse_value(text):
    if text.endswith("%"):
        pct = float(text[:-1])
        if not 0 <= pct <= 100:
            raise ValueError("percent must be 0-100")
        return pct * 255 / 100
    v = int(text)
    if not 0 <= v <= 255:
        raise ValueError("value must be 0-255")
    return v


def parse_secs(text):
    secs = float(text.rstrip("s"))
    if secs < 0:
        raise ValueError("time must be 0 or more")
    return secs


def file_lines(path):
    """Yield (line_number, words) for non-empty, non-comment lines."""
    for n, line in enumerate(path.read_text(encoding="utf-8-sig").splitlines(), 1):
        line = line.split("#", 1)[0].strip()
        if line:
            yield n, line.split()


def scene_path(name, ext):
    if not NAME_RE.match(name):
        raise ValueError(f"bad name '{name}' (use letters, digits, - and _)")
    return SCENE_DIR / f"{name}{ext}"


def load_scene(name):
    """Return the full 512-channel look of a scene: listed channels set, the rest 0."""
    targets = {ch: 0 for ch in range(1, 513)}
    if name.lower() == "blackout":
        return targets
    path = scene_path(name, ".scene")
    if not path.exists():
        raise ValueError(f"scene not found: {path}")
    for n, words in file_lines(path):
        if len(words) != 2:
            raise ValueError(f"{path.name} line {n}: expected '<channels> <value>'")
        try:
            value = parse_value(words[1])
            for ch in parse_channels(words[0]):
                targets[ch] = value
        except ValueError as e:
            raise ValueError(f"{path.name} line {n}: {e}") from None
    return targets


def save_scene(name, levels):
    path = scene_path(name, ".scene")
    SCENE_DIR.mkdir(exist_ok=True)
    lines = [f"# Scene '{name}', saved {time.strftime('%Y-%m-%d %H:%M')}",
             "# <channels> <value>   (channels not listed are 0)"]
    lines += [f"{ch} {levels[ch]}" for ch in range(1, 513) if levels[ch]]
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return path


def load_sequence(name):
    """Return (steps, loop) where steps = [(scene_name, targets, fade, hold), ...].

    Every scene is loaded up front, so a typo fails before anything plays."""
    path = scene_path(name, ".seq")
    if not path.exists():
        raise ValueError(f"sequence not found: {path}")
    steps, loop = [], False
    for n, words in file_lines(path):
        try:
            if words[0].lower() == "loop" and len(words) == 1:
                loop = True
                continue
            if loop:
                raise ValueError("'loop' must be the last line")
            if len(words) != 3:
                raise ValueError("expected '<scene> <fade secs> <hold secs>' or 'loop'")
            steps.append((words[0], load_scene(words[0]), parse_secs(words[1]), parse_secs(words[2])))
        except ValueError as e:
            raise ValueError(f"{path.name} line {n}: {e}") from None
    if not steps:
        raise ValueError(f"{path.name}: no steps")
    if loop and sum(f + h for _, _, f, h in steps) <= 0:
        raise ValueError(f"{path.name}: a looping sequence needs some fade or hold time")
    return steps, loop


# ---------- sequence player ----------

class Player:
    def __init__(self, dmx):
        self.dmx = dmx
        self.thread = None
        self.stop_evt = threading.Event()
        self.status = ""

    def play(self, name):
        steps, loop = load_sequence(name)      # raises before stopping the current one
        self.stop()
        self.stop_evt = threading.Event()
        self.thread = threading.Thread(target=self._run, args=(name, steps, loop, self.stop_evt),
                                       daemon=True)
        self.thread.start()

    def _run(self, name, steps, loop, stop_evt):
        while True:
            for i, (scene, targets, fade, hold) in enumerate(steps, 1):
                self.status = f"playing '{name}': step {i}/{len(steps)} ({scene})"
                self.dmx.apply(targets, fade)
                if stop_evt.wait(fade + hold):
                    return
            if not loop:
                break
        self.status = f"sequence '{name}' finished"

    def stop(self):
        if self.thread and self.thread.is_alive():
            self.stop_evt.set()
            self.thread.join(timeout=1)
            self.status = "stopped"

    @property
    def playing(self):
        return bool(self.thread and self.thread.is_alive())


# ---------- console ----------

def run_command(line, dmx, player):
    """Execute one console line. Returns False when the user asked to quit."""
    cmd, *rest = line.split()
    cmd = cmd.lower()
    if cmd in ("quit", "exit", "q"):
        return False
    elif cmd in ("help", "?"):
        print(HELP)
    elif cmd == "set" and len(rest) == 2:
        dmx.set(parse_channels(rest[0]), parse_value(rest[1]))
    elif cmd == "fade" and len(rest) == 3:
        dmx.fade(parse_channels(rest[0]), parse_value(rest[1]), parse_secs(rest[2]))
    elif cmd == "show":
        lv = dmx.snapshot()
        on = [f"{ch}={lv[ch]}" for ch in range(1, 513) if lv[ch]]
        print("  ".join(on) if on else "(all channels 0)")
        print(f"[{dmx.frames} frames sent]" + (f"  [{player.status}]" if player.status else ""))
    elif cmd == "blackout":
        dmx.set(range(1, 513), 0)
    elif cmd == "scene" and len(rest) in (1, 2):
        dmx.apply(load_scene(rest[0]), parse_secs(rest[1]) if len(rest) == 2 else 0)
    elif cmd == "save" and len(rest) == 1:
        print(f"Saved {save_scene(rest[0], dmx.snapshot())}")
    elif cmd == "play" and len(rest) == 1:
        player.play(rest[0])
    elif cmd == "stop":
        player.stop()
    elif cmd == "list":
        scenes = sorted(p.stem for p in SCENE_DIR.glob("*.scene"))
        seqs = sorted(p.stem for p in SCENE_DIR.glob("*.seq"))
        print("Scenes:    " + (", ".join(scenes) or "(none)") + "   (+ built-in: blackout)")
        print("Sequences: " + (", ".join(seqs) or "(none)"))
    else:
        print("Unknown or incomplete command. Type 'help'.")
    return True


def main():
    ap = argparse.ArgumentParser(description="Interactive DMX console for FTDI USB-RS485 adapters")
    ap.add_argument("--serial", help="FTDI serial number (default: first FTDI device)")
    ap.add_argument("--scene", help="load this scene at startup")
    ap.add_argument("--play", help="start this sequence at startup")
    args = ap.parse_args()

    # Check startup files before opening the adapter, so a typo doesn't flash the lights.
    try:
        start_scene = load_scene(args.scene) if args.scene else None
        if args.play:
            load_sequence(args.play)
    except ValueError as e:
        raise SystemExit(f"Error: {e}")

    dmx = DmxOut(args.serial)
    player = Player(dmx)
    if start_scene:
        dmx.apply(start_scene)
    if args.play:
        player.play(args.play)
    print("DMX output running (~40 frames/s). Type 'help' for commands.")
    try:
        while dmx.running:
            try:
                line = input("dmx> ").lstrip("﻿").strip()
            except EOFError:
                break
            if not line:
                continue
            try:
                if not run_command(line, dmx, player):
                    break
            except (ValueError, OSError) as e:
                print(f"Error: {e}")
    except KeyboardInterrupt:
        print()
    finally:
        player.stop()
        dmx.close()
        print("Blackout sent, adapter closed.")


if __name__ == "__main__":
    main()
