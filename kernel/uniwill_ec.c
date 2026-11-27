// SPDX-License-Identifier: GPL-2.0-only
/*
 * uniwill_ec - EC access driver for MECHREVO GM6BG0Q (Uniwill/TongFang)
 *
 * Two jobs:
 *   1. hwmon: expose EC fan speeds and CPU/GPU temperatures so desktop
 *      panels (Vitals etc.) can show them. Unchanged behaviour.
 *   2. /dev/uniwill-ec: single-byte EC read/write for the control service.
 *      Reads use ECRR, writes use ECRW, i.e. exactly the firmware paths the
 *      Windows control center uses, with the firmware's own AML mutex held.
 *
 * EC map (see handoff doc 09/10):
 *   0x043E  CPU temperature   (deg C)
 *   0x044F  GPU temperature   (deg C)
 *   0x0464:0x0465  main fan RPM, big endian
 *   0x046C:0x046D  secondary fan RPM, big endian
 */

#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/hwmon.h>
#include <linux/hwmon-sysfs.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define DRVNAME		"uniwill_ec"

#define EC_CPU_TEMP	0x043E
#define EC_GPU_TEMP	0x044F
#define EC_FAN1_RPM_H	0x0464
#define EC_FAN1_RPM_L	0x0465
#define EC_FAN2_RPM_H	0x046C
#define EC_FAN2_RPM_L	0x046D
#define EC_OSD_CODE	0x007C	/* transient copy of the last OSD request code */

/* userspace ABI ------------------------------------------------------- */

/* EC RAM window exposed through \_SB.INOU.ECRR/ECRW.  Everything the vendor
 * driver and this project use lives below 0x1000; refusing anything above
 * keeps a stray ioctl from poking unrelated MMIO at 0xFED50000 + reg. */
#define EC_MAX_REG	0x0FFF

struct uec_io {
	__u16 reg;	/* in: EC register */
	__u8 val;	/* in/out: value */
	__u8 pad;
	__s32 ret;	/* out: 0 or negative errno */
};

#define UEC_IOC_READ	_IOWR('u', 0x01, struct uec_io)	/* reg -> val */
#define UEC_IOC_WRITE	_IOWR('u', 0x02, struct uec_io)	/* reg+val, readback-checked */

struct uec_osd {
	__u32 event;	/* in: ACPI event id, e.g. 0xD2 */
	__u32 value;	/* out: _WED(event) value */
};

#define UEC_IOC_WED	_IOWR('u', 0x03, struct uec_osd)

struct uec_osdv {
	__u32 seq;	/* out: increments on every OSD request */
	__u32 code;	/* out: OSD request code captured at notify time */
};

#define UEC_IOC_OSD	_IOR('u', 0x04, struct uec_osdv)

struct uniwill_ec {
	struct platform_device *dev;
	acpi_handle handle;
	acpi_handle amw0;	/* \_SB.AMW0, provider of the hotkey OSD codes */
	acpi_handle notify_slot;
	struct mutex lock;	/* serialise access to the ACPI methods */
};

static const struct dmi_system_id uniwill_ec_dmi[] = {
	{
		/* MECHREVO 蛟龙16K / Jiaolong16K, Uniwill GM6BG0Q */
		.matches = {
			DMI_MATCH(DMI_BOARD_NAME, "GM6BG0Q"),
		},
	},
	{ }
};
MODULE_DEVICE_TABLE(dmi, uniwill_ec_dmi);

/* A single ECRR/ECRW is an AML call: the ACPI EC driver bounds each byte
 * transaction, but firmware that holds the UWOL mutex blocks the call itself
 * indefinitely and there is no timeout API to interrupt it.  What we can do is
 * make the stall visible: anything slower than half a second is a firmware
 * problem, not normal behaviour. */
#define EC_SLOW_US	500000

static unsigned long long ec_time_us(void)
{
	return ktime_to_us(ktime_get());
}

