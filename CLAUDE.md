# Monitor SEN66 — notes for working in this repo

Air quality monitor: Waveshare ESP32-S3-Touch-AMOLED-1.75 (466×466 round,
CO5300 + CST9217) + Sensirion SEN66, with MQTT autodiscovery for Home
Assistant. ESP-IDF 5.5 + LVGL 9. See [README.md](README.md) for usage.

There is an `esp32-desk-gadget` skill with this board's hardware cheat sheet
and the LVGL performance lessons: **consult it before touching the screen,
touch, PMU, RTC or audio**, and add to it whatever you learn.

## Invariants that must not be broken

- **`main/board.h` is the source of truth for the pinout**, verified across
  four projects and against the [official hardware
  reference](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.75/blob/main/HARDWARE_REFERENCE.md).
  Do not re-derive pins or "fix" them by eye.
- **Only GPIO16, 17 and 18 are free on the header** (plus UART0 on 43/44).
  GPIO13 is `LCD_TE` and GPIO21 is `QMI_INT2`: they look free and they are not.
- **The SEN66 goes on I2C bus 1, never bus 0.** It shares address `0x6B` with
  the board's QMI8658 IMU. And at 100 kHz: that is its maximum.
- **`air.c`, `history.c`, `ui.c` and `oled_care.c` cannot include anything from
  ESP-IDF.** That is what lets the simulator compile the same UI and the same
  logic. If something in the UI needs the platform (brightness, time), it comes
  in as a callback or a parameter, not with an `#include "esp_*.h"`.
  `oled_care.c` cannot include LVGL either: it is the AMOLED care policy
  (pixel shift + brightness), and it is compiled unchanged by the host tests.
- **The display is initialized BEFORE bringing up WiFi** (`app_main`). The DMA
  buffers need contiguous internal RAM and TLS needs it too; if WiFi goes
  first, it takes it.
- **ASCII only in the UI texts.** LVGL's Montserrat fonts carry no accents, no
  `¿`, and no micro sign. That is why the screen reads "Particulas" and
  "ug/m3" while MQTT does carry "µg/m³" and "°C" (`air_metric_unit_ui` versus
  `air_metric_unit_ha`).
- **No writing to NVS from the UI loop**: it freezes both cores for ~1 s.
  `settings_save()` is only called from the web server.
- **The panel's power state belongs to `ui.c`, and nobody writes the panel
  around it.** `display_set_brightness()` with a non-zero level silently leaves
  Sleep IN — it is the wake path in the driver — so a caller that writes the
  brightness while the state is SLEEP leaves the screen lit at full brightness,
  with the state machine believing it is asleep and no code path that re-sends
  the command. The web panel goes through the UI for that reason.
- **The web server runs on its own task and LVGL is not thread-safe, so it
  never calls into the UI directly.** It *requests*
  (`ui_request_brightness()`, `ui_request_care_config()`) and the 1 Hz UI tick
  applies the request in the LVGL task; that is why a slider can take up to a
  second to show. Only `ui_tick_1s()` and the code it calls may touch
  `s_cfg`, the care policy or any `lv_*` object from outside the LVGL task.
- **The idle clock is `s_user_ms` (`ui.c`), written only by real user
  activity**: a pressed touch sample, a page change, a brightness request, USB
  connected. Never by samples, charts, status text, MQTT, the RTC or redraws.
  LVGL's own `last_activity_time` cannot be moved by any of those either
  (only `lv_display_trigger_activity()` and a pressed pointer sample write it),
  but keeping the two separate is what makes the power log trustworthy.
- **Every visible widget lives inside `s_root`, the one translation
  container** (`ui.c`, created with `plain()` so the theme's card padding
  cannot displace aligned children). AMOLED care moves `s_root` by up to 2 px;
  anything parented to `lv_screen_active()` directly would stay put, and
  anything parented outside it would also fall outside the hit-testing that
  moves with the container. The screens draw their background on the screen
  (opaque black), which is what the vacated strip shows.
- **`display.c` remains the only writer of panel commands.** AMOLED care never
  sends a CO5300 command: it returns a decision (offset, brightness) and `ui.c`
  is the only applier, through the same two callbacks the rest of the UI uses.
  There is one panel power path, not two.
