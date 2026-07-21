// SPDX-License-Identifier: GPL-2.0
/*
 * AM2320 temperature and humidity sensor driver - IIO subsystem interface.
 *
 * Registers with the kernel's Industrial I/O subsystem, which is the standard
 * framework for sensors and ADCs. Readings appear under sysfs in the units IIO
 * mandates (millidegrees Celsius, milli-percent RH):
 *
 *   $ cat /sys/bus/iio/devices/iio:device0/in_temp_input
 *   30100
 *   $ cat /sys/bus/iio/devices/iio:device0/in_humidityrelative_input
 *   93000
 *
 * Any IIO-aware tool can consume this without knowing anything about the AM2320.
 */

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/math.h>	/* abs() */

#define DRIVER_NAME		"am2320"

/* AM2320 protocol constants */
#define AM2320_CMD_READ		0x03	/* function code: read registers */
#define AM2320_REG_START	0x00	/* first register (humidity high byte) */
#define AM2320_READ_LEN		0x04	/* 4 data bytes: hum_H hum_L temp_H temp_L */
#define AM2320_RESP_LEN		8	/* func + len + 4 data + 2 CRC */

/*
 * Per-device state. Note how much smaller this is than the character device
 * version: no cdev, no class, no dev_t. IIO owns all of that.
 */
struct am2320_data {
	struct i2c_client	*client;
	struct mutex		lock;	/* serialises I2C transactions */
};

/* Modbus CRC16, as specified in the AM2320 datasheet. */
static u16 am2320_crc16(u8 *buf, int len)
{
	u16 crc = 0xFFFF;
	int i;

	while (len--) {
		crc ^= *buf++;
		for (i = 0; i < 8; i++) {
			if (crc & 0x01) {
				crc >>= 1;
				crc ^= 0xA001;
			} else {
				crc >>= 1;
			}
		}
	}
	return crc;
}

/*
 * Read one measurement. Results are returned in tenths of a unit through the
 * out-parameters (305 == 30.5 degC, 980 == 98.0 %).
 *
 * Raw i2c_transfer() is used rather than SMBus helpers because the wake-up
 * transaction is expected to be NAKed by the sleeping sensor; SMBus would treat
 * that as fatal.
 */
static int am2320_read_sensor(struct am2320_data *data, int *temp, int *humid)
{
	struct i2c_client *client = data->client;
	u8 wake_cmd = 0x00;
	u8 read_cmd[3] = { AM2320_CMD_READ, AM2320_REG_START, AM2320_READ_LEN };
	u8 rx[AM2320_RESP_LEN];
	u16 crc_calc, crc_recv;
	int ret;

	/* Step 1: wake the sensor. It will not acknowledge this. */
	struct i2c_msg wake_msg = {
		.addr	= client->addr,
		.flags	= 0,
		.len	= 1,
		.buf	= &wake_cmd,
	};
	i2c_transfer(client->adapter, &wake_msg, 1);
	usleep_range(1000, 1500);

	/* Step 2: issue the read command */
	struct i2c_msg cmd_msg = {
		.addr	= client->addr,
		.flags	= 0,
		.len	= sizeof(read_cmd),
		.buf	= read_cmd,
	};
	ret = i2c_transfer(client->adapter, &cmd_msg, 1);
	if (ret < 0)
		return ret;
	usleep_range(1600, 2000);

	/* Step 3: read the response */
	struct i2c_msg recv_msg = {
		.addr	= client->addr,
		.flags	= I2C_M_RD,
		.len	= sizeof(rx),
		.buf	= rx,
	};
	ret = i2c_transfer(client->adapter, &recv_msg, 1);
	if (ret < 0)
		return ret;

	if (rx[0] != AM2320_CMD_READ || rx[1] != AM2320_READ_LEN)
		return -EIO;

	crc_calc = am2320_crc16(rx, 6);
	crc_recv = rx[6] | (rx[7] << 8);
	if (crc_calc != crc_recv)
		return -EIO;

	*humid = (rx[2] << 8) | rx[3];
	*temp = ((rx[4] & 0x7F) << 8) | rx[5];
	if (rx[4] & 0x80)	/* MSB of the high byte is the sign bit */
		*temp = -*temp;

	return 0;
}

