// SPDX-License-Identifier: GPL-2.0-only
/* Original MTK userspace interface over the C4 MSA311 IIO producer.
 * No I2C transactions, calibration, power controls or synthetic samples.
 */
#define pr_fmt(fmt) "c4-msa311-mtk: " fmt
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/iio/iio.h>
#include <linux/jiffies.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/poll.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "protocol.h"

#define C4_NAME "m_acc_misc"
#define C4_NODE "/i2c1@11008000/msa311@62"
#define C4_RETRIES 24

static struct c4_stream stream;
static struct iio_channel channels[3];
static struct device *producer;
static struct module *provider;
static struct class *sensor_class;
static struct cdev accel_cdev;
static dev_t accel_devt;
static bool ready, stopping, disconnected;
static unsigned int attempts;
static DEFINE_MUTEX(lock);
static DECLARE_WAIT_QUEUE_HEAD(readers);
static void sample_work(struct work_struct *work);
static void bind_work(struct work_struct *work);
static DECLARE_DELAYED_WORK(sample, sample_work);
static DECLARE_DELAYED_WORK(binding, bind_work);

static bool available(void)
{
	return ready && !stopping && !disconnected;
}

/* Only reference a device registered by the specific, previously verified IIO driver. */
static int match_child(struct device *dev, const void *data)
{
	return dev->bus == &iio_bus_type && !strncmp(dev_name(dev), "iio:device", 10);
}

static int acquire_producer(void)
{
	struct device_node *node;
	struct i2c_client *cl;
	struct iio_dev *indio;
	struct device *child;
	struct module *owner;
	int i, ret = -ENODEV;

	node = of_find_node_by_path(C4_NODE);
	if (!node)
		return -ENODEV;
	if (!of_device_is_available(node) ||
	    !of_device_is_compatible(node, "mediatek,gsensor_msa311"))
		goto put_node;
	cl = of_find_i2c_device_by_node(node);
	if (!cl)
		goto put_node;
	if (!device_trylock(&cl->dev)) {
		ret = -EAGAIN;
		goto put_client;
	}
	if (!device_is_registered(&cl->dev) || !cl->dev.driver ||
	    strcmp(cl->dev.driver->name, "c4-msa311-iio") ||
	    cl->dev.of_node != node || cl->addr != 0x62 || !cl->adapter ||
	    cl->adapter->nr != 1 || cl->flags)
		goto unlock;
	owner = cl->dev.driver->owner;
	if (!try_module_get(owner))
		goto unlock;
	child = device_find_child(&cl->dev, NULL, match_child);
	if (!child)
		goto put_owner;
	indio = dev_to_iio_dev(child);
	if (!device_is_registered(child) || !indio->name ||
	    strcmp(indio->name, "msa311-13") || indio->num_channels != 3 ||
	    !indio->channels || !indio->info)
		goto put_child;
	for (i = 0; i < 3; i++) {
		const struct iio_chan_spec *chan = indio->channels + i;

		if (chan->type != IIO_ACCEL || !chan->modified ||
		    chan->channel2 != IIO_MOD_X + i || chan->address != i)
			goto put_child;
		channels[i].indio_dev = indio;
		channels[i].channel = chan;
	}
	producer = child;
	provider = owner;
	ret = 0;
	goto unlock;

put_child:
	put_device(child);
put_owner:
	module_put(owner);
unlock:
	device_unlock(&cl->dev);
put_client:
	put_device(&cl->dev);
put_node:
	of_node_put(node);
	return ret;
}

static void release_producer(void)
{
	put_device(producer);
	module_put(provider);
	producer = NULL;
	provider = NULL;
	memset(channels, 0, sizeof(channels));
}

/* The IIO consumer helpers serialize with producer unregistration. */
static int get_sample(int raw[3], int *micro)
{
	int i, integral, err;

	for (i = 0; i < 3; i++) {
		err = iio_read_channel_raw(&channels[i], &raw[i]);
		if (err != IIO_VAL_INT)
			return err < 0 ? err : -EIO;
	}
	err = iio_read_channel_attribute(&channels[0], &integral, micro, IIO_CHAN_INFO_SCALE);
	if (err != IIO_VAL_INT_PLUS_MICRO || integral)
		return err < 0 ? err : -EIO;
	return 0;
}

static void schedule_locked(unsigned long delay)
{
	if (available() && c4_running(&stream))
		mod_delayed_work(system_freezable_wq, &sample, delay);
	else
		cancel_delayed_work(&sample);
}

