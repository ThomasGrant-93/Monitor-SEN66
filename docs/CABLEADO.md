# SEN66 wiring

Four wires. The sensor comes with a JST GH set of **six** conductors,
but two are not used: the SEN66 has no interface selection pin (that was
the SEN5x) and speaks I2C directly.

```
 Header of the board, SEEN FROM BEHIND with the USB-C on the right.
 Each pin carries its silkscreen name alongside it: you wire by LABEL,
 not by counting pins.

  ┌──────┬──────┬──────┬─────┬─────┬─────┬─────┬──────┐
  │ IO18 │ IO17 │ IO16 │ RXD │ TXD │ 3V3 │ GND │ VBUS │
  └──┬───┴──┬───┴──────┴─────┴─────┴──┬──┴──┬──┴──────┘
     │      │                         │     │        ^^^^
  yellow   green                    red   black     do not touch
     SCL    SDA                      VDD    GND       (5 V)
      │      │                         │     │
      └──────┴────────► SEN66 ◄────────┴─────┘

 SEN66 connector (6-pin JST GH), cable coming out upwards:
 pin 1 is the end of the RED wire.

  1 red  VDD · 2 black GND · 3 green SDA · 4 yellow   SCL
  5 blue NC  · 6 violet  NC          (5 and 6 not connected)
```

## Table

| Pin SEN66 | Wire color | → | Label on the board                       |
|-----------|------------|---|------------------------------------------|
| 1 VDD     | red        | → | **3V3**                                  |
| 2 GND     | black      | → | **GND**                                  |
| 3 SDA     | green      | → | **IO17**                                 |
| 4 SCL     | yellow     | → | **IO18**                                 |
| 5 NC      | blue       |   | *not connected* (internally tied to GND) |
| 6 NC      | violet     |   | *not connected* (internally tied to VDD) |

**How to orient the sensor connector**: with the cable coming out upwards,
pin 1 is the end of the **red wire**, and the order is red, black, green,
yellow, blue, violet. The blue and the violet ones are cut or insulated with
heat-shrink tubing: they are internally tied to GND and VDD and add nothing.

**Do not trust the header pin numbers.** The board silkscreen reads
`IO18 IO17 IO16 RXD TXD 3V3 GND VBUS` from left to right (from behind, USB-C on
the right), which is NOT the order given by the 1..8 numbering of the official
`HARDWARE_REFERENCE.md`. What is printed on the copper is what rules.

## Warnings that matter

- **At 3V3, never at VBUS.** The SEN66 wants **3.3 V ±5 %** — a narrow margin.
  The VBUS (5 V from the USB) is the pin at the **right-hand end**, next to GND
  and two positions from 3V3: it is the easy mistake to make. The board's GPIOs **do not tolerate 5 V**.
- **Current: peaks of up to 350 mA.** It is Sensirion's warning in their own
  driver, and Waveshare's documentation does not specify how much current the
  header's 3V3 can deliver. In practice the AXP2101's 3.3 V buck is more than
  enough, but the board has to be **powered from a 1 A or higher USB-C
  charger**, not from a hub port. Symptoms that it is not enough: brownout
  resets, I2C CRC errors or `fan_error` in the sensor status. Fix in that case:
  a separate 3.3 V supply for the sensor, common GND.
- **The SEN66's I2C address is `0x6B`, the same as the on-board QMI8658 IMU.**
  That is why the sensor goes to GPIO17/18 on a separate I2C bus (port 1) and
  not to the main bus (GPIO14/15): on the same bus they would step on each
  other.
- **Watch out for the GPIOs that look free and are not**: GPIO13 is the
  display's LCD_TE signal and GPIO21 is the IMU's INT2 interrupt. The only ones
  really free on the header are **16, 17 and 18** (plus UART0 on 43/44, if the
  serial console is not needed).
- **Short wires.** The bus runs at 100 kHz with the ESP32-S3's internal
  pull-ups (~45 kΩ, weak). With 10–15 cm of Dupont wire it works; if they get
  much longer and CRC errors show up, fit external 4.7 kΩ pull-ups to 3V3 on
  SDA and SCL.

## Check at startup

If something is not where it should be, the firmware says so on the console (`idf.py monitor`):

```
I (1500) sen66: detected product: 'SEN66'
I (1500) sen66: SEN66 initialized on SDA=17 SCL=18
I (1520) app: SEN66 serial 0123456789ABCDEF, firmware 2.3
```

If it does not answer on GPIO17/18, it sweeps the other header pairs and
reports which one works. And if it does not show up on any of them, it is
wiring: check 3V3, GND and that the wires are not crossed.

## Sources

- [Official hardware reference for the board](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.75/blob/main/HARDWARE_REFERENCE.md)
  (H2 header and full GPIO map).
- [Official SEN66 driver](https://github.com/Sensirion/arduino-i2c-sen66)
  (sensor pinout, wire colors, voltage and the 350 mA warning).
