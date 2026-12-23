# MakerWorld listing work-sheet

> **Published**: https://makerworld.com/en/models/3199590-airring-air-quality-monitor-mqtt
>
> What follows is the text that was used, kept here so it can still be edited.

Text ready to copy once the enclosure exists. **The gaps marked with `[...]`
have to be filled in with real data from the printed model**: do not make them
up, because people print what you put there.

---

## Title

```
Monitor SEN66 | Air quality monitor for Home Assistant and HomeKit
```

A Spanish version of this title and of the description below is offered as well,
if you want to publish in that language first.

MakerWorld translates on its own, but machine translation starts from a better
place in English than in Spanish, especially towards German, which is a big part
of its audience.

---

## Description

An air quality meter to keep on your desk. It carries a **Sensirion SEN66**,
which measures nine things at once, and a round AMOLED display you can read
without getting close.

It talks to **Home Assistant** and **HomeKit**, but does not depend on either
one: if the network goes down, the display keeps measuring. It sends nothing
outside your house: no cloud, no account, no telemetry.

**What it measures**

- **CO₂** in ppm — the reading that tells you when to open the window
- **Particulates** PM1.0, PM2.5, PM4.0 and PM10 in µg/m³
- **VOC and NOx indices** — volatile compounds and nitrogen oxides
- **Temperature and humidity**

**What it does**

- Five pages you swipe through with your finger, plus an idle view with all nine
  metrics at once. When you stop touching it, it turns itself off.
- It appears **by itself** in Home Assistant: it announces itself over MQTT and
  its eleven entities show up without writing a single line of YAML.
- It works with **HomeKit** through Homebridge. There is a guide and a config
  ready to paste.
- **Sound alert** when CO₂ crosses the threshold, with hysteresis so it does not
  beep every other minute.
- It can run on **battery**: about 6 hours measured with a 1000 mAh cell, with a
  power-saving profile that turns on by itself when you unplug it.
- The display speaks **Spanish, English and German**.
- It updates **over WiFi** from its own web panel.

**What you need for the smart-home side:** the monitor **works on its own**, with
no network, no account and no cloud. To bring it into Home Assistant or HomeKit
you do need an **MQTT broker** on your network. If you already have HA, it is the *Mosquitto broker* add-on and one
click; if not, it installs in two minutes on
any Raspberry or NAS and is explained step by step:
https://github.com/socquique/Monitor-SEN66/blob/main/docs/MQTT.md

**Open source**

The whole firmware is on GitHub and installs **from the browser**: you connect
the board over USB, press a button and that is it. There is no need to install
ESP-IDF, Python or drivers. (It needs Chrome, Edge or Opera on a computer; Safari
and Firefox do not implement WebSerial.)

- Installer: https://socquique.github.io/Monitor-SEN66/flash.html
- Source and documentation: https://github.com/socquique/Monitor-SEN66

---

## Tags

In English, which is what gets the most reach: MakerWorld translates the
description, but **tags are searched exactly as written**.

**Essential** — what people actually type:

```
air quality monitor, co2 monitor, co2, sen66, sensirion, esp32, esp32-s3,
home assistant, homekit, mqtt, smart home, iot, pm2.5, particulate matter,
voc, waveshare, round display, amoled, desk gadget, sensor enclosure,
open source
```

**Why these and not others**

- `homekit` and `home assistant` together: PowerDot only has the second one, so
  there are searches there that nobody else is covering.
- `sen66` and `sensirion` on their own: whoever has already bought the sensor
  searches for that.
- `round display` and `amoled`: that is the physical difference, and whoever
  searches for it lands in the right place.
- `open source`: your firmware can be read and PowerDot's cannot.

**What you should NOT put in**

Nothing that is not true, however many visits it brings. Specifically **`esphome`**, which is the obvious tag in this
niche and one many people would
add: this firmware does not use ESPHome. Whoever arrives looking for that will
leave disappointed, and rightly so.

