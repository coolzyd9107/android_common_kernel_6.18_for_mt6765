// SPDX-License-Identifier: Apache-2.0
/* C4 recovery has no labelled runtime linker. Use the standard watchdog
 * interface in the watchdogd domain without changing shared library labels.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/watchdog.h>
#include <sys/ioctl.h>
#include <unistd.h>

int main(void)
{
	int timeout = 30, interval = 10;
	const int fd = open("/dev/watchdog", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return 1;
	if (ioctl(fd, WDIOC_SETTIMEOUT, &timeout) < 0 &&
	    ioctl(fd, WDIOC_GETTIMEOUT, &timeout) < 0)
		return 2;
	if (timeout < 2)
		return 3;
	if (timeout < 30)
		interval = timeout / 2;
	for (;;) {
		int left = interval;
		ssize_t sent;

		do {
			sent = write(fd, "", 1);
		} while (sent < 0 && errno == EINTR);
		if (sent != 1)
			return 4;
		while (left)
			left = sleep(left);
	}
}