/*
 * Channel declarations: what this device measures.
 *
 * IIO_CHAN_INFO_PROCESSED means the driver returns a value already in IIO's
 * canonical unit, so userspace does not have to apply a scale factor. The
 * resulting sysfs files are in_temp_input and in_humidityrelative_input.
 */
static const struct iio_chan_spec am2320_channels[] = {
	{
		.type = IIO_TEMP,
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
	},
	{
		.type = IIO_HUMIDITYRELATIVE,
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
	},
};

/*
 * Called by IIO when userspace reads one of the channel files. The kernel says
 * which channel and which attribute; the driver fills in *val and returns a
 * IIO_VAL_* constant describing how to interpret it.
 */
static int am2320_read_raw(struct iio_dev *indio_dev,
			   struct iio_chan_spec const *chan,
			   int *val, int *val2, long mask)
{
	struct am2320_data *data = iio_priv(indio_dev);
	int temp, humid, ret;

	switch (mask) {
	case IIO_CHAN_INFO_PROCESSED:
		mutex_lock(&data->lock);
		ret = am2320_read_sensor(data, &temp, &humid);
		if (ret) {
			/* A single retry: the sensor may have gone back to sleep */
			usleep_range(10000, 15000);
			ret = am2320_read_sensor(data, &temp, &humid);
		}
		mutex_unlock(&data->lock);
		if (ret)
			return ret;

		/* The sensor reports tenths; IIO wants millidegrees and
		 * milli-percent, so scale by 100.
		 */
		if (chan->type == IIO_TEMP)
			*val = temp * 100;
		else
			*val = humid * 100;

		return IIO_VAL_INT;

	default:
		return -EINVAL;
	}
}

static const struct iio_info am2320_info = {
	.read_raw = am2320_read_raw,
};

/*
 * Called by the kernel once a device tree node with a matching "compatible"
 * string is found. Every allocation here is devm_-managed, which is why this
 * driver needs no remove() function at all.
 */
static int am2320_probe(struct i2c_client *client)
{
	struct iio_dev *indio_dev;
	struct am2320_data *data;
	int temp, humid, ret;

	/* Allocates the iio_dev plus room for our private struct alongside it;
	 * iio_priv() returns a pointer to that private area.
	 */
	indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	data->client = client;
	mutex_init(&data->lock);

	/* Confirm the sensor responds before claiming the device. The first
	 * attempt often fails because the sensor is asleep.
	 */
	mutex_lock(&data->lock);
	ret = am2320_read_sensor(data, &temp, &humid);
	if (ret) {
		usleep_range(10000, 15000);
		ret = am2320_read_sensor(data, &temp, &humid);
	}
	mutex_unlock(&data->lock);
	if (ret) {
		dev_err(&client->dev, "sensor not responding: %d\n", ret);
		return ret;
	}

	dev_info(&client->dev, "AM2320 found: %s%d.%d C, %d.%d %%\n",
		 temp < 0 ? "-" : "", abs(temp) / 10, abs(temp) % 10,
		 humid / 10, humid % 10);

	indio_dev->name = DRIVER_NAME;
	indio_dev->info = &am2320_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = am2320_channels;
	indio_dev->num_channels = ARRAY_SIZE(am2320_channels);

	/* Creates /sys/bus/iio/devices/iio:deviceN/ and tears it down
	 * automatically when the device goes away.
	 */
	return devm_iio_device_register(&client->dev, indio_dev);
}

/* Must match the "compatible" property in the device tree overlay */
static const struct of_device_id am2320_of_match[] = {
	{ .compatible = "asair,am2320" },
	{ }
};
MODULE_DEVICE_TABLE(of, am2320_of_match);

/* Fallback for non-device-tree instantiation */
static const struct i2c_device_id am2320_id[] = {
	{ "am2320", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, am2320_id);

static struct i2c_driver am2320_driver = {
	.driver = {
		.name		= DRIVER_NAME,
		.of_match_table	= am2320_of_match,
	},
	.probe		= am2320_probe,
	/* No .remove - every resource is devm_-managed */
	.id_table	= am2320_id,
};

module_i2c_driver(am2320_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Nghia Ha");
MODULE_DESCRIPTION("AM2320 temperature/humidity sensor - IIO driver");
MODULE_VERSION("0.2");