- **`night_brightness` in `settings_t` is dead except for migration.** The
  DIMMED level is `dim_brightness_percent` (1..100 % of `brightness`); the old
  absolute value is only read once, when a blob without care fields is loaded,
  to derive the percentage. Do not add a second control for it.

## Things about the round panel that have already been paid for

- The flush windows have to be **aligned to 2 px** or the AMOLED paints green
  lines at the edges (`round_area_cb` in `display.c`).
- At boot, the whole 480×480 of GRAM has to be **swept to black**: the panel's
  memory is larger than the 466 visible and `set_gap` does not cover every
  case.
- **Useful radius**: `RING_D` is 380 and the time and network status go INSIDE
  the ring (`LV_ALIGN_CENTER, -146` and `-124`). The ring used to be 322
  precisely because at a larger diameter the arc crossed where the status line
  went and the text became unreadable over the colour; moving the chrome
  inside is what unlocks the arc reaching almost to the edge.
- **The free space inside the ring is `RING_INNER_R` = 168**, not 190:
  `RING_D/2` is the outer edge and you have to subtract the 22 of the arc's
  thickness. All the page coordinates come from that.
- **The charts are full-bleed and below everything**: 430 px wide (wider than
  the ring itself), created BEFORE the rest so they stay in the background.
  The line passes behind the arms of the arc and the glass clips it, which is
  the PowerDot effect. Careful: crossing it through the centre covers the
  number — it has to go in the lower band (y≈+100), tested.
- **That lower band eats any text that falls inside it.** With 90 px of height
  centred on +100, the chart occupies from +55 to +145. Two pages carry text
  there: gases (the "100 = typical air" hint, at +118) and particulates (the
  PM1.0/PM4.0/PM10 figures, from +57 to +97). On both, the curve struck them
  through from side to side. Solution: an opaque background of the screen
  colour behind the text, which is what the ring already does in CO2; the line
  passes behind and shows through the gaps. Before putting a chart on a page,
  look at what lives between +55 and +145.
- **The two rings are not the same thing.** The one on the summary page is a
  traffic light painted whole, with an indicator as thick as the track; the
  measurement ones have an indicator 8 px thinner, because at the same
  thickness a small value draws a detached blob that looks like a render bug.
- **The pixel shift has ±2 px of room and no more than that is used.** The
  tightest content is the 430 px chart (18 px of margin per side), so a 2 px
  translation never clips it; the round bezel is a separate matter, the glass
  cuts the corners anyway. The shift is a single `lv_obj_set_pos()` on
  `s_root`, which is why the geometry is measured, not assumed: the simulator
  checks it with `--border-check` on every page and every offset.
- `lv_chart` works with integers. For metrics with decimals (temperature, PM)
  you have to **scale ×10** before feeding them in, or the curve comes out
  stepped (`chart_refresh`).
- **The panel runs over QSPI and the command phase is 32 bits.** The IDF IO
  reverses the bytes and the driver puts the write opcode in the high byte (`(0x02 << 24) | (cmd << 8)`). A "clean" call
  of the form
  `esp_lcd_panel_io_tx_param(io, 0x51, ...)` goes out with `0x00` in front and
  the panel silently ignores it, without returning an error. That is how the
  brightness had been since the first commit, so the "dimming" only changed
  page and not the light. To talk to the panel by hand, use `panel_write_cmd()`
  in `display.c`, which replicates the driver's packing.
- **Sleeping the display takes two commands, not one** (see
  `display_set_sleep`): `Display OFF` (0x28) cuts the emission and then
  `Sleep IN` (0x10) for the controller. On wake, `SLPOUT` (0x11) **needs
  ~120 ms** before accepting `DISPON` and the brightness; without that wait the
  panel stays black. And after `SLPIN` **the GRAM cannot be trusted**: the
  whole screen has to be invalidated, not patched in areas. On AMOLED grey does
  not exist (black = pixel off), so sleeping really does save; the exact
  consumption of `DISPON+SLPIN` **is not measured**.

## Workflow

Iterate the UI in the simulator, not by flashing:

```bash
cd sim && cmake --build build -j && ./build/sen66_sim --scenario bad
./build/sen66_sim --shots /tmp/caps 5   # captures to review without eyes
```

The simulator needs `idf.py build` to have been run once beforehand, so the
component manager leaves LVGL in `managed_components/`.

Host tests for the pure logic (`oled_care.c` today). No board, no ESP-IDF and
no LVGL:

