# AM2320 — Character Device Driver

Exposes the sensor as `/dev/am2320`, returning a formatted string on read.

```
$ cat /dev/am2320
Temp: 30.9 C, Humidity: 97.8 %
```

## Build and load

```bash
# Device tree overlay
make dtbo
sudo cp am2320.dtbo /boot/firmware/overlays/
sudo dtoverlay am2320

# Driver
make
sudo insmod am2320.ko
```

Watch the kernel log in a second terminal (`sudo dmesg -w`) while loading. A
successful bind looks like:

```
am2320 1-005c: AM2320 found: 30.9 C, 97.8 %
am2320 1-005c: /dev/am2320 created
```

![Kernel log showing probe, sensor reading, and device node creation](../docs/images/chardev-dmesg.jpg)

The `1-005c` suffix is the kernel's device naming: bus `i2c-1`, address `0x5c`.
The final line, `AM2320 removed`, is `remove()` running on `rmmod`.

## Unload

```bash
sudo rmmod am2320
sudo dtoverlay -r am2320
```

## How it works

`probe()` is called by the kernel, not by the module. When the overlay declares a
node with `compatible = "asair,am2320"` and this driver lists the same string in
its `of_match_table`, the kernel matches the two and invokes `probe()` with a
handle to that sensor.

Inside `probe()` the driver takes a trial reading to confirm the sensor is really
there — returning an error aborts the bind and no `/dev` node appears. Only after
that does it register the character device.

Each `read()` triggers a fresh measurement. The three-step I2C conversation
(wake, command, read) is described in the [top-level README](../README.md).

## Design notes

**Why raw `i2c_transfer()` instead of SMBus helpers or regmap.** The wake-up
transaction is expected to be NAKed by the sleeping sensor. SMBus helpers and
regmap treat a NAK as a hard error and abort. Raw transfers let the driver
ignore that specific failure.

**Why the retry.** The sensor drifts back to sleep between reads. A single retry
after 10 ms covers the case where the wake-up didn't take on the first attempt.

**Cleanup ordering.** `devm_kzalloc()` handles the private struct, but the
character device layer has no `devm_` equivalent, so `alloc_chrdev_region` →
`cdev_add` → `class_create` → `device_create` is unwound in reverse both in the
`goto` error path and in `remove()`.

## Limitations

The output is an ad-hoc text format that every consumer has to parse. That is
precisely the problem the [IIO version](../02-iio-driver/) solves.
