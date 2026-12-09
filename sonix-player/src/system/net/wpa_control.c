#include "wpa_control.h"

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define REPLY_TIMEOUT_MS 500

void wpa_control_close(int *fd) {
	if (*fd >= 0) {
		close(*fd);
		*fd = -1;
	}
}

static int open_control(const char *path) {
	struct sockaddr_un local = {.sun_family = AF_UNIX};
	struct sockaddr_un remote = {.sun_family = AF_UNIX};
	size_t len = strlen(path);
	if (len >= sizeof(remote.sun_path)) {
		return -1;
	}
	memcpy(remote.sun_path, path, len + 1);

	int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) {
		return -1;
	}
	// A family-only bind asks Linux for a unique abstract address. It
	// needs no filesystem cleanup when the radio parks or Sonix exits.
	socklen_t prefix = offsetof(struct sockaddr_un, sun_path);
	if (bind(fd, (struct sockaddr *)&local, prefix) != 0 ||
		connect(fd, (struct sockaddr *)&remote, prefix + len + 1) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int64_t monotonic_ms(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int wait_for_reply(int fd, char *out, size_t size) {
	int64_t until = monotonic_ms() + REPLY_TIMEOUT_MS;
	for (;;) {
		int64_t left = until - monotonic_ms();
		if (left <= 0) {
			return -1;
		}
		struct pollfd socket = {.fd = fd, .events = POLLIN};
		int ready = poll(&socket, 1, (int)left);
		if (ready < 0 && errno == EINTR) {
			continue;
		}
		if (ready <= 0 || !(socket.revents & POLLIN)) {
			return -1;
		}
		ssize_t count = recv(fd, out, size - 1, 0);
		if (count < 0 && (errno == EINTR || errno == EAGAIN)) {
			continue;
		}
		if (count <= 0) {
			return -1;
		}
		out[count] = '\0';
		// ATTACH can see queued events on the monitor while it waits for
		// its OK. The socket used for normal commands is never attached.
		if (out[0] != '<') {
			return 0;
		}
	}
}

wpa_reply_t wpa_control_request(int *fd, const char *path, const char *command, char *out, size_t size) {
	char ignored[32];
	if (!out || size < 2) {
		out = ignored;
		size = sizeof(ignored);
	}
	out[0] = '\0';
	if (*fd < 0) {
		*fd = open_control(path);
	}
	if (*fd < 0) {
		return WPA_NOT_SENT;
	}
	size_t len = strlen(command);
	ssize_t sent;
	do {
		sent = send(*fd, command, len, 0);
	} while (sent < 0 && errno == EINTR);
	if (sent != (ssize_t)len) {
		wpa_control_close(fd);
		return WPA_NOT_SENT;
	}
	if (wait_for_reply(*fd, out, size) != 0) {
		wpa_control_close(fd);
		out[0] = '\0';
		return WPA_REPLY_LOST;
	}
	return WPA_REPLIED;
}

int wpa_control_monitor(const char *path) {
	int fd = -1;
	char reply[32];
	if (wpa_control_request(&fd, path, "ATTACH", reply, sizeof(reply)) != WPA_REPLIED ||
		strcmp(reply, "OK\n") != 0) {
		wpa_control_close(&fd);
	}
	return fd;
}

static int event_is(const char *line, const char *name) {
	size_t length = strlen(name);
	return strncmp(line, name, length) == 0 &&
		   (line[length] == ' ' || line[length] == '\n' || line[length] == '\0');
}

unsigned wpa_control_events(int fd) {
	unsigned events = 0;
	// Bound work per dispatch, even if a driver emits a storm of events.
	for (int i = 0; i < 32; i++) {
		char message[512];
		ssize_t count = recv(fd, message, sizeof(message) - 1, 0);
		if (count < 0 && errno == EINTR) {
			continue;
		}
		if (count < 0 && errno == EAGAIN) {
			break;
		}
		if (count <= 0) {
			return events | WPA_EVENT_CLOSED;
		}
		message[count] = '\0';
		const char *event = message[0] == '<' ? strchr(message, '>') : NULL;
		if (!event) {
			continue;
		}
		event++;
		if (event_is(event, "CTRL-EVENT-SCAN-RESULTS")) {
			events |= WPA_EVENT_SCAN_DONE;
		} else if (event_is(event, "CTRL-EVENT-SCAN-FAILED")) {
			events |= WPA_EVENT_SCAN_FAILED;
		} else if (event_is(event, "CTRL-EVENT-CONNECTED") || event_is(event, "CTRL-EVENT-DISCONNECTED") ||
				   event_is(event, "CTRL-EVENT-SSID-TEMP-DISABLED")) {
			events |= WPA_EVENT_LINK;
		} else if (event_is(event, "CTRL-EVENT-TERMINATING")) {
			return events | WPA_EVENT_CLOSED;
		}
	}
	return events;
}