```bash
make test                               # or: ctest --test-dir tests/build
```

Simulator flags that exist for AMOLED care: `--shift-interval SEC` (override
the 300 s profile so the shifted layouts are reachable in seconds),
`--border-check` (fail if a capture reaches the display edge, i.e. if the shift
pushed content out) and `--idle-log`, whose `[idle]` lines carry
`shift=+X,+Y shifts=N`.

Firmware:

```bash
source ~/esp/esp-idf/export.sh && idf.py build
idf.py -p /dev/cu.usbmodem1101 flash monitor
```

### Publishing to the web installer

GitHub Pages' `flash.html` is what installs it for people who do not compile. **There is no CI**: the repo has no
`.github/workflows`, so nothing publishes
itself. Everything lives on the `gh-pages` branch and is uploaded by hand:

1. Merge to `main` and **bump `APP_VERSION` in `main/version.h`**. The
   installer serves whatever version `firmware/manifest.json` says; if it is
   not touched, the web offers different bytes under the same number.
2. **The installer binary is NOT the OTA one.** The manifest declares a single
   part at `"offset": 0`, i.e. a merged image (bootloader + partition table +
   app). `build/monitor_sen66.bin` is only the app: published at offset 0 it
   gives a device that does not boot. You need `idf.py merge-bin`.
3. Commit on `gh-pages`: the new `.bin` in `firmware/` and `manifest.json` with
   `version` and `path` updated.
4. **The captures in `img/` also go stale.** They are the UI pages, and
   `index.html` states by hand how many there are ("Five pages", "nine
   metrics"). They are regenerated with the simulator, which produces them at
   the same size as the panel:

   ```bash
   ./build/sen66_sim --page N --warp 1 --offset 900 --scenario good --shots DIR 1
   ```

   Without `--page` and with 4 captures, the third already falls on the idle
   view.

## Already verified against the hardware (2026-08-20)

First real boot: display, touch, RTC and SEN66 (serial 0123456789ABCDEF,
firmware 4.1) working on GPIO17/18. What was learned:

- **The LVGL buffer cannot be a fixed number of rows.** On this board the
  largest contiguous internal block with DMA is **144 KB**, not Hamlet's
  ~192 KB, so the inherited 185 rows do not fit and `lvgl_port_add_disp()`
  fails in a bootloop. `display.c` now computes it at runtime, reserving 56 KB
  for the rest of the system. Do not hard-code it again.
- **Watch the free internal heap that `app_main` prints at the end.** With the
  buffer at maximum there were 26 KB left, very tight for WiFi in station mode
    + MQTT + OTA. With 96 rows there are 42 KB left. If something has to be cut,
      it is cut from the display: 96 and 114 rows flush the same 5 chunks per
      frame.
- **The header silkscreen wins over the documentation.** See `board.h`.
- **Recover the I2C bus before opening it** (`bus_recover()` in `sen66.c`). An
  ESP32 reset in the middle of a transaction leaves the SEN66 holding SDA to
  ground and the sensor shows up as "not detected" until the next power cycle.
  It happens on every `idf.py flash`. Manual SCL + STOP pulses.
- **An optimistic log is not a check.** Twice in the same session: `net.c`
  announced "portal open" with the radio off and `webcfg.c` announced
  192.168.4.1 while on the home network. Log what has been verified, not what
  was intended.

## Decisions taken

- **The web panel is passwordless on purpose.** Trusted home network, and in
  exchange updating over OTA is trivial. It is noted in the README so that it
  is a decision and not an oversight.
- **The fan is NOT cycled on battery.** It would be the biggest saving, but
  stopped it measures nothing (see the comment in `app_main.c`). Runtime
  measured with everything running: ~5 h with a 1000 mAh cell.

## Pending

1. Wiring photos in the MakerWorld listing. The text is already pasted (2026-08-22); a photo of the wired header is
   still missing, which removes
   the doubt that the text does not fully remove.

## Done, in case it is being looked for

- **AMOLED care, "Balanced" profile (2026-12-24)**. `oled_care.c` is pure
  policy: eight positions 2 px apart in a fixed sequence, 300 s apart by
  default; DIMMED is a percentage of the configured brightness (25 % by
  default, the configured value stays the ceiling and 100 % means "no dim");
  SLEEP parks the UI back at (0,0) and a wake starts a fresh interval, so the
  time spent asleep never queues a burst of shifts. A shift is **not** user
  activity: it does not move `s_user_ms`. The `care` block in `/api/state` and
  the `Power:` log lines are exposure **estimates** from the time in each state
  and the shift count — nothing in the project measures luminance, panel current
  or pixel degradation, and **no saving has been measured on hardware**.
  Verified: 8 000+ host assertions (`make test`), the eight offsets on all six
  pages in the simulator (exact 2 px translation, `--border-check` all clean)
  and the whole UI byte-identical to the previous frame while the offset is
  (0,0). **Still needs hardware**: that the emitted brightness still lands
  right on the real panel in every state, that a 2 px nudge is invisible at the
  300 s cadence, and the actual consumption of the DIMMED state (which was
  never measured either).
- **The dim transition is not faded on purpose** (2026-12-24). The only
  periodic hook the UI has is the 1 Hz power timer, so a fade would be one or
  two visible steps; a faster timer was ruled out because it would be a new
  invalidation source and a new task, both explicitly out of scope. The
  brightness command is sent only when the effective value changes, so an idle
  panel does not get one per second.

- **"The screen no longer sleeps" (2026-12-24)** was not the rendering work.
  Nothing in the draw path can move either inactivity clock: LVGL's
  `last_activity_time` is written only by `lv_display_trigger_activity()` and by
  a pressed pointer sample, and the state machine now keeps its own
  `s_user_ms`. The two real defects were elsewhere: the web panel's brightness
  went straight to `display_set_brightness()`, which leaves panel sleep behind
  the state machine's back (SLEEP state, panel lit, and nothing left to turn it
  off), and `screen_timeout_s` defaults to **0 = Never**, so on external power
  the panel is deliberately never touched until the timeout is set in the web
  panel. The power log now says which of the two it is; see `power_state_log()`
  in `app_main.c`.

