#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/net/http.h"
#include "src/system/net/syncthing.h"
#include "src/system/net/tailscale.h"

static atomic_bool wifi = true, card = true, tailnet = true, tailnet_online = true;
static atomic_bool connected;
static atomic_bool route_ready = true;
static atomic_uint route_probes;
static atomic_bool emit_item;
static atomic_uint download_bytes;
static atomic_uint pending, scans, event_id, progress_calls, event_waiters;
static _Atomic(void (*)(bool)) scan_done;

#define RECEIPT FIXTURE_CARD "/Syncthing Music/_sonix_playlists/sync-receipt.json"

bool http_request(const char *url, const http_req_t *req, char **out, size_t *len, size_t limit, int timeout, int *status) {
	(void)len;
	(void)limit;
	(void)timeout;
	(void)status;
	assert(req->no_redirect && strstr(req->extra_headers, "X-API-Key: "));
	if (strstr(url, "/rest/events?since=")) {
		unsigned since = strtoul(strstr(url, "since=") + 6, NULL, 10);
		int sockets[2];
		assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
		assert(req->watch_fd);
		bool current = req->watch_fd(sockets[0], req->watch_context);
		if (current) {
			atomic_fetch_add(&event_waiters, 1);
		}
		struct pollfd wait = {.fd = sockets[0], .events = POLLIN};
		for (int i = 0; current && since == event_id && i < 80; i++) {
			if (poll(&wait, 1, 5) != 0) {
				current = false;
			}
		}
		req->watch_fd(-1, req->watch_context);
		close(sockets[0]);
		close(sockets[1]);
		if (!current) {
			return false;
		}
		char body[256] = "[]";
		unsigned id = event_id;
		if (id != since) {
			if (atomic_exchange(&emit_item, false)) {
				snprintf(body, sizeof(body), "[{\"id\":%u,\"type\":\"ItemFinished\","
						 "\"data\":{\"folder\":\"fixture\",\"item\":\"Album/song.flac\"}}]", id);
			} else if (download_bytes) {
				snprintf(body, sizeof(body), "[{\"id\":%u,\"type\":\"DownloadProgress\","
						 "\"data\":{\"fixture\":{\"Album/song.flac\":{\"bytesDone\":%u}}}}]",
						 id, atomic_load(&download_bytes));
			} else {
				snprintf(body, sizeof(body), "[{\"id\":%u,\"type\":\"StateChanged\"}]", id);
			}
		}
		*out = strdup(body);
		return true;
	}
	if (strstr(url, "system/connections")) {
		atomic_fetch_add(&progress_calls, 1);
		*out = strdup(connected ?
			"{\"connections\":{\"BAAAAAA-AAAAAA7-AAAAAAA-AAAAAAA-AAAAAAA-AAAAAAA-AAAAAAA-AAAAAAA\":{\"connected\":true}}}" : "{}");
		return true;
	}
	assert(strstr(url, "db/status?folder=fixture"));
	*out = strdup(pending ? "{\"state\":\"syncing\",\"needTotalItems\":1,\"pullErrors\":0}"
						  : "{\"state\":\"idle\",\"needTotalItems\":0,\"pullErrors\":0}");
	return true;
}

static void await_status(syncthing_status_t expected) {
	const struct timespec delay = {.tv_nsec = 5000000};
	for (int i = 0; i < 500 && syncthing_status() != expected; i++) {
		nanosleep(&delay, NULL);
	}
	syncthing_status_t actual = syncthing_status();
	if (actual != expected) {
		fprintf(stderr, "expected Syncthing status %d, got %d\n", expected, actual);
	}
	assert(actual == expected);
}

static void signal_progress(void) { atomic_fetch_add(&event_id, 1); }

bool library_refresh_after_sync(const char *root, const char *subtree, void (*finished)(bool)) {
	assert(!strcmp(root, FIXTURE_CARD));
	if (scans == 1) {
		assert(subtree && strcmp(subtree, FIXTURE_CARD "/Syncthing Music/Album") == 0);
	} else {
		assert(!subtree);
	}
	assert(!scan_done);
	scan_done = finished;
	scans++;
	return true;
}

static void receipt(char digit, char audio) {
	char generation[33], revision[65];
	memset(generation, digit, 32);
	generation[32] = '\0';
	memset(revision, audio, 64);
	revision[64] = '\0';
	FILE *file = fopen(RECEIPT, "w");
	assert(file);
	fprintf(file, "{\"generation\":\"%s\",\"audio\":\"%s\"}\n", generation, revision);
	assert(fclose(file) == 0);
}

