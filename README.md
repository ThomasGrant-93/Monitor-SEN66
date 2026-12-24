# AirRing — Monitor SEN66

**Printable case on
MakerWorld: [AirRing](https://makerworld.com/en/models/3199590-airring-air-quality-monitor-mqtt)**

Air-quality monitor for the **Waveshare ESP32-S3-Touch-AMOLED-1.75**
(466×466 round) with a **Sensirion SEN66**, a standalone screen and
auto-discovery in **Home Assistant** over MQTT.

Inspired by Scoolt96's [PowerDot Air](https://makerworld.com/es/models/3029930-powerdot-air-home-assistant-air-sensor),
which does the same on the Waveshare 1.46" LCD. Its
[firmware is closed-source](https://github.com/Scoolt96/PowerDot-fw) (the repo
only publishes the `.bin` files), so this is a new implementation from
scratch, adapted to the round AMOLED: CO5300 driver over QSPI, CST9217 touch,
an RTC for the history and a desktop simulator to iterate on the screen.

<p align="center">
  <img src="docs/img/pagina_0.png" width="300" alt="Overview screen">
</p>

## What it does

- Measures **nine metrics** with a single sensor: CO₂, PM1.0 / PM2.5 / PM4.0 /
  PM10, VOC index, NOx index, temperature and humidity.
- **Six pages** on a round AMOLED screen, plus an idle view that shows them
  all at a glance.
- **Shows up on its own in Home Assistant** via MQTT auto-discovery, and also
  works with **HomeKit** through Homebridge ([guide](docs/HOMEBRIDGE.md)).
- **All local**: no cloud, no account, no telemetry. It keeps working with the
  network down — the screen is standalone.
- **Web panel** to configure it and **over-the-air updates** (OTA) over WiFi.
- **Audible alert** when the CO₂ threshold is crossed, with hysteresis.
- Runs **on battery**, with a power-saving profile that kicks in on its own
  when unplugged (~6 h measured with a 1000 mAh cell).
- The screen speaks **Spanish, English and German**.

| Overview                   | Particles                  | Gases                      |
|----------------------------|----------------------------|----------------------------|
| ![](docs/img/pagina_0.png) | ![](docs/img/pagina_1.png) | ![](docs/img/pagina_2.png) |
| **Environment**            | **History**                | **System**                 |
| ![](docs/img/pagina_3.png) | ![](docs/img/pagina_4.png) | ![](docs/img/pagina_5.png) |
| **Idle view**              |                            |                            |
| ![](docs/img/reposo.png)   |                            |                            |

*(screenshots from the included simulator, which runs the same UI as the firmware)*

## Parts

| Part                                                                                      | Notes                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
|-------------------------------------------------------------------------------------------|--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| Waveshare ESP32-S3-Touch-AMOLED-1.75                                                      | SKU 31261 (the -B and -G variants also work) — [Waveshare store](https://www.waveshare.com/esp32-s3-touch-amoled-1.75.htm) or the **-G** on Amazon: 🇪🇸 [.es](https://www.amazon.es/dp/B0F7XWWMJW?tag=capsuleradar-21) · 🇺🇸 [.com](https://www.amazon.com/dp/B0F7XWWMJW?tag=capsuleradar-20) · 🇩🇪 [.de](https://www.amazon.de/dp/B0F7XWWMJW?tag=capsulerada03-21) · 🇬🇧 [.co.uk](https://www.amazon.co.uk/dp/B0F7XWWMJW?tag=capsulerada0d-21) · 🇮🇹 [.it](https://www.amazon.it/dp/B0F7XWWMJW?tag=capsulerada08-21) · 🇫🇷 [.fr](https://www.amazon.fr/dp/B0F7XWWMJW?tag=capsulerada0e-21) · 🇯🇵 [.co.jp](https://www.amazon.co.jp/dp/B0F7XWWMJW?tag=capsuleradar-22) · 🇨🇦 [.ca](https://www.amazon.ca/dp/B0F7XWWMJW?tag=capsulerada09-20) |
| Sensirion SEN66                                                                           | 3.3 V ±5 %, I2C, comes with a 6-wire JST GH cable — from distributors ([Mouser](https://www.mouser.es/c/?q=SEN66), [DigiKey](https://www.digikey.es/en/products/result?keywords=SEN66)); it is not on Amazon                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         |
| 4 wires to the 8-pin header                                                               | 3V3, GND, SDA, SCL                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| 3 M2×6 screws                                                                             | They hold the board to the bezel ring — 🇪🇸 [search on Amazon](https://www.amazon.es/s?k=tornillos+M2x6&tag=capsuleradar-21) · 🇺🇸 [.com](https://www.amazon.com/s?k=M2x6+machine+screws&tag=capsuleradar-20)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| [AirRing case](https://makerworld.com/en/models/3199590-airring-air-quality-monitor-mqtt) | Printable, 0.24 mm layer, 2 walls, 15% infill                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        |
| USB-C cable                                                                               | power and flashing                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |

<sub>The Amazon links are affiliate links; as an Amazon Associate, I earn from qualifying purchases.</sub>

## Wiring — read before connecting

**The SEN66 answers at I2C address `0x6B`, which is exactly the same one as
the QMI8658 IMU the board carries soldered on.** They cannot share a bus. That
is why the sensor goes on a **second I2C bus** (port 1) using GPIOs from the
expansion header, at 100 kHz (the maximum the SEN66 allows), while the on-board
bus (touch, PMU, RTC, IMU, audio) stays at 400 kHz. A bonus advantage: the
sensor does not compete with the touch controller.

**The full diagram is in [docs/CABLEADO.md](docs/CABLEADO.md).** Summary:

You wire by the header's **silkscreen label**, not by pin number:

| SEN66 | Cable  | → | Board label                       |
|-------|--------|---|-----------------------------------|
| 1 VDD | red    | → | **3V3** (not VBUS, which is 5 V!) |
| 2 GND | black  | → | **GND**                           |
| 3 SDA | green  | → | **IO17**                          |
| 4 SCL | yellow | → | **IO18**                          |

The blue and purple wires (sensor pins 5 and 6) are not connected. Note: the
real header order is `IO18 IO17 IO16 RXD TXD 3V3 GND VBUS` and it does **not**
match the 1..8 numbering in
the [official hardware reference](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.75/blob/main/HARDWARE_REFERENCE.md).

If you wire it some other way, you do not have to poke around blindly: on
boot, if the sensor does not answer on those pins, the firmware **scans the
candidate pairs** of the header and reports on the console which one works:

```
W (1234) sen66: no answer on SDA=17 SCL=18, scanning the header
I (1500) sen66: product: 'SEN66'
W (1500) sen66: found on SDA=16 SCL=17 (not the ones in board.h); set those values in BOARD_SEN66_PIN_*
```

You write the good pair into `board.h`, rebuild and that's it. The check does
not stop at the address ACK: it reads the product name and demands that it
start with `SEN6`, so as not to mistake it for another chip.

The SEN66 has a fan and **Sensirion warns of peaks of up to 350 mA**.
Waveshare does not specify how much current the header's 3V3 can deliver; in
practice the AXP2101 buck has plenty of headroom, but it is best to power the
board from a 1 A or higher USB-C charger and not from a hub port. If brownout
resets, CRC errors or `fan_error` show up, that is the cause and the fix is a
separate 3.3 V supply for the sensor with a common GND. On battery the runtime
will be hours, not days.

## Build and flash

Requires **ESP-IDF 5.3 or higher** (tested with 5.5.2).

```bash
source ~/esp/esp-idf/export.sh
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/cu.usbmodem1101 flash monitor
```

The component manager only downloads LVGL 9, `esp_lvgl_port`,
`esp_lcd_co5300` and `esp_lcd_touch_cst9217`.

The partition table has **two 4 MB app slots** plus the `otadata` partition, so
OTA updates from the browser and the automatic rollback described in [Updating
the firmware](#updating-the-firmware) work from the first flash. Both live in
the bootloader, so a device that was flashed with an older build needs one
`idf.py flash` for them to take effect; after that, updates are OTA.

## First boot

1. With no network configured, the device opens an open access point called **`SEN66-XXXXXX`** (the screen shows it).
2. Connect to it and open **http://192.168.4.1**.
3. Fill in WiFi and the MQTT broker (`mqtt://192.168.1.10:1883`) and save. The
   device reboots and connects.
4. From then on the web panel is at the IP the screen shows.

If the WiFi password changes and it fails 8 times in a row, the portal opens
again on its own without losing the configuration: there is no need to
reflash.

## Home Assistant

You need an MQTT broker: how to set one up and how to check that the device is
publishing is in **[docs/MQTT.md](docs/MQTT.md)**. With that done:

1. In HA, Settings > Devices & services > **Add integration > MQTT**,
   pointing at the broker with its username and password.
2. That's all. **You do not have to touch YAML.**

On connecting, the firmware publishes retained discovery messages at
`homeassistant/sensor/sen66-xxxxxx/<clave>/config` and HA creates **a device
with 11 entities**: the nine from the sensor, the overall air-quality level
and the WiFi signal as a diagnostic.

**Noise** shows up as one more entity, with class `sound_pressure` and in dB.
Not in HomeKit: there is no such thing as a sound level there, so it goes as a
threshold binary (see [docs/HOMEBRIDGE.md](docs/HOMEBRIDGE.md)).

**With a battery connected, 4 more appear**, also as diagnostics: charge in %,
cell voltage in mV, and two binaries for *charging* and *USB power*. If there
is no cell **they are not published**, so as not to leave four entities in
Home Assistant that will never say anything. It is detected when connecting to
the broker, so if you add the battery later you have to restart the device.

- State: `sen66-xxxxxx/state`, a JSON every 10 s.
- Availability: `sen66-xxxxxx/status` with a *last will*, so if the device
  falls over HA marks it as unavailable instead of leaving frozen values.

The device classes are set (`carbon_dioxide`, `pm25`, `pm10`,
`temperature`, `humidity`…) so that the charts and the units come out right.
The VOC and NOx indices have no class because there is none in HA: they go
with an icon.

The level entity shows the identifier as it is —`good`, `fair`, `moderate`,
`poor`, `bad`— because that is what travels over MQTT, untranslated, so that
automations do not break when you change the screen language. If you want it
in Spanish **on the panel, without losing that**, with a template in
`configuration.yaml`:

```yaml
template:
  - sensor:
      - name: "Calidad del aire (texto)"
        state: >
          {{ {'good':'Bueno','fair':'Aceptable','moderate':'Regular',
              'poor':'Malo','bad':'Muy malo'}.get(
              states('sensor.monitor_sen66_air_quality'), 'Desconocido') }}
```

To automate, use the identifier and not the text:

```yaml
trigger:
  - platform: numeric_state
    entity_id: sensor.monitor_sen66_co2
    above: 1200
```

### History

There is an easy misunderstanding here. HA stores **two different things**:

- **Long-term statistics**: one row per hour with minimum, maximum and mean. **They are never purged.** They show up on
  their own in all metrics because
  the firmware publishes `state_class: measurement`. You already have
  month-long trends without touching anything.
- The **detail**, every sample just as it arrived. That does expire, after **10 days** by default.

So raising retention only helps you zoom in on a particular day from a while
back, not see the long-term trend.

If you still want it longer, in `configuration.yaml`:

```yaml
recorder:
  purge_keep_days: 30
  commit_interval: 30
  exclude:
    entities:
      - sensor.monitor_sen66_wifi
```

The device publishes every 10 s and its metrics almost always change, so on
its own that is about **15,000 rows a day** (measured). With 30 days the
database stays around 80 MB. The WiFi signal is excluded because it is ~1,700
daily rows of a diagnostic that nobody looks at in history; it is still
visible live, it is simply not stored.

## HomeKit (without Home Assistant)

If instead of HA you want Apple's **Home** app and Siri, that is done with
Homebridge and `homebridge-mqttthing`: same broker ([docs/MQTT.md](docs/MQTT.md)), a different listener. The accessories
ready
to paste and the gotchas of the setup are in **[docs/HOMEBRIDGE.md](docs/HOMEBRIDGE.md)**.

In that case leave the **discovery prefix empty** on the device's panel: only
HA understands the auto-discovery.

## Languages

The screen speaks **Spanish, English and German**, and you choose it in the
web panel.

LVGL's Montserrat fonts only carry ASCII, so German needs `ÄÖÜäöüß`. Instead
of regenerating all five fonts, there is a **fallback font** with only those
seven glyphs (`main/fonts/`, ~37 KB in total) that is chained in with
`lv_font_t.fallback`. LVGL's Montserrat fonts are `const` and live in flash,
so the UI uses **copies in RAM** of ~30 bytes with the `fallback` field filled
in (`main/fonts/fonts.c`).

Spanish is written **without accents** on purpose: "Particulas", "ug/m3".

The value that goes over MQTT **is not translated**: it is a stable identifier
in English (`good`, `fair`, `moderate`, `poor`, `bad`). If it changed with the
screen language, it would break Home Assistant automations.

## The screen

Six pages, **you swipe through them and they do not rotate on their own**.
Without touching anything the screen goes through three states, governed by
`screen_timeout_s`:

| State      | When                                                   | What happens                                                                   |
|------------|--------------------------------------------------------|--------------------------------------------------------------------------------|
| **Active** | —                                                      | Configured brightness                                                          |
| **Dimmed** | On reaching `screen_timeout_s` (fixed 30 s on battery) | `dim_brightness_percent` % of it, and **idle view with the nine metrics**      |
| **Asleep** | 30 s after dimming                                     | The CO5300 receives Display OFF + Sleep IN and LVGL stops redrawing            |

Touching it goes back to exactly the page you were on. On battery it does not
go through dimming: it goes straight to asleep. With `screen_timeout_s = 0`
and external power the panel is left alone.

### AMOLED care

Because the panel is AMOLED, the pixels that are always lit age faster than the
ones that are not: leave a static UI on it for months and you get faint ghosts
of the ring and the big number. The "Balanced" profile does two cheap things
about it, and **neither of them is a guarantee against burn-in**:

- **Pixel shifting.** Every 5 minutes (configurable from the web panel) the
  whole interface moves by 2 px, cycling through eight positions around the
  origin: (0,0), (+2,0), (+2,+2), (0,+2), (−2,+2), (−2,0), (−2,−2), (0,−2) and
  back. It is a single translation of the whole UI, so touch follows it. When
  the panel goes to sleep the UI returns to (0,0) and the timer restarts on
  wake, so a night asleep does not queue up a burst of shifts. Shifting is not
  "activity": it does not keep the screen awake.
- **Dimming on idle** is part of the same switch, and the dimmed level is a
  **percentage** of your brightness (25 % by default), so it follows whatever
  brightness you pick.

The numbers in `/api/state` under `care` (time in each state, shifts, sleeps,
wakes) are **exposure estimates** worked out from the clock, not measurements of
the panel. The device does not measure luminance, current or pixel wear, and no
power saving from this has been measured on hardware.

On AMOLED black is a pixel turned off, so a black background draws nothing and
dimming on inactivity really does save power. Putting the panel to sleep is one
step further (Display OFF cuts emission; Sleep IN stops the controller), but **the saving from those two commands is not
measured**: what is measured is
the dimming.

| Page          | Contents                                                                                                                 |
|---------------|--------------------------------------------------------------------------------------------------------------------------|
| Overview      | CO₂ as the headline, the air-quality word that goes with it, and PM2.5 / temperature / humidity below                     |
| Particles     | PM2.5 large, with PM1.0 / PM4.0 / PM10 underneath                                                                         |
| Gases         | CO₂ large, with the **VOC and NOx indices** — an index, not a concentration, and the screen says `idx` rather than ppm    |
| Environment   | Temperature, humidity and the sound level, with the note that the microphone is not a calibrated meter                    |
| History       | CO₂ and PM2.5 over the configured window, with current, minimum and maximum; intervals with no measurement stay as gaps    |
| System        | Subsystem states (SEN66, microphone, audio, Wi-Fi, MQTT, RTC), heap, PSRAM, firmware version and update state             |

Every page carries the same frame: the page name, the clock, the network state
and the page indicator. Where a page has a headline measurement, the ring is
its scale and a short radial pointer reads against it — its **angle** carries
the value, so a reading at the bottom of its band is still a legible mark
instead of a two-degree speck. Colour is never the only channel: each state
also carries a word, and the System page carries a shape (filled, hollow,
dash). A reading that is not current keeps its last number, dimmed, says
`stale`, and loses its pointer; a reading that is missing says `--`.

### Thresholds

Five levels: **GOOD / FAIR / MODERATE / POOR / VERY BAD**.

| Metric                  | Boundaries               |
|-------------------------|--------------------------|
| CO₂ (ppm)               | 800 · 1000 · 1400 · 2000 |
| PM1.0 and PM2.5 (µg/m³) | 10 · 20 · 25 · 50        |
| PM4.0 and PM10 (µg/m³)  | 20 · 40 · 50 · 100       |
| VOC index               | 150 · 250 · 400 · 450    |
| NOx index               | 20 · 150 · 300 · 400     |

Temperature and humidity are not pollution: they are classified by distance
from the comfort range (19–25 °C, 40–60 %RH) and **they do not enter the
global traffic light**.

The thresholds live in a single place, the `k_bands` table in
[`main/air.c`](main/air.c).

## Desktop simulator

It compiles **the same UI and the same logic** as the firmware against SDL2,
with synthetic data (CO₂ rises, someone airs the place out every 15 min, once
in a while someone cooks). Iterating on the screen here is much faster than
flashing.

```bash
brew install sdl2                      # once
idf.py build                           # once, so it downloads LVGL
cd sim && cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
./build/sen66_sim
```

Useful options:

```bash
./build/sen66_sim --lang de            # in German
./build/sen66_sim --page 2             # opens on a specific page
./build/sen66_sim --scenario bad       # bad air
./build/sen66_sim --warp 60             # time runs 60x
./build/sen66_sim --offset 2400         # advances the cycle phase
./build/sen66_sim --shots /tmp/caps 5   # 5 BMP screenshots and exit
./build/sen66_sim --idle-log           # traces the screen states and the refreshes
./build/sen66_sim --idle-log --wake-at 55   # ...and wakes at 55 s, to see the whole cycle
```

The last two are for reviewing the shutdown without looking at the screen:
with a high `--warp` you reach asleep in a few seconds and the `flushes`
column stays fixed while the panel sleeps, which is the proof that it is not
redrawing blindly.

## Settings (web panel)

Network and MQTT, name in HA, language, time zone and NTP, normal brightness
and the dimmed level as a percentage of it, time until dimming, the AMOLED
pixel shift (on/off and the interval),
seconds per page, visible pages (bitmask), chart window, temperature
correction,
altitude, CO₂ self-calibration and the **audible alert**: turning it on, the
threshold at which it goes off, the threshold at which it shuts up and the
volume.

The two alert thresholds are deliberately not the same number. It goes off
when rising above `alarm_co2_ppm` and does not shut up until it drops below
`alarm_clear_ppm`, and that gap is what keeps it from beeping non-stop when
CO₂ hovers around the limit. If you save the clear one above the alert one,
the panel lowers it on its own and says so in the log.

On saving, **the device reboots**: it is the clean way to apply the network,
the MQTT, the pages and the sensor's own settings all at once, without leaving
anything half-done. Brightness, the dim percentage and the AMOLED care profile
are live: the web server runs on its own task and LVGL is not thread-safe, so
it *requests* them and the UI task applies them on its next tick, within a
second.

There are also buttons to **clean the sensor's fan**, to **test the speaker**
and to **upload a `.bin`** and update over OTA. The cleaning also fires **on
its own once a week**, which is what Sensirion recommends; the date of the
last one is stored in NVS so that a reboot does not restart the count.

### Recalibrating the CO₂

Under Maintenance there is a button to force CO₂ calibration against a known
reference. **It only makes sense with a real reference**: outdoor air is about
420 ppm, so you take the device outside, away from people, let it measure for
five minutes and recalibrate to 420. With a made-up number you spoil the
measurement instead of fixing it, **and it is stored in the sensor's EEPROM**.

It is usually not needed: automatic self-calibration is enabled and it adjusts
itself if the device sees fresh air now and then.

Internally, the panel only *requests* the recalibration; the one that runs it
is the sensor task, because the command requires the measurement to be stopped
and doing the stop/start from the server thread would clash with the
every-second reading. The VOC learning is saved before stopping and returned
afterwards, so as not to throw away days of learning over one recalibration.
The result (the correction applied, in ppm) shows up in the panel itself.

### About the panel's security

**The web panel has no password by default, and that is on purpose.** Anyone on
your local network can change the settings, reboot it and **upload firmware**.
For a home device on a trusted network it is a reasonable trade-off —and it
makes updating it trivial—, but it is worth knowing: if your WiFi has guests or
unreliable gadgets, this is an open door.

If you want to close it, the Firmware card has an optional **panel password**.
While it is unset nothing changes. When it is set, every change (settings,
reboot, fan cleaning, recalibration, firmware upload) has to send it, and so
does the settings backup when it is asked to include the passwords; the
readings stay public. It is a door, not a signature: it does not stop somebody
who has the device in their hands, and there is no recovery from forgetting
it — the token is in the device's flash and has to be erased from there.

## Updating the firmware

Open the web panel, scroll to **Firmware**, pick a `.bin` and click **Upload and
install**. The panel shows the running version, the slot it is in, the spare
slot, the size the spare slot accepts and, while an update runs, its progress.

**The file to upload is the application image** (`dist/airring-<version>.bin`,
or `build/monitor_sen66.bin` from your own build), and **not** the `-full` one.
The `-full` image is for the web installer and for `esptool`: it carries the
whole flash layout (bootloader, partition table, `otadata` and the application),
so it does not start with an application descriptor. The panel looks for that
descriptor before it touches anything, so a `-full` file is **rejected** — and
the rejection happens before the spare slot is erased or a single byte of it is
written.

What happens, in order:

1. **Nothing is written until the file is checked.** The upload is refused if
   the length is missing, if it does not fit in the spare slot, or if the image
   is not an ESP32-S3 application image from this project with a usable version
   and its appended SHA-256. A file that fails any of those never erases
   anything.
2. **The spare slot is written, never the running one.** The image is streamed
   directly to flash in 4 KB chunks: it is never held in RAM in one piece.
3. **The written image is verified** and the device is told to boot from it.
4. **It restarts into the new image, which is not trusted yet.** The bootloader
   will only keep it if the firmware confirms itself first.

That last step is what makes a bad update survivable:

- **A newly installed image confirms itself** once the essentials have started:
  storage, settings, the display, the UI and its first tick, and the local
  services. That is the whole list, and it has about 20 seconds to happen.
- **If any of those fails, or if they do not finish in time**, the device goes
  back to the previous firmware on the next reset. The panel says so: after the
  reboot it reports whether the new version came up and passed its checks, or
  whether the previous one is back in charge.
- **Things that do NOT send a good update back**: a SEN66 that is unplugged or
  broken, a Home Assistant broker that is down, Wi-Fi that is temporarily
  unavailable, the speaker or the microphone failing. Those are real problems
  but they are not reasons to throw away a working firmware.
- **An upload that is cut off** (browser closed, Wi-Fi drop, laptop sleeps)
  leaves the device running exactly what it was running. There is a **Cancel
  update** button for that, and a second upload while one is in progress is
  refused instead of racing for the same slot.
- **While a newly installed image is still completing its startup checks, a
  further upload is refused.** ESP-IDF's rollback mechanism does not allow a
  second unverified image to be written while the running one has not confirmed
  itself, and that is deliberate: an image still on probation is not a sound
  base for another update. Let it finish first — it either confirms itself, or
  it goes back to the previous firmware (immediately if a check fails, on the
  next reset if its checks never complete). Only then does a new upload go
  through. Note that this refusal is reported as `flash_write_failed`, even
  though no flash write took place.

**Your settings survive an update**, including a rollback. They are stored by
field with a version, the firmware only ever adds fields to the end, and a
firmware that cannot read what it finds leaves it alone and runs with its
defaults in RAM rather than erasing it.

### On integrity, and on what is not verified

The image is checked for **integrity**: that it is a well-formed image for this
chip and this project, and that the bytes arrived uncorrupted (the build
appends a SHA-256 to the image and the device recomputes it over what it wrote).

It is **not** checked for **authenticity**. There is no signature and no
publisher identity anywhere in this: **Secure Boot and flash encryption are
disabled** in this project, on purpose, because enabling them is a one-way eFuse
decision. What that means in practice: anyone who can reach the web panel can
put their own firmware on the device, and the metadata in the image (product,
version, schema) is what stops an accidental wrong file — not a hostile one.

### Preparing a release

```bash
make release          # builds, then writes everything to dist/
```

It produces the application image, the merged installer image, a manifest with
the identity, sizes and SHA-256 of both, and `SHA256SUMS`. Version, revision and
build type come from `main/version.h`, git and the build configuration, so the
manifest and what the device reports cannot disagree. The SHA-256 in the
manifest is a checksum, not a signature.

## Diagnostics

The web panel ends in a **Diagnostics** card with the whole-device status, a
row per subsystem and a **Download support bundle** button. Everything it shows
is read-only: opening the panel, refreshing it or downloading a bundle changes
nothing on the device — no settings are written, no counters are cleared, no
subsystem is restarted.

Underneath, the state is exposed over seven endpoints, so a script or a support
request does not depend on the page:

| Route | What it returns |
| --- | --- |
| `GET /api/diagnostics` | One-line summary: status, identity, uptime, memory, boot/OTA state, care state |
| `GET /api/diagnostics/system` | `device` and `system` objects: identity and the runtime/memory/boot view |
| `GET /api/diagnostics/subsystems` | The array of per-subsystem health objects |
| `GET /api/diagnostics/firmware` | Firmware lifecycle: slot, image size, boot check, rollback, last update |
| `GET /api/diagnostics/display` | Display/touch state and the AMOLED care counters |
| `GET /api/diagnostics/events` | The recent significant events, oldest first |
| `GET /api/diagnostics/support` | The downloadable support bundle (see below) |

**Every endpoint is public**, like `/api/state`: a diagnostic snapshot is no
more sensitive than the readings. The optional panel password still guards
every state-changing request and is never touched by these routes.

### What a subsystem's state means

Each subsystem reports its own health, and they are computed independently: the
SEN66 being absent says nothing about Wi-Fi, a dead speaker amplifier says
nothing about the microphone, and an update says nothing about the sensor.

- `ok` — initialized and working.
- `degraded` — partly working, or stale (Wi-Fi connecting, a PMU that does not
  answer).
- `unavailable` — part of the design, not working here (sensor not connected,
  panel missing).
- `disabled` — deliberately off (no broker configured).
- `unknown` — the firmware does not report this.

The overall status is `ok`, `degraded` or `error`. Only the display is
mandatory: if it is missing, or the device booted from a panic or a failed boot
validation, the status is `error`. Anything else — the sensor, Wi-Fi, MQTT, the
RTC, the PMU, the codec, the microphone — being down makes it `degraded`, not
`error`, because the device still works as a monitor without it. A rollback is
reported as `degraded`, not `error`: it recovered the device rather than left it
broken.

A value the device cannot report is `null`, never a zero dressed up as a
reading: a clock that was never set, a PSRAM size on a board without PSRAM, a
failure counter a subsystem does not keep.

### The support bundle

`GET /api/diagnostics/support` returns a **plain-text file**,
`airring-support-<version>-<timestamp>.txt`, sent with
`Content-Disposition: attachment`. It is versioned (`bundle_version`, currently
1) and its sections are marked with `=== name ===`:

```
=== manifest ===
=== device ===
=== system ===
=== subsystems ===
=== firmware ===
=== display ===
=== events ===
```

Each section holds one bounded JSON object. The `manifest` says what produced
the bundle, when, and — inside its own `excluded` list — what was deliberately
left out.

**Why plain text and not a ZIP**: a ZIP needs a CRC-32 and a central directory,
which means either holding the whole archive in RAM or writing data descriptors
plus a deflate implementation. For a file of a few kilobytes on a device with
about 40 KB of free internal RAM, that is a new compression dependency and a
whole-file buffer in exchange for nothing. A single text file is human-readable,
greppable and diff-able, and it can be streamed one section at a time with no
buffer larger than a single section — which is what the handler does: the
response is chunked and the whole bundle is never held in memory at once.

**What it never contains**: Wi-Fi passwords, MQTT credentials, the panel
password or its token, private keys, certificates, full NVS dumps, arbitrary
config secrets or personal data. There is no field for any of them anywhere in
the diagnostics model, so a credential cannot arrive by accident; the manifest
states the exclusions so a reader knows they were a decision. Whether a panel
password *is set* is reported as a boolean (`update_auth`) — the password
itself is never read or stored.

Downloading a bundle while an update is in progress is safe and does not
interfere with it: collection only reads state other modules publish, and the
upload runs on its own task.

### The event log

A small fixed ring of 16 significant events, **in RAM only** (losing it on a
reset is the point: it describes the run, not the device's life). Each event is
a monotonic uptime, a stable code, a category, a severity and an optional
numeric error. What goes in: subsystem initialization failures, sensor
communication losses and recoveries, Wi-Fi and MQTT transitions, OTA
start/success/failure/cancel, and boot validation outcomes (confirmed, failed,
expired, rollback). What does not: every sample, every successful periodic
operation, and never a secret — there is no free-text field, so an event can
only carry tokens this project defines.

### Known limitations

- The task watchdog is reported from the build configuration
  (`CONFIG_ESP_TASK_WDT_*`); IDF exposes no runtime getter, so the line says
  which firmware was built, not what the watchdog is doing right now.
- The AMOLED care numbers are **exposure estimates** from the time spent in
  each power state; nothing here measures luminance or panel current.
- The event log is not persisted and each fallback timestamp is uptime, not
  wall-clock, because the clock may not be set yet.
- On hardware, the whole path is still unmeasured: see the pending list in
  `CLAUDE.md`.

## Sensor tuning

- **The VOC and NOx indices need time.** They are adaptive indices: the sensor
  learns the usual environment and places it at 100 (VOC) and 1 (NOx). For the
  first few hours the values do not mean much.
- **Temperature will read high**, because the sensor sits inside a case next
  to electronics that heat up. It is compared with a reference thermometer and
  the difference goes into "Temperature correction": the offset is programmed **inside the SEN66**, so it also corrects
  relative humidity.

  But before applying anything, read [On measuring the
  offset](#on-measuring-the-offset): it is easy to over-correct.
- **Altitude**: it affects the CO₂ measurement. Enter the site's meters.
- **CO₂ self-calibration (ASC)**: enabled by default. It assumes the device
  sees fresh air (~400 ppm) regularly. In a room that never gets aired out it
  is better to disable it and do a forced recalibration in the open air.

### The sound level meter

The board carries **two microphones**, which do not hang off the ES8311 (that
one is output only) but off a separate **ES7210**, at `0x40`. Noise comes in
as one more metric, so it inherits history, charts, web panel and Home
Assistant discovery with nothing specific; the only bespoke parts are the
driver and the conversion to decibels. **It does not count towards the global
traffic light**: it is not air quality.

**The level is calibrated** (09-09-2026). The microphone outputs a full-scale
level (dBFS, always negative); turning it into dB SPL requires the mic's
sensitivity and the codec gain, and that is measured, not deduced. The default
offset is **112 dB**, and it comes from two anchor points with a phone
sound-meter app held against the device, averaging one window of each in
energy:

|          | reference | monitor    | offset |
|----------|-----------|------------|--------|
| ambience | 54.6 dB   | −57.8 dBFS | 112.4  |
| music    | 64.2 dB   | −48.1 dBFS | 112.2  |

Two tenths of a difference over a 10 dB range: **it is a constant shift, not a
slope**, which is exactly what a single number can correct. Checking that was
the point of using two levels instead of one — with CO2 the deviation turned
out to be a slope and no offset helps there.

Two honest caveats. The reference is a phone, not a class-2 sound level meter:
its zero may be off by a couple of dB, the same for everything. And you have
to average windows of tens of seconds on both sides at the same time; with
music, two instantaneous readings a few seconds apart gave offsets of 95 and

111. The panel's "Noise calibration" field lets you readjust it against a
     better standard.

**What does NOT work for calibrating this is another household meter.** It was
tried against a Qingping and there is no way: across 1,983 paired samples the
correlation is 0.583, and in the final test the monitor reached −41.6 dBFS (26 dB above its floor) while the Qingping
stayed stuck at its 36 dB despite
being alive. CO2 and temperature equalize in a room; **noise does not**, it
depends on where each device is. On top of that useless comparison an offset
of 102 was estimated earlier, which was false.

**The number is instantaneous, not an average.** What is published is the raw
RMS of the last 125 ms, the "fast" weighting of a sound level meter. It jumps
a lot: within the same window of a quiet room it goes from −69 to −55 dBFS. It
is not comparable with what a household meter that averages over minutes
gives — hence this one can read 53 dB while another on the same table reads 37
with neither of them being wrong. A short peak lifts one and not the other.

**The device's floor is around 43 dB** (−69.2 dBFS measured with the fan
stopped). Below that it cannot tell: it is giving its own noise.

**And it has no A-weighting.** The calculation is the raw RMS of the signal; a
sound level meter, a phone app or the Qingping apply the A curve, which
discards the lows because the ear does not hear them either. With broadband
music the difference is small — hence at 75 dB it matched the Qingping within
2 dB. In a quiet room what is left is exactly the lows (fridge, distant
traffic, the power supply) and there the A curve easily subtracts 10-15 dB.

So the excess in silence has **two candidate causes**, the mic's floor and the
lack of weighting, and with this data they cannot be told apart: a phone app
read a minimum of 28 dB where the monitor does not go below 43. Whichever one
dominates, the practical conclusion is the same: **below ~50 dB the number is
no good**, and from 55 upwards it is. Adding A-weighting to the `mic.c` filter
is the next step if the low range ever matters.

**About the SEN66's fan**, which is inside the same case: the reasonable
suspicion was that it set the noise floor. It was measured by stopping the
measurement (`/api/fan`) and comparing. **First attempt (Aug 2026), failed**:
with short windows it came out that with it spinning LESS was measured than
with it stopped, which is impossible; the room's variation was what dominated.

**Second attempt (09-09-2026), with a number**: eight 45 s windows alternating
ON and OFF, looking at the **minimum**, which is the statistic that works for a
floor (the energy mean is dictated by the room's peaks, not the device).

|         | minimums, dBFS                | mean      | range   |
|---------|-------------------------------|-----------|---------|
| fan ON  | −68.0 −68.0 −68.4 −69.1 −69.3 | −68.6     | 1.3     |
| fan OFF | −69.2 −69.6 −69.6             | **−69.5** | **0.4** |

**All three OFF fall below the five ON**, and on top of that they are much
more repeatable among themselves — exactly what you expect if stopping the fan
leaves only the mic's own noise. Working it out, the fan alone is about **36 dB
SPL**: fifteen below what a normal room reads.

**Conclusion: it is real but irrelevant**, not "inaudible for lack of method"
as it was closed out the first time. Honestly: the difference is 0.9 dB and
the ON runs themselves vary 1.3 dB between windows, so it is still brushing the
limit of what the method can resolve. What no longer fails is the sign.

### The case and the air

The SEN66 has **two inlets and one outlet**, all three on the same face: the
square opening and the round membrane are the inlets, and the fan is the
outlet. Sensirion asks for two things that are not met just by "not covering
them"
([mechanical guide](https://sensirion.com/media/documents/EA641247/6977159F/PS_AN_SEN6x_Mechanical_Design_and_Assembly_Guidelines_D1.pdf)):

- **Keep the outlet away from the inlets**, or the sensor ends up measuring
  the air it has just expelled itself.
- **Isolate all three from the inside of the case**, or the fan sucks in air
  from inside the device, warmed by the ESP32 and the screen, instead of air
  from the room.

If you add ducts, the minimum areas are **56 mm² per inlet and 148 mm² at the
outlet**. And the only discouraged orientation is with the holes **facing up**:
dust falls inside and the sensor ages sooner.

**The AirRing case satisfies both, and that is verified by measuring**, which
is the only way to know:

- *It does not suck from inside*: the temperature stays within **+0.4 °C** of
  an independent thermometer. If the air came from the inside it would be
  several degrees.
- *It does not recirculate*: incense is lit next to it and the PM2.5 decay is
  timed against a reference sensor. Decay constant **9.7 min versus 8.7** for
  the other device. If it re-breathed its own outlet, its tail would be much
  longer than the room's.

### On measuring the offset

Here are 22 hours of real measurements against a Qingping Air Monitor 2 and an
independent thermometer, all three together on the same table. They serve as a
warning, because every step along the way invited you to correct something
that did not need correcting.

**Two devices give you the difference, never who is right.** Twelve hours
against the Qingping gave +1.05 °C and −8.4 % humidity, very steady, and the
obvious conclusion was to apply −1.1 °C. A third thermometer between the two
tore it down: it read 26.1 °C and 56 %, meaning the SEN66 at **+0.4 °C** and
the Qingping at −0.4 °C. The humidity mismatch was **the Qingping's**
(+8.9 %), not the SEN66's. Aligning one with the other would only have
propagated the error of whichever one you take as the standard.

**A whole day, not a few hours.** That temperature difference was so steady
because there was only daytime data. With the full cycle it goes from **+0.20
to +1.30 °C**: in the small hours it narrows because the other device heats up
and the SEN66 does not. It varies by as much as the correction would be worth,
so a fixed offset is right at one hour and wrong at another.

**Check at several concentrations.** In the afternoon the SEN66 read 44 ppm
less CO₂ than the Qingping and it looked like a clear error. With the whole
night it is clear that it is not a shift but a **slope**:

| CO₂ (Qingping) | SEN66 | difference |
|----------------|-------|------------|
| 451            | 407   | −44        |
| 545            | 517   | −28        |
| 645            | 627   | −18        |
| 731            | 752   | +22        |
| 811            | 836   | +24        |

`SEN66 = 1.20 × Qingping − 138`, and **they cross at 675 ppm**. Neither of them
is "wrong": they have different gains and they coincide at the crossing point.
With data from a single stretch, either of them looks like the wrong one.

**Do not confuse a well-calibrated sensor with an anchored one.** The SEN66
spent five afternoon hours stuck at 403 ppm, which is suspiciously the
baseline of outdoor air, and it looked as though self-calibration had fixed
its zero too low. The night curve cleared it up: 403 → 500 → 642 → 720 → **831 at dawn**, the textbook rise of a closed
room with people sleeping. The
afternoon was genuinely ventilated and the sensor followed it.

**Conclusion: no offset is applied on this device.** The +0.4 °C against the
reference fits within the SEN66's own tolerance (±0.5 °C), and the difference
is not even constant. Correcting that would be fitting noise, made worse by
the fact that an offset gets forgotten and stays there forever.

## Structure

```
main/
  app_main.c      boot order, tasks and clock
  board.h         verified board pinout (do not re-derive)
  display.c       CO5300 over QSPI + CST9217 + LVGL port
  sen66.c         sensor I2C driver (own bus, CRC-8, auto-detect)
  air.c           pure logic: metrics, thresholds, levels, colors
  history.c       24 h circular history in PSRAM
  ui.c            the six pages (LVGL only, no ESP-IDF)
  oled_care.c     AMOLED care policy: pixel shift + brightness (pure logic)
  net.c           WiFi station + portal + SNTP
  ha_mqtt.c       auto-discovery and publishing
  webcfg.c        web server, JSON API and the update endpoints
  settings.c      persistence in NVS
  rtc_pcf85063.c  RTC (real time with no network)

  version.h       the one place APP_VERSION is written
  fw_meta.c       identity + image validation (pure)
  ota_state.c     update lifecycle state machine (pure)
  boot_policy.c   what a new image must prove to be kept (pure)
  cfg_compat.c    which saved settings blob may be loaded (pure)
  fw_ota.c        the flashing: validate, write the spare slot, finalize
  fw_boot.c       boot validation and rollback confirmation
  fw_auth.c       the optional panel password
  fw_diag.c       the update/boot record in NVS
sim/              SDL2 simulator that reuses air.c, history.c and ui.c
tests/            host tests (CTest) for the pure logic: make test
tools/            release.sh (artifacts for the web installer)
```

`air.c`, `history.c`, `ui.c`, `oled_care.c` and the four pure firmware modules
above include nothing from ESP-IDF: that is what makes it possible to compile
them the same way on the PC and test them without a board. `oled_care.c` does
not include LVGL either, which is why the host tests can run it directly.

## Status

It builds clean (no warnings) and the UI is verified in the simulator page by
page. Display, touch, RTC and SEN66 were confirmed on the board on 2026-08-20;
the SEN66 is on I2C bus 1 at 100 kHz. **The AMOLED care profile is verified in
the simulator and by the host tests, not on the panel**: the shift geometry is
checked automatically, but the wear this is meant to avoid, and the power saved
by dimming, have not been measured.

**The firmware update path is tested on the host, not on the panel.** What the
host tests cover is the policy: version ordering, image rejection, the update
state machine (one session at a time, no reboot before verification), which
startup failures may send an image back and which may not, and the settings
compatibility rules. The kinds of update that matter in practice — the erase
stalling the other core, a Wi-Fi drop in the middle of a 2 MB upload, a real
rollback after a bad image, and how long the confirmation window actually needs
— **have not been exercised on hardware yet**. The first OTA on this device is
the test.

Once the board goes into the case, the `BOARD_LCD_ROTATION` screen rotation
still has to be adjusted depending on how the USB-C ends up.

## License

**[PolyForm Noncommercial 1.0.0](LICENSE).** You may use, modify and share it
freely **for any non-commercial purpose**: personal use, research, teaching,
non-profit organizations. What you may not do is sell it or use it inside a
paid product or service.

It is worth saying plainly: **this is not free software** in the OSI sense,
precisely because it restricts commercial use. It is a deliberate decision. If
you want to use it commercially, write to me and we will talk about it.

And with no warranty of any kind: this is a home project, **not a certified
measuring instrument**. Do not use it for anything where someone's health
depends on the number it shows.

### What that license does not cover

- The **fonts** in `main/fonts/` are derived from Montserrat and remain under
  [SIL OFL 1.1](main/fonts/NOTICE.md).
- The **dependencies** (ESP-IDF, LVGL, the Espressif and Waveshare components)
  keep their own, which are permissive.
- If there is ever a **3D model** to print, it will come with its own license:
  Creative Commons expressly advises against its licenses for software, and
  the other way round PolyForm is not meant for physical objects.

## Acknowledgments

- **[PowerDot Air](https://makerworld.com/es/models/3029930-powerdot-air-home-assistant-air-sensor)**
  by Scoolt96, on the Waveshare 1.46" LCD, which is where the idea came from.
  Its firmware is closed-source, so there is not a line of his here: this is an
  implementation of my own for a different screen.
- **Sensirion**, for publishing its drivers with real documentation. The SEN66
  protocol of this firmware is verified against
  [raspberry-pi-i2c-sen66](https://github.com/Sensirion/raspberry-pi-i2c-sen66).
- **Espressif**, for ESP-IDF and for the component
  [es8311](https://components.espressif.com/components/espressif/es8311), from
  which the audio codec's register sequence was copied (it uses the old I2C
  API, so here it is rewritten on top of the new one).
- **Waveshare**, for publishing the board's
  [hardware reference](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.75).
  Note: the header pin order it gives does NOT match the silkscreen; the copper
  is what rules.
