#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/net/syncthing.h"
#include "src/system/net/tailscale.h"

static bool wifi = true, card = true, tailnet = true;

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
	*out = (tailscale_status_t){.state = tailnet ? TAILSCALE_CONNECTED : TAILSCALE_OFF};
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

int main(void) {
	config_init(FIXTURE_HOME "/settings.ini");
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_OFF);
	assert(syncthing_set_enabled(true));
	assert(chmod(FIXTURE_HOME "/syncthing", 0777) == 0);
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_INSTALL);
	assert(chmod(FIXTURE_HOME "/syncthing", 0700) == 0);
	card = false;
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_CARD);
	card = true;
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_RUNNING);
	int direct = started("direct");
	wifi = false;
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_WIFI);
	check_stopped(direct);
	wifi = true;
	syncthing_poll();
	direct = started("direct");
	assert(syncthing_set_via_tailnet(true));
	tailnet = false;
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_TAILNET);
	check_stopped(direct);
	tailnet = true;
	syncthing_poll();
	int proxy = started("socks5://" TAILSCALE_LOOPBACK_SOCKS);
	card = false;
	assert(syncthing_release_card());
	check_stopped(proxy);
	syncthing_poll();
	assert(syncthing_status() == SYNCTHING_CARD);
	assert(syncthing_set_enabled(false) && syncthing_via_tailnet());
	syncthing_shutdown();
	return 0;
}