bool storage_sd_ready(void) { return card; }
bool storage_sd_writable(void) { return card; }
const char *storage_sd_root(void) { return FIXTURE_CARD; }
bool wifi_get_enabled(void) { return wifi; }
bool wifi_interface_address(char *addr, size_t size) {
	(void)addr;
	(void)size;
	return wifi;
}
bool tailscale_enabled(void) { return tailnet; }
bool syncthing_peer_route_ready(const syncthing_peer_t *peer, bool tailnet_route) {
	assert(!strncmp(peer->address, "tcp://", 6));
	assert(tailnet_route == (strstr(peer->address, ".ts.net") || strstr(peer->address, "100.64.") ||
							strstr(peer->address, "[fd7a:")));
	atomic_fetch_add(&route_probes, 1);
	return route_ready;
}

void tailscale_get_status(tailscale_status_t *out) {
	*out = (tailscale_status_t){.state = tailnet_online ? TAILSCALE_CONNECTED : TAILSCALE_STARTING};
}

static int started(const char *mode) {
	const struct timespec delay = {.tv_nsec = 10000000};
	for (int i = 0; i < 400; i++) {
		FILE *ready = fopen(FIXTURE_HOME "/running", "r");
		if (ready) {
			int pid;
			char actual[96];
			int fields = fscanf(ready, "%d %95s", &pid, actual);
			fclose(ready);
			if (fields == 2) {
				assert(unlink(FIXTURE_HOME "/running") == 0);
				assert(pid > 0 && strcmp(mode, actual) == 0);
				return pid;
			}
		}
		syncthing_poll();
		nanosleep(&delay, NULL);
	}
	assert(false);
}

static void check_stopped(int pid) { assert(kill(pid, 0) < 0 && errno == ESRCH); }

static void set_swap_free(unsigned kib) {
	FILE *file = fopen(SYNCTHING_MEMINFO, "w");
	assert(file);
	fprintf(file, "SwapTotal: 24572 kB\nSwapFree: %u kB\n", kib);
	assert(fclose(file) == 0);
}

static void save_peer(syncthing_peer_t *peer, const char *address) {
	snprintf(peer->address, sizeof(peer->address), "%s", address);
	assert(syncthing_setup_request(SYNCTHING_SAVE_PEER, peer));
	syncthing_poll();
	assert(syncthing_setup_result(NULL) == SYNCTHING_SETUP_DONE);
}