/* Both helpers below expect priv->lock to be held. */
static int ec_rd_locked(struct uniwill_ec *priv, u16 reg, unsigned long long *value)
{
	union acpi_object arg = { .type = ACPI_TYPE_INTEGER };
	struct acpi_object_list args = { .count = 1, .pointer = &arg };
	unsigned long long t0 = ec_time_us();
	int ret;

	arg.integer.value = reg;

	ret = ACPI_FAILURE(acpi_evaluate_integer(priv->handle, "ECRR", &args, value))
		? -EIO : 0;
	if (ec_time_us() - t0 > EC_SLOW_US)
		dev_warn_ratelimited(&priv->dev->dev, "ECRR 0x%04X took %llu ms\n",
				     reg, (ec_time_us() - t0) / 1000);
	return ret;
}

static int ec_wr_locked(struct uniwill_ec *priv, u16 reg, u8 value)
{
	union acpi_object args_obj[2];
	struct acpi_object_list args = { .count = 2, .pointer = args_obj };
	acpi_status status;

	args_obj[0].type = ACPI_TYPE_INTEGER;
	args_obj[0].integer.value = reg;
	args_obj[1].type = ACPI_TYPE_INTEGER;
	args_obj[1].integer.value = value;

	{
		unsigned long long t0 = ec_time_us();

		status = acpi_evaluate_object(priv->handle, "ECRW", &args, NULL);
		if (ec_time_us() - t0 > EC_SLOW_US)
			dev_warn_ratelimited(&priv->dev->dev,
					     "ECRW 0x%04X took %llu ms\n", reg,
					     (ec_time_us() - t0) / 1000);
	}
	if (status == AE_OK || status == AE_AML_NO_RETURN_VALUE)
		return 0;

	dev_dbg(&priv->dev->dev, "ECRW 0x%04X=0x%02X failed: %s\n",
		reg, value, acpi_format_exception(status));
	return -EIO;
}

/* Returns 0 and stores the raw integer on success. */
static int ec_rd(struct uniwill_ec *priv, u16 reg, unsigned long long *value)
{
	union acpi_object arg = { .type = ACPI_TYPE_INTEGER };
	struct acpi_object_list args = { .count = 1, .pointer = &arg };
	acpi_status status;
	int ret = 0;

	arg.integer.value = reg;

	mutex_lock(&priv->lock);
	status = acpi_evaluate_integer(priv->handle, "ECRR", &args, value);
	mutex_unlock(&priv->lock);

	if (ACPI_FAILURE(status)) {
		dev_dbg(&priv->dev->dev, "ECRR 0x%04X failed: %s\n",
			reg, acpi_format_exception(status));
		ret = -EIO;
	}

	return ret;
}

static struct uniwill_ec *ec;	/* single instance */

/* The firmware raises Notify(AMW0, 0xD2) for every hotkey and keeps the code in
 * ACPI SAC1, which stays valid forever; the fresh copy is EC 0x07C, cleared
 * about 20 ms after the request.  Userspace cannot read it in time and must
 * not act on a stale SAC1, so capture it here, at notify time. */
static struct {
	u32 seq;
	u32 code;
} osd;

static void uniwill_ec_notify(acpi_handle handle, u32 event, void *context)
{
	struct uniwill_ec *priv = context;
	u8 code = 0;

	(void)handle;
	if (event != 0xD2 || !priv)
		return;

	/* OSDF lives in the ACPI EC's first 256 bytes (accessed through the
	 * 0x62/0x66 ports), which is a different window than ECRR's
	 * 0xFED50000 mapping.  ec_read() is the EC driver's own accessor and
	 * only does a port transaction, so it is safe from the notify path. */
	{
		int r = ec_read(EC_OSD_CODE, &code);

		dev_dbg(&priv->dev->dev, "notify event=0x%X ec_read=%d code=0x%X\n",
			 event, r, code);
		if (r < 0 || !code)
			return;
	}

	WRITE_ONCE(osd.code, code);
	smp_wmb();
	WRITE_ONCE(osd.seq, osd.seq + 1);
}