- **Fan cleaning and touch read (1.7.3)**, PRs 3 and 4 by sellwanger. `0x5607`
  **requires the sensor to be stopped** (SEN6x datasheet 1.0, 4.8.23): while
  measuring it returns ACK and does not spin, so up to 1.7.2 neither the
  button nor the weekly cleaning did anything. It goes through
  `fan_clean_run()`, about 12.5 s without readings. And the touch no longer
  uses `lvgl_port_add_touch()`, which aborts on a single failed read: do not
  go back to it without checking whether Espressif removed that
  `ESP_ERROR_CHECK`. **Measured on the board (2026-12-03)**: the noise rises
  from -70 to -59 dBFS for 10 s, the first reading returns at 14 s and CO2 at
    19. VOC and NOx give **0 for about 45 s** and then the VOC stayed at 37 when
        it previously read 81, seven minutes later. It is not the 100 of a freshly
        erased algorithm, but it is not clear whether it is the sensor cooling down
        or the air: check it in the history.
- **Sound level meter (1.4.0)**. The mics go to an **ES7210 at 0x40**, not the
  ES8311. Hand-written driver (the official one uses the old I2C API). Three
  traps, one OTA each: probing with an invented ID register gives NACK (use
  `i2c_master_probe`); the I2S channel is enabled BEFORE configuring the codec;
  and above all **in full-duplex the clocks are generated by the TRANSMIT
  channel**, which `sound.c` only turned on while an alert was sounding —
  without MCLK the ES7210 delivers nothing. It is now always enabled and the
  amplifier still turns off between alerts.
- **The noise is calibrated at a 112 dB offset** (2026-09-09), measured with a
  phone sound-meter app held against the device and two anchor points 10 dB
  apart: ambient 54.6 dB versus −57.8 dBFS, music 64.2 versus −48.1. That gives
  112.4 and 112.2, i.e. a **constant offset and not a slope**, which is the
  only thing a constant can correct. The factory 120 came from a comparison
  against a Qingping that **is not valid**: 1,983 samples give a correlation of
  0.583, and in the final test the monitor rose 26 dB above its floor while the
  Qingping stayed at its 36 dB, alive. **Noise does not equalize in a room the
  way CO2 or temperature do**, so two devices in different places cannot be
  compared. You have to average energy over windows of tens of seconds on both
  sides at once: two instantaneous readings with music gave 95 and 111
  depending on the second chosen.

