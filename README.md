# AM2320 Linux Kernel Driver

Two Linux kernel drivers for the **AM2320** temperature and humidity sensor,
implemented on a Raspberry Pi 4 and tested against real hardware.

The same sensor is exposed two different ways, to contrast a hand-rolled
character device against the kernel's standard sensor framework:

| | Interface | Userspace access |
|---|---|---|
| [`01-char-device`](01-char-device/) | Character device | `cat /dev/am2320` |
| [`02-iio-driver`](02-iio-driver/) | IIO subsystem | `cat /sys/bus/iio/devices/iio:device0/in_temp_input` |

The IIO version is the production-appropriate one — it is shorter, needs no
manual cleanup path, and speaks a standard interface that any IIO-aware tool can
consume. The character device version is kept because the contrast is the point.

## Why the AM2320 is interesting

The AM2320 sleeps between readings to avoid self-heating skewing its temperature
measurement. It only responds after being woken, which has two consequences that
shape the driver:

1. The wake-up is a deliberately **unacknowledged** I2C write. The sensor NAKs it.
   This means SMBus helpers and `regmap` can't be used — they treat the NAK as a
   fatal error. The driver drops to raw `i2c_transfer()` and ignores the result of
   the wake transaction.
2. The sensor is invisible to `i2cdetect` on a cold scan and only appears on a
   second pass, once the first scan has woken it.

Readings are validated with a Modbus CRC16 before being accepted.

## Hardware

| Item | Detail |
|------|--------|
| Board | Raspberry Pi 4 Model B (BCM2711, 4 GB) |
| OS | Raspberry Pi OS (Debian 13 "trixie") |
| Kernel | 6.18.x, `aarch64` |
| Sensor | AM2320, I2C address `0x5C`, on `i2c-1` |

### Wiring

| AM2320 pin | Pi physical pin | Signal |
|------------|-----------------|--------|
| VDD | 1 | 3.3 V |
| SDA | 3 | GPIO2 / I2C1 SDA |
| GND | 6 | GND |
| SCL | 5 | GPIO3 / I2C1 SCL |

Pull-ups are required on SDA and SCL. The Pi's internal pull-ups are usually
sufficient; add 4.7 kΩ externally if readings are unreliable.

![AM2320 wired to a Raspberry Pi 4 on a breadboard](docs/images/wiring.jpg)

Verify the sensor is present before loading any driver — run the scan twice, as
the first pass only wakes it:

```bash
i2cdetect -y 1; sleep 1; i2cdetect -y 1
# expect 5c to appear in the second table
```

![i2cdetect finding the sensor at 0x5c on the second pass](docs/images/i2cdetect.jpg)

Note the first table is empty and the second shows `5c` — the sensor was asleep
during the first scan. See [docs/wiring.md](docs/wiring.md) for troubleshooting.

## Device tree

Both drivers bind through the same overlay, which declares the sensor on `i2c-1`
at `0x5C` with `compatible = "asair,am2320"`. That string is what the kernel
matches against each driver's `of_match_table` to decide whether to call `probe()`.

```bash
dtc -@ -I dts -O dtb -o am2320.dtbo am2320-overlay.dts
sudo cp am2320.dtbo /boot/firmware/overlays/
sudo dtoverlay am2320          # load now, no reboot
```

To load it on every boot instead, add `dtoverlay=am2320` to
`/boot/firmware/config.txt`.

Confirm the node reached the live device tree:

```bash
cat /proc/device-tree/soc/i2c@7e804000/am2320@5c/compatible
# asair,am2320
```

## Building

Kernel headers matching the running kernel are required:

```bash
sudo apt install linux-headers-rpi-v8 build-essential device-tree-compiler
```

Then, in either driver directory:

```bash
make
sudo insmod <module>.ko
dmesg | tail
```

Only one of the two drivers can be bound at a time — they match the same
`compatible` string. Unload one before loading the other.

The IIO driver depends on the IIO core, which is a separate module. `insmod` does
not resolve dependencies, so load the core first:

```bash
sudo modprobe industrialio
sudo insmod am2320_iio.ko
```

## Notes

These are learning drivers. A production version would add runtime PM, a
minimum interval between reads (the datasheet specifies 2 s), and proper
device tree bindings documentation.

## License

GPL-2.0