static int ec_write_verified(struct uniwill_ec *priv, u16 reg, u8 value)
{
	unsigned long long back;
	int ret;

	if (reg > EC_MAX_REG)
		return -EINVAL;

	/* 0x783/0x784 are the PL1/PL2 override the vendor console uses for its
	 * TGP slider.  The EC applies them to 0x46A/0x46B immediately, so a
	 * wrong value is a thermal hazard, not a cosmetic one: nothing in this
	 * project may write them, and the refusal happens here rather than in
	 * every caller. */
	if (reg == 0x0783 || reg == 0x0784)
		return -EPERM;

	/* write and readback in one lock section.  This serialises *our* access
	 * only: each ECRR/ECRW call takes the firmware's own AML mutex (UWOL)
	 * separately, so the EC/firmware may still change the byte in between.
	 * A mismatch therefore means "not equal right after the write", not
	 * "the firmware interfered". */
	mutex_lock(&priv->lock);
	ret = ec_wr_locked(priv, reg, value);
	if (!ret)
		ret = ec_rd_locked(priv, reg, &back);
	mutex_unlock(&priv->lock);
	if (ret)
		return ret;

	if ((back & 0xFF) != value) {
		dev_dbg(&priv->dev->dev,
			"ECRW 0x%04X write %02X readback %02X\n",
			reg, value, (u8)back);
		return -EIO;
	}

	return 0;
}

/* _WED(0xD2) returns SAC1, which the firmware sets to the OSD request code of
 * the last hotkey (176 = mode switch, 59..63 = keyboard backlight, ...).
 * Read-only evaluation: no EC access, no side effects. */
/* EC RAM byte through the mapped window: no AML, safe from a notify handler */
static int ec_osd(struct uniwill_ec *priv, u32 *seq, u32 *code)
{
	(void)priv;

	/* code first, then the sequence number: a reader that sees the new seq
	 * must already see the matching code */
	*code = READ_ONCE(osd.code);
	smp_rmb();
	*seq = READ_ONCE(osd.seq);
	return 0;
}

static int ec_wed(struct uniwill_ec *priv, u32 event, u32 *out)
{
	union acpi_object arg = { .type = ACPI_TYPE_INTEGER };
	struct acpi_object_list args = { .count = 1, .pointer = &arg };
	unsigned long long value;
	acpi_status status;

	if (!priv->amw0)
		return -ENODEV;

	arg.integer.value = event;

	mutex_lock(&priv->lock);
	status = acpi_evaluate_integer(priv->amw0, "_WED", &args, &value);
	mutex_unlock(&priv->lock);

	if (ACPI_FAILURE(status))
		return -EIO;

	*out = (u32)value;
	return 0;
}

static int uec_open(struct inode *inode, struct file *file)
{
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	return 0;
}

static long uec_unlocked_ioctl(struct file *file, unsigned int cmd,
			       unsigned long arg)
{
	struct uec_io io;
	unsigned long long value;
	int ret;

	if (!ec)
		return -ENODEV;

	if (copy_from_user(&io, (void __user *)arg, sizeof(io)))
		return -EFAULT;

	switch (cmd) {
	case UEC_IOC_READ:
		if (io.reg > EC_MAX_REG)
			return -EINVAL;
		ret = ec_rd(ec, io.reg, &value);
		if (ret)
			return ret;
		io.val = value & 0xFF;
		break;
	case UEC_IOC_WRITE:
		ret = ec_write_verified(ec, io.reg, io.val);
		if (ret)
			return ret;
		break;
	case UEC_IOC_OSD: {
		struct uec_osdv v;
		u32 seq, code;

		ret = ec_osd(ec, &seq, &code);
		if (ret)
			return ret;
		v.seq = seq;
		v.code = code;
		if (copy_to_user((void __user *)arg, &v, sizeof(v)))
			return -EFAULT;
		return 0;
	}
	case UEC_IOC_WED: {
		struct uec_osd osd;
		u32 value;

		if (copy_from_user(&osd, (void __user *)arg, sizeof(osd)))
			return -EFAULT;
		ret = ec_wed(ec, osd.event, &value);
		if (ret)
			return ret;
		osd.value = value;
		if (copy_to_user((void __user *)arg, &osd, sizeof(osd)))
			return -EFAULT;
		return 0;
	}
	default:
		return -ENOTTY;
	}

	io.ret = 0;
	if (copy_to_user((void __user *)arg, &io, sizeof(io)))
		return -EFAULT;

	return 0;
}