int main(int argc, char **argv) {
	assert(argc == 3);
	assert(config_init(argv[2]) == false);
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_INSTALL);
	assert(rename(argv[1], FIXTURE_HOME "/syncthing") == 0);
	assert(syncthing_package_installed());
	assert(chmod(FIXTURE_HOME "/syncthing", 0777) == 0);
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_INSTALL);
	assert(chmod(FIXTURE_HOME "/syncthing", 0700) == 0);

	assert(syncthing_setup_request(SYNCTHING_READ_IDENTITY, NULL));
	syncthing_poll();
	char id[SYNCTHING_ID_SIZE];
	assert(syncthing_setup_result(id) == SYNCTHING_SETUP_DONE);
	assert(strlen(id) == SYNCTHING_ID_SIZE - 1);
	assert(syncthing_status() == SYNCTHING_PAIR);
	struct stat key;
	assert(stat(FIXTURE_HOME "/key.pem", &key) == 0 && (key.st_mode & 0777) == 0600);
	assert(access(FIXTURE_CARD "/key.pem", F_OK) == -1);

	syncthing_peer_t peer = {
		.id = "BAAAAAA-AAAAAA7-AAAAAAA-AAAAAAA-AAAAAAA-AAAAAAA-AAAAAAA-AAAAAAA",
		.folder = "fixture",
	};
	save_peer(&peer, "nas.local");
	int direct = started("direct");
	assert(syncthing_status() == SYNCTHING_RUNNING);
	syncthing_peer_t config;
	assert(syncthing_peer_read(&config) && !strcmp(config.address, "tcp://nas.local:22000"));

	wifi = false;
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_WIFI);
	check_stopped(direct);
	wifi = true;
	syncthing_poll();
	direct = started("direct");

	tailnet = false;
	save_peer(&peer, "nas.fixture.ts.net:22001");
	assert(syncthing_status() == SYNCTHING_TAILNET);
	check_stopped(direct);
	tailnet = true;
	route_ready = false;
	int ignore_term = open(FIXTURE_HOME "/ignore-term", O_CREAT | O_WRONLY, 0600);
	assert(ignore_term >= 0 && close(ignore_term) == 0);
	syncthing_poll();
	unsigned probes = route_probes;
	syncthing_sync_now();
	for (int i = 0; i < 250 && route_probes == probes; i++) {
		struct timespec delay = {.tv_nsec = 5000000};
		nanosleep(&delay, NULL);
	}
	assert(route_probes > probes && access(FIXTURE_HOME "/running", F_OK) < 0);
	route_ready = true;
	syncthing_sync_now();
	int proxy = started("socks5://" TAILSCALE_LOOPBACK_SOCKS);
	set_swap_free(15000);
	assert(!syncthing_yield_for_tailscale());
	assert(kill(proxy, 0) == 0);
	set_swap_free(4000);
	assert(syncthing_yield_for_tailscale());
	check_stopped(proxy);
	assert(unlink(FIXTURE_HOME "/ignore-term") == 0);
	assert(syncthing_status() == SYNCTHING_TAILNET);
	syncthing_set_foreground_busy(true);
	set_swap_free(15000);
	syncthing_sync_now();
	syncthing_poll();
	assert(access(FIXTURE_HOME "/running", F_OK) < 0);
	syncthing_set_foreground_busy(false);
	proxy = started("socks5://" TAILSCALE_LOOPBACK_SOCKS);
	tailnet_online = false;
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_TAILNET);
	assert(kill(proxy, 0) == 0);
	tailnet_online = true;
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_RUNNING);

	save_peer(&peer, "100.64.0.8");
	check_stopped(proxy);
	proxy = started("socks5://" TAILSCALE_LOOPBACK_SOCKS);
	assert(mkdir(FIXTURE_CARD "/Syncthing Music/_sonix_playlists", 0700) == 0);
	receipt('1', 'a');
	save_peer(&peer, "[fd7a:115c:a1e0::8]");
	check_stopped(proxy);
	proxy = started("socks5://" TAILSCALE_LOOPBACK_SOCKS);
	syncthing_sync_now();
	assert(kill(proxy, 0) == 0); // Keep the receiver through a redundant request.
	connected = true;
	signal_progress();
	await_status(SYNCTHING_CONNECTED);
	assert(!scans && !syncthing_last_sync());
	receipt('2', 'a');
	pending = 1;
	signal_progress();
	await_status(SYNCTHING_SYNCING);
	assert(!scans);
	pending = 0;
	signal_progress();
	await_status(SYNCTHING_INDEXING);
	assert(scans == 1);
	atomic_exchange(&scan_done, NULL)(true);
	signal_progress();
	await_status(SYNCTHING_CURRENT);
	assert(syncthing_last_sync());
	receipt('3', 'a');
	signal_progress();
	await_status(SYNCTHING_SYNCING);
	await_status(SYNCTHING_CURRENT);
	assert(scans == 1);
	const struct timespec delay = {.tv_nsec = 5000000};
	unsigned waits = event_waiters;
	for (int i = 0; i < 300 && event_waiters == waits; i++) {
		nanosleep(&delay, NULL);
	}
	assert(event_waiters > waits);
	unsigned calls = progress_calls;
	for (int i = 0; i < 10; i++) {
		syncthing_poll();
	}
	assert(progress_calls == calls);
	assert(mkdir(FIXTURE_CARD "/Syncthing Music/Album", 0700) == 0);
	receipt('4', 'b');
	emit_item = true;
	signal_progress();
	await_status(SYNCTHING_INDEXING);
	assert(scans == 2);
	atomic_exchange(&scan_done, NULL)(false);
	signal_progress();
	await_status(SYNCTHING_SYNC_ERROR);
	assert(scans == 2);
	receipt('5', 'c');
	// A skipped event must invalidate the accumulated scope.
	emit_item = true;
	atomic_fetch_add(&event_id, 2);
	await_status(SYNCTHING_INDEXING);
	assert(scans == 3);
	atomic_exchange(&scan_done, NULL)(true);
	signal_progress();
	await_status(SYNCTHING_CURRENT);
	pending = 1;
	signal_progress();
	await_status(SYNCTHING_SYNCING);
	syncthing_screen_changed(false);
	sleep(4);
	download_bytes = 32768;
	signal_progress();
	sleep(5);
	syncthing_poll();
	assert(syncthing_transfer_active() && kill(proxy, 0) == 0);
	signal_progress(); // A repeated snapshot is not progress.
	sleep(4);
	syncthing_poll();
	assert(!syncthing_transfer_active());
	check_stopped(proxy);
	syncthing_poll();
	assert(access(FIXTURE_HOME "/running", F_OK) < 0);
	syncthing_screen_changed(true);
	set_swap_free(4000);
	syncthing_sync_now();
	syncthing_poll();
	assert(access(FIXTURE_HOME "/running", F_OK) < 0);
	set_swap_free(15000);
	connected = false;
	download_bytes = 0;
	syncthing_sync_now();
	proxy = started("socks5://" TAILSCALE_LOOPBACK_SOCKS);
	sleep(9); // A cold receiver gets a longer window than a stalled transfer.
	syncthing_poll();
	assert(syncthing_transfer_active() && kill(proxy, 0) == 0);
	card = false;
	assert(syncthing_release_card());
	check_stopped(proxy);
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_CARD);
	assert(syncthing_set_enabled(false));
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_OFF);
	syncthing_shutdown();
	return 0;
}
