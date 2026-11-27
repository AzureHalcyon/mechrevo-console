// SPDX-License-Identifier: GPL-2.0-only
/* ec.c - EC access through /dev/uniwill-ec */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "ec.h"

struct uec_io {
	uint16_t reg;
	uint8_t val;
	uint8_t pad;
	int32_t ret;
};

#define UEC_IOC_READ	_IOWR('u', 0x01, struct uec_io)
#define UEC_IOC_WRITE	_IOWR('u', 0x02, struct uec_io)
#define UEC_IOC_WED	_IOWR('u', 0x03, struct uec_osd)
#define UEC_IOC_OSD	_IOR('u', 0x04, struct uec_osdv)

struct uec_osdv {
	uint32_t seq;
	uint32_t code;
};

struct uec_osd {
	uint32_t event;
	uint32_t value;
};

static int ec_fd = -1;

int ec_open(void)
{
	if (ec_fd >= 0)
		return 0;

	ec_fd = open("/dev/uniwill-ec", O_RDWR | O_CLOEXEC);
	if (ec_fd < 0)
		return -errno;

	return 0;
}

void ec_close(void)
{
	if (ec_fd >= 0) {
		close(ec_fd);
		ec_fd = -1;
	}
}

/* The node disappears when the module is reloaded; a service that keeps
 * running must be able to recover without a restart. */
static int ec_ensure(void)
{
	if (ec_fd >= 0)
		return 0;
	ec_fd = open("/dev/uniwill-ec", O_RDWR | O_CLOEXEC);
	return ec_fd >= 0 ? 0 : -errno;
}

int ec_read(uint16_t reg, uint8_t *val)
{
	struct uec_io io = { .reg = reg };

	if (ec_ensure() < 0)
		return -ENODEV;
	if (ioctl(ec_fd, UEC_IOC_READ, &io) < 0)
		return -errno;

	*val = io.val;
	return 0;
}

/* The kernel verifies the readback and returns -EIO on mismatch. */
int ec_wed(uint32_t event, uint32_t *value)
{
	struct uec_osd {
		uint32_t event;
		uint32_t value;
	} osd = { .event = event, .value = 0 };

	if (ec_ensure() < 0)
		return -ENODEV;
	if (ioctl(ec_fd, UEC_IOC_WED, &osd) < 0) {
		if (errno == EBADF || errno == ENODEV)
			ec_close();
		return -errno;
	}

	*value = osd.value;
	return 0;
}

int ec_osd(uint32_t *seq, uint32_t *code)
{
	struct uec_osdv {
		uint32_t seq;
		uint32_t code;
	} v = { 0, 0 };

	if (ec_ensure() < 0)
		return -ENODEV;
	if (ioctl(ec_fd, UEC_IOC_OSD, &v) < 0)
		return -errno;

	*seq = v.seq;
	*code = v.code;
	return 0;
}

int ec_write(uint16_t reg, uint8_t val)
{
	struct uec_io io = { .reg = reg, .val = val };

	if (ec_ensure() < 0)
		return -ENODEV;
	if (ioctl(ec_fd, UEC_IOC_WRITE, &io) < 0) {
		if (errno == EBADF || errno == ENODEV)
			ec_close();
		return -errno;
	}

	return 0;
}