static const struct file_operations uec_fops = {
	.owner		= THIS_MODULE,
	.open		= uec_open,
	.unlocked_ioctl	= uec_unlocked_ioctl,
};

static bool uec_registered;

static struct miscdevice uec_miscdev = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "uniwill-ec",
	.fops	= &uec_fops,
	.mode	= 0600,
};

/* hwmon --------------------------------------------------------------- */

static int ec_read_fan(struct uniwill_ec *priv, int channel, long *val)
{
	unsigned long long hi, lo;
	int ret;

	/* both bytes in one lock section: the EC could otherwise roll the RPM
	 * counter between the two reads */
	mutex_lock(&priv->lock);
	ret = ec_rd_locked(priv, channel == 0 ? EC_FAN1_RPM_H : EC_FAN2_RPM_H, &hi);
	if (!ret)
		ret = ec_rd_locked(priv, channel == 0 ? EC_FAN1_RPM_L : EC_FAN2_RPM_L, &lo);
	mutex_unlock(&priv->lock);
	if (ret)
		return ret;

	*val = ((hi & 0xFF) << 8) | (lo & 0xFF);
	return 0;
}

static int ec_read_temp(struct uniwill_ec *priv, int channel, long *val)
{
	unsigned long long raw;
	int ret;

	ret = ec_rd(priv, channel == 0 ? EC_CPU_TEMP : EC_GPU_TEMP, &raw);
	if (ret)
		return ret;

	*val = (raw & 0xFF) * 1000;	/* millidegrees C */
	return 0;
}

static ssize_t fan_input_show(struct device *dev, struct device_attribute *attr,
			      char *buf, int channel)
{
	long val;
	int ret = ec_read_fan(ec, channel, &val);

	if (ret)
		return ret;
	return sysfs_emit(buf, "%ld\n", val);
}

static ssize_t fan1_input_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	return fan_input_show(dev, attr, buf, 0);
}

static ssize_t fan2_input_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	return fan_input_show(dev, attr, buf, 1);
}

static ssize_t temp_input_show(struct device *dev, struct device_attribute *attr,
			       char *buf, int channel)
{
	long val;
	int ret = ec_read_temp(ec, channel, &val);

	if (ret)
		return ret;
	return sysfs_emit(buf, "%ld\n", val);
}

static ssize_t temp1_input_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	return temp_input_show(dev, attr, buf, 0);
}

static ssize_t temp2_input_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	return temp_input_show(dev, attr, buf, 1);
}

static DEVICE_ATTR_RO(fan1_input);
static DEVICE_ATTR_RO(fan2_input);
static DEVICE_ATTR_RO(temp1_input);
static DEVICE_ATTR_RO(temp2_input);

static struct attribute *uniwill_ec_attrs[] = {
	&dev_attr_fan1_input.attr,
	&dev_attr_fan2_input.attr,
	&dev_attr_temp1_input.attr,
	&dev_attr_temp2_input.attr,
	NULL,
};

static const struct attribute_group uniwill_ec_group = {
	.attrs = uniwill_ec_attrs,
};

static const struct attribute_group *uniwill_ec_groups[] = {
	&uniwill_ec_group,
	NULL,
};

