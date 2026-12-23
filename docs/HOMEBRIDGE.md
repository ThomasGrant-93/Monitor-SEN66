# Homebridge (HomeKit) without Home Assistant

The device publishes over MQTT exactly as it does for Home Assistant; what
changes is who listens. With [`homebridge-mqttthing`](https://github.com/arachnetech/homebridge-mqttthing)
it ends up in Apple's **Home** app and in Siri.

Configuration ready to paste: [`homebridge.json`](homebridge.json).
The `apply` functions are tested against the device's real JSON.

## Setup

1. **Broker**: set it up as [MQTT.md](MQTT.md) explains. With Homebridge leave
   the **discovery prefix empty** in the device panel: only Home Assistant
   understands auto-discovery, and otherwise eleven retained messages are left
   in the broker that nobody consumes.

2. **Plugin**: from the Homebridge interface, or from the console if it is the
   official installation with its own Node in `/opt/homebridge`:

   ```bash
   hb-service add homebridge-mqttthing
   ```

3. **Device**: in its web panel, broker `mqtt://BROKER_IP:1883` with that
   username and password. Saving restarts it.

4. **Homebridge**: paste the two accessories from `homebridge.json` inside the
   `accessories` array of your `config.json` and restart.

> **Edit these accessories ONLY as JSON.** The Homebridge interface form cannot
> represent topics with an `apply` function, and saving from there —even if you
> only change the name— wipes the whole `topics` block. The accessory still
> shows up in HomeKit, but it no longer reads anything, and errors like
> `Cannot read properties of undefined (reading 'getAirQuality')` appear in the
> log. Use the interface's JSON editor (Config > JSON) or the file by hand.

## What you see and what you do not

| Metric                | In HomeKit                                                                         |
|-----------------------|------------------------------------------------------------------------------------|
| Overall level         | Air quality, 1-5 scale (1:1 mapping with the firmware's five)                      |
| PM2.5, PM10           | Densities, in the accessory details                                                |
| CO2                   | Level in ppm + CO2 accessory that warns above 1200 ppm                             |
| Temperature, humidity | Services inside the same accessory                                                 |
| **VOC and NOx**       | **Do not appear**                                                                  |
| Battery               | Level, charging state and low battery warning, if there is a cell                  |
| **Noise**             | **Not as a number**: HomeKit has no sound sensor. It goes as a binary "High noise" |

VOC and NOx are left out on purpose: HomeKit expects densities in ug/m3 and
the SEN66 gives *dimensionless indices* (1-500). Publishing them as if they
were a density would be inventing the unit. They are still visible on the
device screen and in its web panel.

**Exception, if you want graphs**: the Home app does not keep history, but the **Eve** app does, and for that mqttthing
requires `getVOCDensity`. If it is
worth it to you, add to the air quality accessory:

```json
"getVOCDensity": {
  "topic": "sen66-XXXXXX/state",
  "apply": "const v=JSON.parse(message).voc; return v==null?state:v;"
},
```

and `"history": true`. Knowing that number is an index disguised as ug/m3.

## Noise

HomeKit **has no sound level service at all**, nor does mqttthing invent one:
its sensor types are air, CO2, CO, contact, humidity, leak, light, motion,
occupancy, smoke, temperature and pressure. Period.

So the number does not fit. What does fit, and is useful, is a **threshold**: an
occupancy sensor called "High noise" that triggers above 65 dB, and with it you
can already build automations ("if there is noise and there is nobody at home,
tell me"). The threshold is changed in the accessory's own `apply`.

You could sneak the level in as a light sensor, which is the hack that goes
around, and the Home app would show "34 lx". It is not done for the same reason
VOC and NOx are left out: inventing a unit for a piece of data is worse than
not giving it.

## The battery

Homebridge **does not use auto-discovery**, so the battery does not appear by
itself as in Home Assistant: you have to give it the topics, and they already
come in `homebridge.json`. mqttthing adds a **battery service** to any accessory
as soon as it sees `getBatteryLevel`, `getChargingState` or
`getStatusLowBattery`.

They go only in the air quality accessory, not in the CO2 one: in both, the
Home app would show two batteries for the same device.

If the device **has no cell**, those fields do not appear in the JSON and the
`apply` functions return the previous value, so they do not get in the way; but
if you are never going to fit it with a battery, the clean thing is to remove
the three topics.

In the Home app the battery is not a separate icon: it shows **inside the
accessory**, in its settings. And if you have just added it, the app may take a
while to find out that the accessory has a new service; force-closing the app
is usually enough.

## The Node warning

Homebridge warns that the plugin asks for Node 18/20/22 and you have 24:

```
The plugin "homebridge-mqttthing" requires a Node.js version of
^18.12.0 || ^20.10.0 || ^22.11.0 which does not satisfy the current
Node.js version of v24.19.0
```

**It is a warning, not a failure, and it can be ignored.** There is no version
that fixes it: 1.1.49 is from January 2026 and still declares 22 as the
maximum. Checked with `logMqtt` enabled on Node 24.19.0 and Homebridge 2.4.0:
it receives the messages every 10 s, the `apply` functions decode them and the
characteristics update.

```
[CO2] Received MQTT: sen66-XXXXXX/state = {"co2":470,...}
[CO2] apply() function decoded message to [NORMAL]
[CO2] apply() function decoded message to [470]
```

Dropping Node to 22 to silence the warning would drag along all the other
plugins, which now work on 24: not worth it. Mind you, the author has not
tested on 24, so if the plugin one day does something strange, this is the
first thing to look at.

## Notes

- The 1200 ppm threshold of the CO2 warning is in the `apply`, not in the
  firmware: it is changed in `config.json` and restarting Homebridge is enough.
- The firmware publishes the Home Assistant auto-discovery messages anyway
  under `homeassistant/...`. Without HA they stay there retained without
  getting in the way, and if you one day add HA the device appears by itself.
  To not publish them, **empty the prefix** in the web panel.
- The state topic is published **retained**, so when Homebridge restarts the
  accessories recover the last value instantly. Without that, mqttthing starts
  warning of `characteristic value ... received "undefined"` until the next
  send arrives.
- The device **depends on none of this**: the screen and its web panel work
  even if the DietPi is off.