Nor `bambu lab`, `benchy` or similar ones: those are what people use to sneak
into other people's searches, and it shows.

**If you publish in German too**, add `luftqualitat, feinstaub, raumluft`. In
Spanish, `calidad del aire, sensor de aire, domotica`.

---

## Parts needed

| Part                                 | Notes                                        |
|--------------------------------------|----------------------------------------------|
| Waveshare ESP32-S3-Touch-AMOLED-1.75 | SKU 31261. The display comes already mounted |
| Sensirion SEN66                      | Ships with its 6-wire cable, only 4 are used |
| 4 Dupont wires, female-female        | For the expansion connector                  |
| USB-C cable, **data**                | Charge-only ones will not work               |
| `[screws]`                           | Fill in according to the enclosure           |

Optional: a 1S LiPo battery with an MX1.25 connector and a small speaker for the
sound alert.

---

## Printing

**Fill in with what you have actually tested**, not with what is usually
recommended:

- Material: `[...]`
- Layer height: `[...]`
- Infill: `[...]`
- Supports: `[...]`
- Approximate time: `[...]`

> If the enclosure is designed around the shrinkage of a specific material, say
> it very clearly: printing it in another one will mean it does not fit.

---

## Assembly

1. Print the parts.
2. **Connect the sensor to the board** through the expansion connector, going by
   the silkscreen label and not by the pin number:

   | SEN66 wire   | Goes to  |
   |--------------|----------|
   | red (VDD)    | **3V3**  |
   | black (GND)  | **GND**  |
   | green (SDA)  | **IO17** |
   | yellow (SCL) | **IO18** |

   The blue and violet wires are not connected.

3. Install the firmware from the browser (link above).
4. On start-up it opens an access point called `SEN66-XXXXXX`. Connect to it, go
   to `192.168.4.1` and enter your WiFi and your MQTT broker.

**Watch out for two things:**

- The SEN66 runs at **3.3 V** and on that same connector, two pins away, there
  is 5 V. Getting it wrong destroys the sensor.
- The sensor **shares its I2C address** with the accelerometer the board has
  soldered on. That is why it goes on pins IO17/IO18 and not on the main bus.

Full diagram with a drawing:
https://github.com/socquique/Monitor-SEN66/blob/main/docs/CABLEADO.md

---

## Suggested license for the model

**CC BY-NC-SA**: it can be used, modified and shared, not sold, and derivative
works keep the same license. It is consistent with the firmware, which is under
PolyForm Noncommercial.

Watch out for MakerWorld's exclusive license: it forbids publishing the model or
its derivatives on other platforms. If you want your enclosure to be uploadable
to Printables or Thingiverse as well, do not choose it.

---

## Credits worth including