static void sample_work(struct work_struct *work)
{
	int raw[3], micro, err;
	unsigned long start, delay, elapsed;

	mutex_lock(&lock);
	if (!available() || !c4_running(&stream))
		goto out;
	start = jiffies;
	err = get_sample(raw, &micro);
	if (err == -ENODEV) {
		disconnected = true;
		c4_close_stream(&stream);
		wake_up_interruptible(&readers);
		goto out;
	}
	if (!err)
		err = c4_data(&stream, raw, micro, ktime_get_boottime_ns());
	if (!err)
		wake_up_interruptible(&readers);
	delay = msecs_to_jiffies(DIV_ROUND_UP(stream.period_ns, 1000000LL));
	if (err && err != -ENOSPC)
		delay = max(delay, msecs_to_jiffies(100));
	elapsed = jiffies - start;
	delay = elapsed < delay ? delay - elapsed : 1;
	schedule_locked(delay);
out:
	mutex_unlock(&lock);
}

static int accel_open(struct inode *inode, struct file *file)
{
	int ret = 0;

	mutex_lock(&lock);
	if (!available())
		ret = -ENODEV;
	else if (stream.opened)
		ret = -EBUSY;
	else {
		ret = stream_open(inode, file);
		if (!ret) {
			stream.opened = true;
			schedule_locked(0);
		}
	}
	mutex_unlock(&lock);
	return ret;
}

static int accel_close(struct inode *inode, struct file *file)
{
	mutex_lock(&lock);
	c4_close_stream(&stream);
	cancel_delayed_work(&sample);
	wake_up_interruptible(&readers);
	mutex_unlock(&lock);
	return 0;
}

static bool readable(void)
{
	return READ_ONCE(stream.nr) || !READ_ONCE(ready) ||
	       READ_ONCE(stopping) || READ_ONCE(disconnected);
}

static ssize_t accel_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
	struct c4_record records[16];
	unsigned int n;
	size_t bytes;
	int err;

	if (count < sizeof(records[0]))
		return -EINVAL;
	for (;;) {
		if (mutex_lock_interruptible(&lock))
			return -ERESTARTSYS;
		if (!available()) {
			mutex_unlock(&lock);
			return -ENODEV;
		}
		n = c4_take(&stream, records, min_t(size_t, ARRAY_SIZE(records),
						   count / sizeof(records[0])));
		mutex_unlock(&lock);
		if (n)
			break;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		err = wait_event_interruptible(readers, readable());
		if (err)
			return err;
	}
	bytes = n * sizeof(records[0]);
	return copy_to_user(buf, records, bytes) ? -EFAULT : bytes;
}

static __poll_t accel_poll(struct file *file, poll_table *wait)
{
	__poll_t result;

	poll_wait(file, &readers, wait);
	mutex_lock(&lock);
	result = !available() ? EPOLLERR | EPOLLHUP :
		 stream.nr ? EPOLLIN | EPOLLRDNORM : 0;
	mutex_unlock(&lock);
	return result;
}

static const struct file_operations accel_ops = {
	.owner = THIS_MODULE,
	.open = accel_open,
	.release = accel_close,
	.read = accel_read,
	.poll = accel_poll,
};

static ssize_t list_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
	bool ok;

	mutex_lock(&lock);
	ok = available() && device_is_registered(producer);
	mutex_unlock(&lock);
	if (!ok)
		return -ENODEV;
	return simple_read_from_buffer(buf, count, pos, c4_names, sizeof(c4_names));
}

static const struct file_operations list_ops = {
	.owner = THIS_MODULE,
	.read = list_read,
};

static struct miscdevice sensorlist = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "sensorlist",
	.fops = &list_ops,
};

static ssize_t accactive_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", C4_DIVISOR);
}

static ssize_t accactive_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	s64 on;
	int err = 0;

	if (c4_parse(buf, count, &on, 1) || (on != 0 && on != 1))
		return -EINVAL;
	mutex_lock(&lock);
	if (!available()) {
		err = -ENODEV;
	} else if (stream.enabled != !!on) {
		if (on)
			stream.enabled = true;
		else
			c4_disable(&stream);
		schedule_locked(0);
	}
	mutex_unlock(&lock);
	return err ? err : (ssize_t)count;
}
static DEVICE_ATTR_RW(accactive);

static ssize_t accdelay_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	s64 period;
	int err;

	if (c4_parse(buf, count, &period, 1))
		return -EINVAL;
	mutex_lock(&lock);
	err = available() ? c4_period(&stream, period) : -ENODEV;
	if (!err)
		schedule_locked(0);
	mutex_unlock(&lock);
	return err ? err : (ssize_t)count;
}
static DEVICE_ATTR_WO(accdelay);