- **The SEN66 fan adds 0.9 dB to the noise floor** (2026-09-09), i.e. the fan
  alone is at about **36 dB SPL**: real but fifteen dB below a normal room.
  Eight 45 s windows alternating, looking at the **minimum**: ON −68.0 −68.0
  −68.4 −69.1 −69.3 (mean −68.6) versus OFF −69.2 −69.6 −69.6 (mean −69.5).
  All three OFF below the five ON and with a quarter of their spread. **This
  corrects the August attempt**, which with short windows gave +5.2 dB and then
  −5.6 dB (impossible) and was closed as "not measurable": the method was
  wrong, not the fan. The recipes that unblocked it: 45 s windows, the minimum
  or the 5th percentile as the statistic, and **alternating A/B/A/B instead of
  measuring A once and B once**.
- **The published level is instantaneous** (RMS over 125 ms), not an average, **the device floor is at 43 dB** and
  **there is no A-weighting**: the
  calculation is the raw RMS. The three things together explain why it reads
  53 dB where a domestic meter reads 37 without either being wrong. The A
  curve removes mostly lows, which is the only thing left in a silent room, so
  the difference is large at the bottom and small with music — that is why at
  75 dB it agrees with the Qingping within 2 dB. **There is no way to know how
  much is floor and how much is weighting** with the data available: a phone
  app gives a minimum of 28 dB where the monitor does not go below 43.
  Practical: below ~50 dB the number is not valid. If the low range ever
  matters, the step is to A-weight in `mic.c`.

- **The airflow of the AirRing enclosure is verified** (2026-08-22), not
  assumed. The SEN66 has two inlets (square hole and membrane) and one outlet (the fan), and Sensirion asks to separate
  them from each other and isolate
  them from the device's interior. Both checked by measuring: +0.4 °C against
  an independent thermometer rules out its drawing from inside the case, and an
  incense test gives a PM2.5 decay constant of **9.7 min versus 8.7** for the
  reference sensor, which rules out its re-breathing its own outlet. Data on
  the DietPi, `/root/prueba-humo-20260822.csv`.

- **NO offset is applied, neither temperature nor CO₂, and that is a measured
  decision** (2026-08-22): 22 h of logging against a Qingping Air Monitor 2
  plus an independent thermometer, all three on the same table. The whole
  reasoning is in the README, under "On measuring the offset", and the raw data
  on the DietPi, `/root/comparacion-20260821.csv`. In short:
    - Against the reference the SEN66 is at **+0.4 °C**, within its own
      tolerance (±0.5 °C). The humidity offset we were seeing was **the
      Qingping's** (+8.9 %), not the SEN66's.
    - The temperature difference **is not constant**: it ranges from +0.20 to
      +1.30 °C depending on the hour. A fixed offset is right at one hour and
      wrong at another.
    - In CO₂ the discrepancy is one of **slope, not of zero**:
      `SEN66 = 1.20 × Qingping − 138`, crossing at 675 ppm. Below it the SEN66
      reads lower and above it higher.
    - The CO₂'s ASC **is fine**: the 403 ppm of an afternoon looked like an
      anchored zero, but the night curve (403 → 831 at dawn) proves the
      afternoon was genuinely ventilated.
- **Three method lessons, all paid for in this session**: comparing two devices
  gives the difference and never who is right; a 24 h cycle has to be measured
  because a "constant" difference is usually only so during the day; and it
  has to be checked at several concentrations, because a lone stretch turns a
  slope difference into a false zero error.

- **CO₂ alarm and forced recalibration** reached the web panel in 1.2.0. The
  recalibration does not run on the server thread: the command requires
  measurement stopped, so the panel queues it and `sensor_task` runs it. Two
  details from Sensirion's documentation that are not deduced from the code:
  the returned correction carries an **offset of 0x8000**, and you have to wait **600 ms between stopping and
  recalibrating**.
- **The recalibration path is not tested against hardware**: triggering it
  writes to the sensor's EEPROM and only makes sense outdoors at 420 ppm.
  Validation, queuing and rejection of impossible references are tested.
- **Never edit the mqttthing accessories from the Homebridge form**: it erases
  the whole `topics` block, because it does not know how to represent `apply`
  functions. It happened, and left the four accessories reading nothing. See
  `docs/HOMEBRIDGE.md`.
- **The level that goes over MQTT is an English token** (`good`…`bad`), not the
  translated string. Changing it broke the Homebridge mapping and the README
  kept saying the old thing.
