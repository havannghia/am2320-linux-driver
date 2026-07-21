// SPDX-License-Identifier: GPL-2.0
/*
 * AM2320 temperature and humidity sensor driver - character device interface.
 *
 * Exposes readings as a formatted string on /dev/am2320:
 *   $ cat /dev/am2320
 *   Temp: 30.9 C, Humidity: 97.8 %
 *
 * See 02-iio-driver/ for the same sensor exposed through the IIO subsystem,
 * which is the appropriate interface for a sensor in production.
 */

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/math.h>	/* abs() */
#include <linux/minmax.h>	/* min_t() */

#define DRIVER_NAME	"am2320"
#define CLASS_NAME	"am2320_class"
#define DEVICE_NAME	"am2320"

/* AM2320 protocol constants */
#define AM2320_CMD_READ		0x03	/* function code: read registers */
#define AM2320_REG_START	0x00	/* first register (humidity high byte) */
#define AM2320_READ_LEN		0x04	/* 4 data bytes: hum_H hum_L temp_H temp_L */
#define AM2320_RESP_LEN		8	/* func + len + 4 data + 2 CRC */

/* Per-device state */
struct am2320_data {
	struct i2c_client	*client;
	struct mutex		lock;	/* serialises I2C transactions */

	/* character device plumbing */
	dev_t			devnum;
	struct cdev		cdev;
	struct class		*class;
	struct device		*device;

	/* most recent reading, in tenths of a unit */
	int			temperature;	/* 305 == 30.5 degC */
	int			humidity;	/* 980 == 98.0 % */
};

/*
 * Modbus CRC16, as specified in the AM2320 datasheet. Used to validate that
 * the eight received bytes are intact before trusting the measurement.
 */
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
 * Read one measurement from the sensor.
 *
 * Raw i2c_transfer() is used rather than the SMBus helpers because of the
 * wake-up step: the sensor is asleep and will NAK the first transaction. SMBus
 * helpers treat that NAK as fatal; here it is expected, so the return value of
 * the wake transfer is deliberately ignored.
 */
static int am2320_read_sensor(struct am2320_data *data)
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
	usleep_range(1000, 1500);	/* datasheet: at least 800 us */

	/* Step 2: issue the read command */
	struct i2c_msg cmd_msg = {
		.addr	= client->addr,
		.flags	= 0,
		.len	= sizeof(read_cmd),
		.buf	= read_cmd,
	};
	ret = i2c_transfer(client->adapter, &cmd_msg, 1);
	if (ret < 0) {
		dev_dbg(&client->dev, "read command failed: %d\n", ret);
		return ret;
	}
	usleep_range(1600, 2000);	/* sensor needs ~1.5 ms to prepare data */

	/* Step 3: read the response */
	struct i2c_msg recv_msg = {
		.addr	= client->addr,
		.flags	= I2C_M_RD,
		.len	= sizeof(rx),
		.buf	= rx,
	};
	ret = i2c_transfer(client->adapter, &recv_msg, 1);
	if (ret < 0) {
		dev_dbg(&client->dev, "data read failed: %d\n", ret);
		return ret;
	}

	/* The sensor echoes the function code and byte count */
	if (rx[0] != AM2320_CMD_READ || rx[1] != AM2320_READ_LEN) {
		dev_err(&client->dev, "malformed response: 0x%02x 0x%02x\n",
			rx[0], rx[1]);
		return -EIO;
	}

	/* CRC covers the first six bytes; the trailing two are the CRC itself,
	 * transmitted little-endian.
	 */
	crc_calc = am2320_crc16(rx, 6);
	crc_recv = rx[6] | (rx[7] << 8);
	if (crc_calc != crc_recv) {
		dev_err(&client->dev, "CRC mismatch: computed 0x%04x, received 0x%04x\n",
			crc_calc, crc_recv);
		return -EIO;
	}

	data->humidity = (rx[2] << 8) | rx[3];
	data->temperature = ((rx[4] & 0x7F) << 8) | rx[5];
	if (rx[4] & 0x80)	/* MSB of the high byte is the sign bit */
		data->temperature = -data->temperature;

	return 0;
}

static int am2320_dev_open(struct inode *inode, struct file *file)
{
	/* Recover the containing struct from the embedded cdev */
	struct am2320_data *data = container_of(inode->i_cdev,
						struct am2320_data, cdev);

	file->private_data = data;
	return 0;
}

static int am2320_dev_release(struct inode *inode, struct file *file)
{
	return 0;
}

/*
 * Triggers a fresh measurement on every read and returns it as text.
 * Returning 0 once *ppos has advanced signals EOF, which is what stops `cat`.
 */
