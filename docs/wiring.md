# Wiring the AM2320 to a Raspberry Pi 4

| AM2320 pin | Pi physical pin | Signal |
|------------|-----------------|--------|
| 1 — VDD | 1 | 3.3 V |
| 2 — SDA | 3 | GPIO2 / I2C1 SDA |
| 3 — GND | 6 | GND |
| 4 — SCL | 5 | GPIO3 / I2C1 SCL |

Pin order on the sensor is VDD, SDA, GND, SCL — note that GND sits between the
two signal lines, which is easy to get wrong.

Use 3.3 V, not 5 V.

![AM2320 wired to a Raspberry Pi 4](images/wiring.jpg)

## Pull-up resistors

I2C requires pull-ups on both SDA and SCL. The Pi has internal pull-ups of
roughly 1.8 kΩ on GPIO2 and GPIO3, which is usually enough for a short bench
connection. Add 4.7 kΩ resistors to 3.3 V if readings are intermittent.

## Verifying the connection

Enable I2C if it isn't already:

```bash
sudo raspi-config nonint do_i2c 0
ls /dev/i2c-*        # expect /dev/i2c-1
```

Then scan the bus twice. The AM2320 sleeps and will not answer a cold scan — the
first pass wakes it, the second finds it:

```bash
i2cdetect -y 1; sleep 1; i2cdetect -y 1
```

Expected output on the second table:

```
     0  1  2  3  4  5  6  7  8  9  a  b  c  d  e  f
50: -- -- -- -- -- -- -- -- -- -- -- -- 5c -- -- --
```

![Three consecutive scans; only the second finds the sensor](images/i2cdetect.jpg)

An entirely empty table on both passes usually means a wiring fault rather than a
sleeping sensor — check VDD and GND first.
