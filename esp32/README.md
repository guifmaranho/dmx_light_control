# ESP32 DMX relay

Firmware that turns an ESP32 into a 1-channel DMX relay, for devices that have no DMX
input of their own: the smoke machine and the black lights. Each device gets its own
ESP32 unit on the DMX chain, and each unit has a small web page for status and settings.

| Unit | `UNIT_TYPE` | What the relay does |
|---|---|---|
| Smoke machine | `UNIT_FOG` | Wired across the remote's fire button |
| Black light | `UNIT_LIGHT` | Switches the light's mains live wire |

## Behaviour

| | Smoke machine | Black light |
|---|---|---|
| DMX value ≥ 140 | Fog on | Light on |
| DMX value ≤ 115 | Fog off | Light off |
| DMX signal lost (1 s) | Fog off | Keeps last state |
| Max continuous on-time | 10 s, re-arms when the channel goes low | None |
| Panel button / web button | One 5 s burst, press again to stop | Toggle on/off |

Between 115 and 140 the output keeps its previous state, so it doesn't flicker around
the threshold. On the black light, the last action wins: a button press overrides DMX
until the DMX channel changes again.

## Hardware (per unit)

- ESP32 dev board (4 MB flash)
- 3.3 V RS-485 transceiver module (MAX3485 / SP3485)
- Relay module, contacts rated 250 VAC / 10 A
- Push button, 3 LEDs with 330 Ω resistors
- XLR IN (and THRU on all but the last unit); 120 Ω terminator on the last unit

| ESP32 pin | Connects to |
|---|---|
| GPIO 16 | RS-485 RO |
| GPIO 17 | RS-485 DI |
| GPIO 21 | RS-485 DE + RE (or tie both to GND) |
| GPIO 26 | Relay IN |
| GPIO 13 | Push button (other leg to GND) |
| GPIO 25 | Power LED |
| GPIO 32 | DMX LED |
| GPIO 33 | Output LED |

XLR pin 1 → GND, pin 2 → B (Data −), pin 3 → A (Data +).

**Mains safety:** check the smoke machine's remote cable with a multimeter before
connecting anything; on many cheap machines it carries mains voltage. Keep mains and
low-voltage parts apart in a closed box.

## Flashing

1. Arduino IDE 2 with the Espressif ESP32 board package and the **esp_dmx** library
   (Library Manager).
2. **Tools → Partition Scheme → Minimal SPIFFS (1.9MB APP with OTA)**.
3. Set `UNIT_TYPE` at the top of `dmx_relay/dmx_relay.ino`, then upload over USB once.

Later updates go over Wi-Fi: **Sketch → Export Compiled Binary**, then upload the
`.bin` on the web page under *Firmware update*.

**One `.bin` per unit.** The fog and black-light firmware differ, so export twice:
once with `UNIT_TYPE = UNIT_FOG` and once with `UNIT_TYPE = UNIT_LIGHT`. Renaming the
files straight away (for example `dmx_relay_fog.bin` and `dmx_relay_light.bin`) avoids
mix-ups.

From version 2.2.0, each build carries a tag naming its unit, and a unit refuses a
`.bin` built for the other one: the page says *Update FAILED* with the reason, and the
current firmware keeps running. A `.bin` without a tag (older than 2.2.0) is refused
too. This matters most for the smoke machine: black-light firmware would keep it
firing when the DMX signal drops, and has no 10-second limit.

## Web page

1. On first boot the unit creates the network `dmx-fog-setup` or
   `dmx-blacklight-setup` (password `dmxsetup`). Connect and open `http://192.168.4.1`.
2. Log in as `admin` / `dmxadmin`, and change the password under *Settings*.
3. Enter your home Wi-Fi under *Wi-Fi*. After the reboot, open `http://dmx-fog.local`
   or `http://dmx-blacklight.local`, or the IP shown in your router.

The page shows the DMX signal, channel, channel value and output state, and has the
same button as the panel. Settings: DMX channel, device name, physical button on/off,
admin password, Wi-Fi, and DHCP or fixed IP.

## LEDs

| LED | Meaning |
|---|---|
| Power | Heartbeat = running on Wi-Fi, slow blink = setup network, fast blink = connecting |
| DMX | On = valid DMX signal |
| Output | On = relay on, fast blink = fog stopped by the 10 s limit |

## Factory reset

Hold the BOOT button for 10 seconds. A short press on BOOT works like the panel button.

## Matching `fixtures.txt`

Each unit's DMX channel must match the address of its fixture in `fixtures.txt`:
`e1` for the smoke machine and `d1` for the black light. The firmware's defaults
already match the current file, so a freshly flashed unit is right from the first
boot:

| Unit | Fixture | Default channel |
|---|---|---|
| Smoke machine | `e1` | 162 |
| Black light | `d1` | 161 |

If you move them (for example to 193 and 194 when c1 and c2 are connected again),
change the channel on each unit's web page. Then `set d1 on 255` and
`set e1 smoke 255` in `dmx.py` drive the relays.