static ssize_t accbatch_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	int err;

	mutex_lock(&lock);
	err = available() ? c4_batch(&stream, buf, count) : -ENODEV;
	if (!err)
		schedule_locked(0);
	mutex_unlock(&lock);
	return err ? err : (ssize_t)count;
}
static DEVICE_ATTR_WO(accbatch);

static ssize_t accflush_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	s64 handle;
	int err;

	if (c4_parse(buf, count, &handle, 1) || handle)
		return -EINVAL;
	mutex_lock(&lock);
	err = available() ? c4_flush(&stream, ktime_get_boottime_ns()) : -ENODEV;
	if (!err)
		wake_up_interruptible(&readers);
	mutex_unlock(&lock);
	return err ? err : (ssize_t)count;
}
static DEVICE_ATTR_WO(accflush);

static struct attribute *accel_attrs[] = {
	&dev_attr_accactive.attr,
	&dev_attr_accdelay.attr,
	&dev_attr_accbatch.attr,
	&dev_attr_accflush.attr,
	NULL,
};
ATTRIBUTE_GROUPS(accel);

static int publish(void)
{
	struct device *dev;
	int err;

	sensor_class = class_create("sensor");
	if (IS_ERR(sensor_class))
		return PTR_ERR(sensor_class);
	err = alloc_chrdev_region(&accel_devt, 0, 1, C4_NAME);
	if (err)
		goto destroy_class;
	cdev_init(&accel_cdev, &accel_ops);
	accel_cdev.owner = THIS_MODULE;
	err = cdev_add(&accel_cdev, accel_devt, 1);
	if (err)
		goto free_devt;
	dev = device_create_with_groups(sensor_class, NULL, accel_devt, NULL,
					accel_groups, C4_NAME);
	if (IS_ERR(dev)) {
		err = PTR_ERR(dev);
		goto del_cdev;
	}
	err = misc_register(&sensorlist);
	if (!err)
		return 0;
	device_destroy(sensor_class, accel_devt);
del_cdev:
	cdev_del(&accel_cdev);
free_devt:
	unregister_chrdev_region(accel_devt, 1);
destroy_class:
	class_destroy(sensor_class);
	return err;
}

static void unpublish(void)
{
	misc_deregister(&sensorlist);
	device_destroy(sensor_class, accel_devt);
	cdev_del(&accel_cdev);
	unregister_chrdev_region(accel_devt, 1);
	class_destroy(sensor_class);
}

static void bind_work(struct work_struct *work)
{
	int raw[3], micro, err;

	if (READ_ONCE(stopping))
		return;
	attempts++;
	err = acquire_producer();
	if (!err) {
		err = get_sample(raw, &micro);
		if (!err && micro != 9580 && micro != 19160 &&
		    micro != 38320 && micro != 76641)
			err = -ERANGE;
		if (err)
			release_producer();
	}
	if (err) {
		if (attempts < C4_RETRIES && !READ_ONCE(stopping))
			queue_delayed_work(system_freezable_wq, &binding,
					   msecs_to_jiffies(250));
		else
			pr_info("no usable C4 IIO provider, no devices registered (%d)\n", err);
		return;
	}
	err = publish();
	if (err) {
		release_producer();
		pr_warn("sensor class registration failed (%d)\n", err);
		return;
	}
	mutex_lock(&lock);
	ready = true;
	mutex_unlock(&lock);
	pr_info("MSA311 IIO validated, MTK sensor interface ready, C4 display axes\n");
}

static int __init c4_init(void)
{
	if (!of_device_is_compatible(of_root, "keenplus,c4"))
		return 0;
	c4_close_stream(&stream);
	/* Synchronous first attempt for the stock post-fs-data device setup. */
	bind_work(NULL);
	return 0;
}

static void __exit c4_exit(void)
{
	mutex_lock(&lock);
	WRITE_ONCE(stopping, true);
	c4_close_stream(&stream);
	wake_up_interruptible(&readers);
	mutex_unlock(&lock);
	cancel_delayed_work_sync(&binding);
	cancel_delayed_work_sync(&sample);
	if (ready) {
		unpublish();
		release_producer();
	}
}

module_init(c4_init);
module_exit(c4_exit);
MODULE_DESCRIPTION("Keenplus C4 MTK accelerometer ABI over MSA311 IIO");
MODULE_LICENSE("GPL");
