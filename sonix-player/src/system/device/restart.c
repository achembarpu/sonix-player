#include "restart.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "usb.h"

void restart_trace(const char *action, const char *stage) {
	const char *usb = usb_vbus_present() ? "connected" : "disconnected";
	fprintf(stderr, "restart: %s: %s (USB %s)\n", action, stage, usb);
#ifndef HOST_BUILD
	int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		dprintf(fd, "<5>sonix: %s: %s (USB %s)\n", action, stage, usb);
		close(fd);
	}
	// This file is bounded to one stage. The message on the serial console
	// preserves the sequence if init stops during shutdown.
	fd = open("/usr/data/.sonix-last-restart", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd >= 0) {
		dprintf(fd, "%s: %s (USB %s)\n", action, stage, usb);
		fsync(fd);
		close(fd);
	}
#endif
}

bool restart_request(const char *action) {
	restart_trace(action, "requesting init restart");
#ifndef HOST_BUILD
	if (system("/sbin/reboot") == 0) {
		return true;
	}
	restart_trace(action, "init restart request failed");
#endif
	return false;
}
