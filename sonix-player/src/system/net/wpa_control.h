#ifndef SONIX_WPA_CONTROL_H
#define SONIX_WPA_CONTROL_H

#include <stddef.h>

typedef enum {
	WPA_REPLIED,
	WPA_NOT_SENT,
	WPA_REPLY_LOST,
} wpa_reply_t;

enum {
	WPA_EVENT_LINK = 1u << 0,
	WPA_EVENT_SCAN_DONE = 1u << 1,
	WPA_EVENT_SCAN_FAILED = 1u << 2,
	WPA_EVENT_CLOSED = 1u << 3,
};

// A command socket belongs to a single worker. On a lost reply it is closed
// so a delayed datagram cannot become the reply to a later command.
wpa_reply_t wpa_control_request(int *fd, const char *path, const char *command, char *out, size_t size);
int wpa_control_monitor(const char *path);
unsigned wpa_control_events(int fd);
void wpa_control_close(int *fd);

#endif
