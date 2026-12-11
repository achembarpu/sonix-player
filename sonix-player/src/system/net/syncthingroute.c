#include "syncthingsetup.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <resolv.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int64_t monotonic_ms(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool ready(int fd, short events, int64_t deadline) {
	struct pollfd pending = {.fd = fd, .events = events};
	int result;
	do {
		int64_t left = deadline - monotonic_ms();
		if (left <= 0) {
			return false;
		}
		result = poll(&pending, 1, (int)left);
	} while (result < 0 && errno == EINTR);
	return result > 0 && (pending.revents & events);
}

static int connect_peer(const char *host, const char *port, int64_t deadline) {
	struct addrinfo hints = {.ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICSERV};
	struct addrinfo *addresses;
	if (getaddrinfo(host, port, &hints, &addresses) != 0) {
		return -1;
	}
	int fd = -1;
	for (const struct addrinfo *addr = addresses; addr && monotonic_ms() < deadline; addr = addr->ai_next) {
		fd = socket(addr->ai_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, addr->ai_protocol);
		if (fd < 0) {
			continue;
		}
		int error = 0;
		socklen_t size = sizeof(error);
		if (connect(fd, addr->ai_addr, addr->ai_addrlen) == 0 ||
			(errno == EINPROGRESS && ready(fd, POLLOUT, deadline) &&
			 getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && !error)) {
			break;
		}
		close(fd);
		fd = -1;
	}
	freeaddrinfo(addresses);
	return fd;
}

bool syncthing_peer_route_ready(const syncthing_peer_t *peer, bool tailnet) {
	if (tailnet) {
		return false;
	}
	// Validation has already normalized the endpoint to tcp://host:port.
	char endpoint[sizeof(peer->address)];
	memcpy(endpoint, peer->address, sizeof(endpoint));
	char *host = endpoint + sizeof("tcp://") - 1;
	char *port = strrchr(host, ':');
	if (!port) {
		return false;
	}
	*port++ = '\0';
	if (*host == '[') {
		port[-2] = '\0';
		host++;
	}
	res_init();
	int fd = connect_peer(host, port, monotonic_ms() + 2000);
	if (fd < 0) {
		return false;
	}
	close(fd);
	return true;
}