static ssize_t am2320_dev_read(struct file *file, char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct am2320_data *data = file->private_data;
	char out[64];
	int len, ret, temp, humid;

	if (*ppos > 0)
		return 0;

	mutex_lock(&data->lock);
	ret = am2320_read_sensor(data);
	if (ret) {
		/* A single retry: the sensor may have gone back to sleep */
		usleep_range(10000, 15000);
		ret = am2320_read_sensor(data);
	}
	/* Snapshot under the lock: formatting below must not read fields a
	 * concurrent reader could be overwriting after we unlock.
	 */
	if (!ret) {
		temp = data->temperature;
		humid = data->humidity;
	}
	mutex_unlock(&data->lock);

	if (ret)
		return ret;

	/* temp/10 alone loses the sign for -0.1..-0.9 (integer division
	 * truncates toward zero), so the sign is handled separately.
	 */
	len = snprintf(out, sizeof(out), "Temp: %s%d.%d C, Humidity: %d.%d %%\n",
		       temp < 0 ? "-" : "", abs(temp) / 10, abs(temp) % 10,
		       humid / 10, humid % 10);

	len = min_t(size_t, len, count);
	if (copy_to_user(ubuf, out, len))
		return -EFAULT;

	*ppos += len;
	return len;
}

static const struct file_operations am2320_fops = {
	.owner		= THIS_MODULE,
	.open		= am2320_dev_open,
	.read		= am2320_dev_read,
	.release	= am2320_dev_release,
};

/*
 * Called by the kernel once a device tree node with a matching "compatible"
 * string is found on an I2C bus. The client argument is the handle to that
 * specific sensor.
 */
static int am2320_probe(struct i2c_client *client)
{
	struct am2320_data *data;
	int ret;

	/* devm_ allocation is released automatically if probe fails or the
	 * device goes away, so there is no kfree() anywhere below.
	 */
	data = devm_kzalloc(&client->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->client = client;
	mutex_init(&data->lock);
	i2c_set_clientdata(client, data);

	/* Confirm the sensor actually responds before claiming the device.
	 * The first attempt often fails because the sensor is asleep.
	 */
	mutex_lock(&data->lock);
	ret = am2320_read_sensor(data);
	if (ret) {
		usleep_range(10000, 15000);
		ret = am2320_read_sensor(data);
	}
	mutex_unlock(&data->lock);
	if (ret) {
		dev_err(&client->dev, "sensor not responding: %d\n", ret);
		return ret;
	}

	dev_info(&client->dev, "AM2320 found: %s%d.%d C, %d.%d %%\n",
		 data->temperature < 0 ? "-" : "",
		 abs(data->temperature) / 10, abs(data->temperature) % 10,
		 data->humidity / 10, data->humidity % 10);

	/* Create /dev/am2320. Unwound in reverse order on failure and in
	 * remove(); the character device layer has no devm_ equivalent.
	 */
	ret = alloc_chrdev_region(&data->devnum, 0, 1, DEVICE_NAME);
	if (ret)
		return ret;

	cdev_init(&data->cdev, &am2320_fops);
	data->cdev.owner = THIS_MODULE;
	ret = cdev_add(&data->cdev, data->devnum, 1);
	if (ret)
		goto err_unregister;

	data->class = class_create(CLASS_NAME);
	if (IS_ERR(data->class)) {
		ret = PTR_ERR(data->class);
		goto err_cdev;
	}

	data->device = device_create(data->class, &client->dev, data->devnum,
				     NULL, DEVICE_NAME);
	if (IS_ERR(data->device)) {
		ret = PTR_ERR(data->device);
		goto err_class;
	}

	dev_info(&client->dev, "/dev/%s created\n", DEVICE_NAME);
	return 0;

err_class:
	class_destroy(data->class);
err_cdev:
	cdev_del(&data->cdev);
err_unregister:
	unregister_chrdev_region(data->devnum, 1);
	return ret;
}

static void am2320_remove(struct i2c_client *client)
{
	struct am2320_data *data = i2c_get_clientdata(client);

	/* Reverse of the creation order in probe() */
	device_destroy(data->class, data->devnum);
	class_destroy(data->class);
	cdev_del(&data->cdev);
	unregister_chrdev_region(data->devnum, 1);

	dev_info(&client->dev, "AM2320 removed\n");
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
	.remove		= am2320_remove,
	.id_table	= am2320_id,
};

module_i2c_driver(am2320_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Nghia Ha");
MODULE_DESCRIPTION("AM2320 temperature/humidity sensor - character device driver");
MODULE_VERSION("0.1");