static int uniwill_ec_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device *hwmon;
	unsigned long long probe;
	int ret;

	ec = devm_kzalloc(dev, sizeof(*ec), GFP_KERNEL);
	if (!ec)
		return -ENOMEM;
	ec->dev = pdev;
	mutex_init(&ec->lock);

	if (ACPI_FAILURE(acpi_get_handle(NULL, "\\_SB.INOU", &ec->handle))) {
		dev_err(dev, "\\_SB.INOU not found\n");
		ec = NULL;
		return -ENODEV;
	}

	if (ACPI_FAILURE(acpi_get_handle(NULL, "\\_SB.AMW0", &ec->amw0)))
		ec->amw0 = NULL;

	/* Sanity check: if the EC does not answer, do not register anything. */
	ret = ec_rd(ec, EC_FAN1_RPM_H, &probe);
	if (ret) {
		dev_err(dev, "ECRR sanity read failed: %d\n", ret);
		ec = NULL;
		return ret;
	}

	hwmon = devm_hwmon_device_register_with_groups(dev, DRVNAME, ec,
						       uniwill_ec_groups);
	if (IS_ERR(hwmon)) {
		dev_err(dev, "hwmon register failed: %ld\n", PTR_ERR(hwmon));
		ec = NULL;
		return PTR_ERR(hwmon);
	}

	ret = misc_register(&uec_miscdev);
	if (ret) {
		dev_err(dev, "misc_register failed: %d\n", ret);
		ec = NULL;
		return ret;
	}
	uec_registered = true;

	/* Installed last on purpose: the handler is not devres-managed, so a
	 * failure above would otherwise leave it pointing at freed priv data
	 * and the next Notify(AMW0, 0xD2) would oops. */
	if (ec->amw0 &&
	    ACPI_SUCCESS(acpi_install_notify_handler(ec->amw0, ACPI_DEVICE_NOTIFY,
						     uniwill_ec_notify, ec)))
		ec->notify_slot = ec->amw0;
	else
		dev_warn(dev, "hotkey notify handler not installed\n");

	dev_info(dev, "hwmon + /dev/%s ready (ECRR/ECRW)\n", uec_miscdev.name);
	return 0;
}

static void uniwill_ec_remove(struct platform_device *pdev)
{
	/* devres frees priv and hwmon after this returns, so drop the global
	 * pointer first: the misc device must never outlive the private data. */
	if (uec_registered) {
		misc_deregister(&uec_miscdev);
		uec_registered = false;
	}
	if (ec && ec->notify_slot)
		acpi_remove_notify_handler(ec->notify_slot, ACPI_DEVICE_NOTIFY,
					   uniwill_ec_notify);
	ec = NULL;
}

static struct platform_driver uniwill_ec_driver = {
	.probe = uniwill_ec_probe,
	.remove = uniwill_ec_remove,
	.driver = {
		.name = DRVNAME,
	},
};

static struct platform_device *uniwill_ec_pdev;

static int __init uniwill_ec_init(void)
{
	int ret;

	if (!dmi_check_system(uniwill_ec_dmi))
		return -ENODEV;

	uniwill_ec_pdev = platform_device_register_simple(DRVNAME, -1, NULL, 0);
	if (IS_ERR(uniwill_ec_pdev))
		return PTR_ERR(uniwill_ec_pdev);

	ret = platform_driver_register(&uniwill_ec_driver);
	if (ret) {
		platform_device_unregister(uniwill_ec_pdev);
		return ret;
	}

	return 0;
}

static void __exit uniwill_ec_exit(void)
{
	if (uec_registered) {
		misc_deregister(&uec_miscdev);
		uec_registered = false;
	}
	if (ec && ec->notify_slot)
		acpi_remove_notify_handler(ec->notify_slot, ACPI_DEVICE_NOTIFY,
					   uniwill_ec_notify);
	ec = NULL;
	platform_driver_unregister(&uniwill_ec_driver);
	platform_device_unregister(uniwill_ec_pdev);
}

module_init(uniwill_ec_init);
module_exit(uniwill_ec_exit);

MODULE_AUTHOR("AzureHalcyon");
MODULE_DESCRIPTION("EC read/write + fan/temperature sensors for Uniwill GM6BG0Q");
MODULE_VERSION("1.1");
MODULE_LICENSE("GPL");