The idea came from [PowerDot Air](https://makerworld.com/es/models/3029930-powerdot-air-home-assistant-air-sensor)
by Scoolt96, which does something similar with the 1.46" Waveshare and an LCD
screen. Its firmware is closed; this one is written from scratch for a different
display.

Saying it yourself first is the honest thing to do, and it also keeps anybody
from raising it in the comments as if you had copied it.

---

## When designing the enclosure

Three things that shape the design and are better known before you start:

1. **The SEN66 needs air coming in and going out.** It has a fan that draws air
   in on one side and pushes it out on the other. If the two openings end up
   together it will measure its own air again and the readings will be flat and
   false.
2. **Keep the sensor away from the heat of the board.** The display and the ESP32
   warm up, and that raises the measured temperature. In this build it is already **+1.2 °C** with the wires out in the
   open; shutting it all up together makes
   it worse.
3. **Leave the USB-C and the side button reachable**, and allow room for the
   battery and the speaker if you are going to fit them.

---

## Description — main listing text

An air quality meter for your desk. It uses a **Sensirion SEN66**, which
measures nine things at once, and a round AMOLED display you can read from
across the room.

It talks to **Home Assistant** and **Apple HomeKit**, but depends on neither.
If the network goes down, the display keeps measuring. Nothing leaves your
house — no cloud, no account, no telemetry.

### What it measures

|                  |                                                              |
|------------------|--------------------------------------------------------------|
| **CO₂**          | ppm — the number that tells you to open a window             |
| **Particulates** | PM1.0, PM2.5, PM4.0, PM10 in µg/m³                           |
| **VOC / NOx**    | Sensirion indices for volatile compounds and nitrogen oxides |
| **Climate**      | temperature and relative humidity                            |

### What it does

- **Five pages** you swipe through, plus an idle view showing all nine
  readings at once. The screen turns itself off when you stop touching it and
  comes back exactly where you left it.
- **Shows up by itself in Home Assistant.** MQTT auto-discovery: eleven
  entities appear as one device, no YAML. Needs an MQTT broker — see below.
- **Works with Apple HomeKit** through Homebridge — guide and ready-made
  config included.
- **Beeps** when CO₂ crosses your threshold, with hysteresis so it doesn't nag.
- **Runs on battery**: about 6 hours measured with a 1000 mAh cell, with a
  power-saving profile that kicks in the moment you unplug it.
- The display speaks **English, Spanish and German**.
- **Updates over WiFi** from its own web panel.

### Smart home: what you actually need

The monitor **works on its own**. It shows everything on its screen and keeps
its own history — no network, no account, no cloud, nothing to sign up for.

If you *do* want it in Home Assistant or HomeKit, there is one prerequisite:
an **MQTT broker** on your network. That is normal for MQTT devices, but worth
saying out loud rather than letting you find out after ordering the parts:

- **Already running Home Assistant?** Install the *Mosquitto broker* add-on,
  one click. Then the monitor appears on its own — eleven entities, no YAML.
- **No broker yet?** Mosquitto is a two-minute install on any Raspberry Pi,
  NAS or small Linux box. Step-by-step guide, including the two settings
  everyone trips over:
  https://github.com/socquique/Monitor-SEN66/blob/main/docs/MQTT.md
- **HomeKit** goes through Homebridge with `homebridge-mqttthing`. The
  accessories are written and tested, ready to paste:
  https://github.com/socquique/Monitor-SEN66/blob/main/docs/HOMEBRIDGE.md
  One honest caveat: HomeKit has no concept of a VOC or NOx *index*, so those
  two stay on the device's own screen and web panel.

### Open source, and installed from your browser

The firmware is on GitHub and installs **straight from the browser**: plug the
board in over USB-C, press one button. No ESP-IDF, no Python, no drivers.
Needs Chrome, Edge or Opera on a computer — Safari and Firefox don't implement
WebSerial.

- **Installer:** https://socquique.github.io/Monitor-SEN66/flash.html
- **Source and docs:** https://github.com/socquique/Monitor-SEN66

---

## Bill of materials

| Qty | Part                                 | Notes                                                                                         | Where                                                                                                                                                          |
|-----|--------------------------------------|-----------------------------------------------------------------------------------------------|----------------------------------------------------------------------------------------------------------------------------------------------------------------|
| 1   | Waveshare ESP32-S3-Touch-AMOLED-1.75 | SKU 31261. Round 466×466 AMOLED, touch, display included. The `-B` and `-G` variants also fit | [waveshare.com](https://www.waveshare.com/esp32-s3-touch-amoled-1.75.htm)                                                                                      |
| 1   | Sensirion SEN66                      | `SEN66-SIN-T`. Ships with its 6-wire JST GH cable; only 4 wires are used                      | [Mouser](https://www.mouser.com/ProductDetail/Sensirion/SEN66-SIN-T) · [DigiKey](https://www.digikey.com/en/products/detail/sensirion-ag/SEN66-SIN-T/25700945) |
| 4   | Dupont jumper wires, female–female   | To the board's 8-pin header                                                                   | any electronics shop                                                                                                                                           |
| 3   | **M2 × 6 mm screws**                 | Fasten the board to the bezel ring                                                            | any hardware shop                                                                                                                                              |
| 1   | USB-C cable, **data**                | Charge-only cables will not work — this is the single most common problem                     | —                                                                                                                                                              |

**Optional**

| Qty | Part                              | Notes                                                                |
|-----|-----------------------------------|----------------------------------------------------------------------|
| 1   | 1S LiPo battery, MX1.25 connector | ~1000 mAh gives about 6 hours. Fits the board's battery header       |
| 1   | Small 8 Ω speaker, MX1.25         | For the CO₂ alert. The board has the connector and amplifier already |

> Prices and stock vary by country; the distributor links are a starting
> point, not a recommendation.

---

## Assembly

Four wires, no soldering. The SEN66 ships with a 6-wire JST GH cable and only
four of them are used.

**Go by the label printed on the board, not by pin number.** The silkscreen
order is *not* the 1..8 order the official pinout document uses. Reading the
8-pin header left to right, board face down, USB-C on the right:

`IO18 · IO17 · IO16 · RXD · TXD · 3V3 · GND · VBUS`

| SEN66 wire   | Goes to  |
|--------------|----------|
| red (VDD)    | **3V3**  |
| black (GND)  | **GND**  |
| green (SDA)  | **IO17** |
| yellow (SCL) | **IO18** |

Blue and violet stay unconnected — inside the sensor they are tied to GND and
VDD and carry nothing. Holding the connector with the cable running upwards,
pin 1 is the red end.

⚠️ **3V3, never VBUS.** The SEN66 wants 3.3 V ±5 %. VBUS is the 5 V rail from
USB and it sits two positions from 3V3, at the right-hand end of the header.
Getting those two wrong destroys the sensor, and the board's GPIOs are not
5 V tolerant either. Check that one wire twice before powering up.

⚠️ **Feed it from a real charger.** Sensirion warns of peaks up to 350 mA when
the fan spins. A 1 A USB-C supply is fine; a hub port may brown out — the
symptoms are random reboots, I2C CRC errors, or `fan_error` in the status.

The sensor uses IO17/IO18 rather than the board's main I2C bus for a reason:
the SEN66 answers at address 0x6B, the same address as the IMU soldered on the
board. On one bus they collide, so the sensor gets a bus of its own.

Full diagram, the pins that look free but are not, and the start-up checks:
https://github.com/socquique/Monitor-SEN66/blob/main/docs/CABLEADO.md

Then screw the board to the bezel ring with the three M2 x 6 mm screws.

## First run

1. Install the firmware from your browser (link above).
2. With no network configured the device opens an open access point named **`SEN66-XXXXXX`**. Connect to it and open
   **http://192.168.4.1**.
3. Enter your WiFi and — only if you want the smart-home part — your MQTT
   broker. It reboots and connects. From then on its web panel lives at
   whatever IP the screen shows, and it updates itself over WiFi from there.
4. Give it a few days before judging the VOC and NOx numbers. They are not
   absolute measurements: the sensor learns what your room normally smells
   like and then tells you whether things are better or worse than usual.

## More gadgets on the same board

All of these run on the **same Waveshare ESP32-S3-Touch-AMOLED-1.75**, so if
you already have one you can just reflash it and print a different case.

| Model                                                                                                           | What it does                               |
|-----------------------------------------------------------------------------------------------------------------|--------------------------------------------|
| [**Capsule Radar**](https://makerworld.com/en/models/2907695-capsule-radar-live-flight-radar-desk-gadget)       | Live ADS-B **aircraft** radar on your desk |
| [**Capsule Radar — Marine**](https://makerworld.com/en/models/2972002-capsule-radar-marine-live-ais-ship-radar) | Live AIS **ship** radar                    |
| [**TamaPoke**](https://makerworld.com/en/models/2937822-tamapoke-a-pokemon-pokeball-tamagotchi)                 | A Poké Ball **Tamagotchi** virtual pet     |

---

