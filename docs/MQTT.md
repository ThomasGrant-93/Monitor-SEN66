# The MQTT broker

The device does not talk directly to Home Assistant or HomeKit: it publishes
over MQTT and they are the ones listening. So **you need a broker**, and it is
the same step whether you are later going to
[Home Assistant](../README.md#home-assistant) or to [Homebridge](HOMEBRIDGE.md).
If you already have one, skip step 1.

## 1. Installing Mosquitto

### If Home Assistant runs as HAOS or supervised

Settings > Add-ons > Store, install **Mosquitto broker** and start it.
Create the user from Settings > People > Users and use it in step 3;
the add-on accepts the HA credentials. That is all: HA detects its own broker
and offers to configure the MQTT integration by itself.

### If it is a bare Debian (DietPi, Raspberry Pi OS, a container)

`dietpi-software` does NOT include it in its catalogue (checked on DietPi 10.6):
it goes through apt.

```bash
apt-get install -y mosquitto mosquitto-clients
```

Mosquitto 2.x from the factory **listens only on localhost and rejects
anonymous connections**. Freshly installed the monitor does not connect and
does not say why, so it has to be opened up:

```bash
cat > /etc/mosquitto/conf.d/local.conf <<'EOF'
listener 1883 0.0.0.0
allow_anonymous false
password_file /etc/mosquitto/passwd
EOF
mosquitto_passwd -c /etc/mosquitto/passwd monitor
chown mosquitto:mosquitto /etc/mosquitto/passwd
chmod 0600 /etc/mosquitto/passwd
systemctl restart mosquitto
```

Two stones you are sure to trip over:

- **Do not repeat `persistence` or `persistence_location`** in `conf.d`: they
  already come in the `mosquitto.conf` of the Debian package and the service
  refuses to start with `Duplicate persistence_location value`.
- **The password file must belong to `mosquitto:mosquitto` and be 0600.** With
  `root:root` the broker exits with status 13 (permission denied). It is
  confusing that `mosquitto_passwd`, running as root, warns you of just the
  opposite: the one in charge is the broker, which runs as `mosquitto`.

Check that it really started, because `restart` does not complain even when it
fails:

```bash
systemctl is-active mosquitto && ss -lntp | grep 1883
```

## 2. Deciding the discovery prefix

In the device panel, the **MQTT prefix** field decides whether it announces
itself:

| Value                     | Effect                                                                  |
|---------------------------|-------------------------------------------------------------------------|
| `homeassistant` (default) | Publishes auto-discovery and HA creates the device with its 11 entities |
| empty                     | Publishes no discovery. Use this **if you use Homebridge** and not HA   |

Leaving it empty with Homebridge is not cosmetic: otherwise eleven retained
configuration messages stay in the broker that nobody consumes.

## 3. Pointing the device at the broker

In its web panel (the IP shown on the screen), under Network and MQTT:

- **URI**: `mqtt://BROKER_IP:1883`
- **Username** and **password**: the ones from step 1
- **Prefix**: according to the table above

Saving restarts it and it connects. The screen shows the network status inside
the ring.

## 4. Checking that it publishes

From the broker machine, before touching HA or Homebridge. The state is
retained, so it must arrive **instantly**; if it takes a while, it is not
publishing:

```bash
mosquitto_sub -h localhost -u monitor -P 'YOUR_PASSWORD' -t '#' -v -C 5
```

With `#` everything there is in the broker comes out; the two that matter are
these, with `sen66-xxxxxx` derived from the MAC (the last six digits, the same
ones as the portal name `SEN66-XXXXXX`):

```
sen66-8625d4/status  online
sen66-8625d4/state   {"pm1":2.8,"pm25":3.4,...,"co2":563,"level":"good","rssi":-66}
```

- `state`: a JSON every 10 s with the nine metrics, the overall level and the
  WiFi coverage.
- `status`: `online` / `offline`, with *last will*. It is what makes HA mark the
  device as unavailable if it goes down instead of leaving the last value frozen
  pretending to be current.

Careful if you want to filter by topic instead of listening to everything:
MQTT's `+` wildcard occupies **a whole level**, so `sen66-+/state` matches
nothing. Either you use the full identifier, `sen66-8625d4/#`, or you listen to
`#`.

The `level` field is a **stable English identifier** (`good`, `fair`,
`moderate`, `poor`, `bad`) that does not change with the screen language, so
that automations do not break when you change it.

To see the discovery, if you have it enabled:

```bash
mosquitto_sub -h localhost -u monitor -P 'YOUR_PASSWORD' -t 'homeassistant/#' -v -C 11
```

## If it does not connect

| Symptom                                                         | Usual cause                                                                  |
|-----------------------------------------------------------------|------------------------------------------------------------------------------|
| The device says it does not connect and the broker logs nothing | Mosquitto is still on localhost only: the `listener` from step 1 is missing  |
| The broker log says `Connection refused: not authorised`        | Wrong username or password, or a missing `password_file`                     |
| It connects and drops every few seconds                         | Two clients with the same *client id*: they throw each other out             |
| HA does not create the device                                   | Empty prefix, or the MQTT integration is not added in HA                     |
| The values stay stuck                                           | Look at `status`: if it says `offline`, the one that went down is the device |

To see what is happening in the broker:

```bash
journalctl -u mosquitto -n 50 --no-pager
```

## Deleting the retained discovery

If you change prefix or remove the device, the configuration messages stay in
the broker because they are retained, and HA will go on resurrecting the ghost
device. They are cleaned by publishing empty to each topic:

```bash
for k in pm1 pm25 pm4 pm10 temperature humidity voc nox co2 level rssi; do
  mosquitto_pub -h localhost -u monitor -P 'YOUR_PASSWORD' -r -n \
    -t "homeassistant/sensor/sen66-xxxxxx/$k/config"
done
```
