# AM2320 — IIO Driver

Registers the sensor with the kernel's Industrial I/O subsystem. Readings appear
under sysfs in IIO's canonical units — millidegrees Celsius and milli-percent RH.

```
$ cat /sys/bus/iio/devices/iio:device0/name
am2320
$ cat /sys/bus/iio/devices/iio:device0/in_temp_input
30100                       # 30.100 degC
$ cat /sys/bus/iio/devices/iio:device0/in_humidityrelative_input
93000                       # 93.000 % RH
```

## Build and load

```bash
# Device tree overlay (skip if already loaded from 01-char-device)
make dtbo
sudo cp am2320.dtbo /boot/firmware/overlays/
sudo dtoverlay am2320

# IIO core is a separate module and insmod does not resolve dependencies,
# so load it first
sudo modprobe industrialio

make
sudo insmod am2320_iio.ko
```

Skipping the `modprobe industrialio` step produces:

```
am2320_iio: Unknown symbol devm_iio_device_alloc (err -2)
am2320_iio: Unknown symbol __devm_iio_device_register (err -2)
```

which means the module's references to the IIO core have nothing to resolve
against.

![Kernel log showing unresolved IIO symbols, then a successful probe](../docs/images/iio-dmesg.jpg)

Confirm the dependency is in place with:

```bash
lsmod | grep industrialio
# industrialio  118784  1 am2320_iio
```

The trailing `1 am2320_iio` is the use count — one module currently depends on it.

The full sequence, from the failed loads through to reading the sensor:

![Loading the IIO core, inserting the driver, and reading both channels](../docs/images/iio-output.jpg)

The `File exists` error partway through is not a failure — it means the module
was already loaded and cannot be inserted twice. `rmmod` first to reload.

## Unload

```bash
sudo rmmod am2320_iio
```

## What IIO provides

The character device version returns `Temp: 30.9 C, Humidity: 97.8 %`, a bespoke
string every consumer must parse. IIO instead gives each measurement its own
sysfs file in a documented unit, so generic tooling — `iio-utils`, `libiio`,
Python bindings — works against this driver without knowing what an AM2320 is.
Swapping the sensor for a different one means changing the driver, not every
application.

## Implementation notes

**Channel declarations.** `am2320_channels[]` declares two channels, `IIO_TEMP`
and `IIO_HUMIDITYRELATIVE`. Both use `IIO_CHAN_INFO_PROCESSED`, meaning the
driver returns values already in canonical units and userspace applies no scale
factor. That is what names the files `in_temp_input` rather than `in_temp_raw`.

**`read_raw()`.** The IIO equivalent of a character device's `read()`. The kernel
passes which channel and which attribute were requested; the driver fills in
`*val` and returns an `IIO_VAL_*` constant describing how to interpret it.

**No `remove()`.** Every resource is allocated through a `devm_` helper —
`devm_iio_device_alloc()` and `devm_iio_device_register()` — so the kernel
unwinds everything when the device disappears. Compare against the character
device version, which unwinds four allocations by hand.

## Comparison

| | Character device | IIO |
|---|---|---|
| Lines of C | ~290 | ~230 |
| `remove()` needed | yes, 4 manual teardowns | no |
| Interface | `/dev/am2320`, ad-hoc text | sysfs, documented units |
| Generic tooling | none | `iio-utils`, `libiio` |
