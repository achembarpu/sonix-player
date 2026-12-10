#include "syncthingsetup.h"
#include "tailscale.h"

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

static bool exchange_bytes(int fd, unsigned char *bytes, size_t count, bool write, int64_t deadline) {
	while (count && ready(fd, write ? POLLOUT : POLLIN, deadline)) {
		ssize_t used = write ? send(fd, bytes, count, MSG_NOSIGNAL) : recv(fd, bytes, count, 0);
		if (used < 0 && (errno == EINTR || errno == EAGAIN)) {
			continue;
		}
		if (used <= 0) {
			return false;
		}
		bytes += used;
		count -= (size_t)used;
	}
	return count == 0;
}

static bool socks_connect(int fd, const char *host, unsigned port, int64_t deadline) {
	unsigned char greeting[] = {5, 1, 0};
	unsigned char response[4];
	if (!exchange_bytes(fd, greeting, sizeof(greeting), true, deadline) ||
		!exchange_bytes(fd, response, 2, false, deadline) || response[0] != 5 || response[1] != 0) {
		return false;
	}
	unsigned char request[4 + 1 + 255 + 2] = {5, 1, 0};
	size_t len = 4;
	if (inet_pton(AF_INET, host, request + len) == 1) {
		request[3] = 1;
		len += 4;
	} else if (inet_pton(AF_INET6, host, request + len) == 1) {
		request[3] = 4;
		len += 16;
	} else {
		size_t host_len = strlen(host);
		if (host_len > 255) {
			return false;
		}
		request[3] = 3;
		request[len++] = (unsigned char)host_len;
		memcpy(request + len, host, host_len);
		len += host_len;
	}
	request[len++] = (unsigned char)(port >> 8);
	request[len++] = (unsigned char)port;
	return exchange_bytes(fd, request, len, true, deadline) &&
		   exchange_bytes(fd, response, sizeof(response), false, deadline) &&
		   response[0] == 5 && response[1] == 0 && response[2] == 0 &&
		   (response[3] == 1 || response[3] == 3 || response[3] == 4);
}

bool syncthing_peer_route_ready(const syncthing_peer_t *peer, bool tailnet) {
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
	if (!tailnet) {
		// The R1's glibc caches resolver configuration across DHCP changes.
		res_init();
	}
	int64_t deadline = monotonic_ms() + 2000;
	int fd = tailnet ? connect_peer("127.0.0.1", TAILSCALE_LOOPBACK_SOCKS_PORT, deadline)
					 : connect_peer(host, port, deadline);
	if (fd < 0) {
		return false;
	}
	// The TCP check does not authenticate a peer. Syncthing still verifies
	// the paired device's TLS certificate before exchanging any data.
	bool connected = !tailnet || socks_connect(fd, host, (unsigned)strtoul(port, NULL, 10), deadline);
	close(fd);
	return connected;
}
