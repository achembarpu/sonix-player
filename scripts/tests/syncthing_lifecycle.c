#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/net/http.h"
#include "src/system/net/syncthing.h"
#include "src/system/net/tailscale.h"

static bool wifi = true, card = true, tailnet = true, tailnet_online = true;
static bool connected;
static unsigned pending, scans;
static void (*scan_done)(bool);

#define RECEIPT FIXTURE_CARD "/Syncthing Music/_sonix_playlists/sync-receipt.json"

bool http_request(const char *url, const http_req_t *req, char **out, size_t *len, size_t limit, int timeout, int *status) {
	(void)len;
	(void)limit;
	(void)timeout;
	(void)status;
	assert(req->no_redirect && strstr(req->extra_headers, "X-API-Key: "));
	if (strstr(url, "system/connections")) {
		*out = strdup(connected ?
			"{\"connections\":{\"BAAAAAA-AAAAAA7-AAAAAAA-AAAAAAA-AAAAAAA-AAAAAAA-AAAAAAA-AAAAAAA\":{\"connected\":true}}}" : "{}");
		return true;
	}
	assert(strstr(url, "db/status?folder=fixture"));
	*out = strdup(pending ? "{\"state\":\"syncing\",\"needTotalItems\":1,\"pullErrors\":0}"
						  : "{\"state\":\"idle\",\"needTotalItems\":0,\"pullErrors\":0}");
	return true;
}

bool library_refresh_after_sync(const char *root, void (*finished)(bool)) {
	assert(!strcmp(root, FIXTURE_CARD));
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
void tailscale_get_status(tailscale_status_t *out) {
	*out = (tailscale_status_t){.state = tailnet_online ? TAILSCALE_CONNECTED : TAILSCALE_STARTING};
}

static int started(const char *mode) {
	const struct timespec delay = {.tv_nsec = 10000000};
	for (int i = 0; i < 250; i++) {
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
		nanosleep(&delay, NULL);
	}
	assert(false);
}

static void check_stopped(int pid) { assert(kill(pid, 0) < 0 && errno == ESRCH); }

static void save_peer(syncthing_peer_t *peer, const char *address) {
	snprintf(peer->address, sizeof(peer->address), "%s", address);
	assert(syncthing_setup_request(SYNCTHING_SAVE_PEER, peer));
	syncthing_poll();
	assert(syncthing_setup_result(NULL) == SYNCTHING_SETUP_DONE);
}

int main(int argc, char **argv) {
	assert(argc == 4);
	assert(config_init(argv[3]) == false);
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_INSTALL);
	atomic_bool cancel = false;
	assert(!syncthing_package_install(&cancel));
	assert(access(FIXTURE_HOME "/syncthing", F_OK) == -1);
	assert(rename(argv[1], FIXTURE_CARD "/Syncthing Setup/syncthing.sha256") == 0);
	assert(syncthing_package_install(&cancel));
	assert(syncthing_package_installed());
	assert(rename(argv[2], FIXTURE_HOME "/syncthing") == 0);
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
	syncthing_poll();
	int proxy = started("socks5://" TAILSCALE_LOOPBACK_SOCKS);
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
	save_peer(&peer, "[fd7a:115c:a1e0::8]");
	check_stopped(proxy);
	proxy = started("socks5://" TAILSCALE_LOOPBACK_SOCKS);
	assert(mkdir(FIXTURE_CARD "/Syncthing Music/_sonix_playlists", 0700) == 0);
	receipt('1', 'a');
	syncthing_sync_now();
	syncthing_poll();
	check_stopped(proxy);
	proxy = started("socks5://" TAILSCALE_LOOPBACK_SOCKS);
	connected = true;
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_CONNECTED && !scans && !syncthing_last_sync());
	receipt('2', 'a');
	pending = 1;
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_SYNCING && !scans);
	pending = 0;
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_SYNCING && !scans);
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_INDEXING && scans == 1);
	scan_done(true);
	scan_done = NULL;
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_CURRENT && syncthing_last_sync());
	receipt('3', 'a');
	syncthing_poll();
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_CURRENT && scans == 1);
	receipt('4', 'b');
	syncthing_poll();
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_INDEXING && scans == 2);
	scan_done(false);
	scan_done = NULL;
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_SYNC_ERROR);
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_SYNC_ERROR && scans == 2);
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
