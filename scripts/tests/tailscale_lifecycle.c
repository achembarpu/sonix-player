#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/net/tailscale.h"

static atomic_bool network = true;
static atomic_bool route = true;
static atomic_bool radio = true;
static atomic_bool parked;

bool storage_sd_ready(void) { return false; }
const char *storage_sd_root(void) { return ""; }

bool wifi_get_enabled(void) { return radio; }
bool wifi_get_enabled_or_parked(void) { return radio || parked; }
bool wifi_has_default_route(void) { return route; }
bool wifi_interface_address(char *out, size_t size) {
	(void)out;
	(void)size;
	return network;
}

static tailscale_status_t wait_for(tailscale_state_t state, bool expect_url) {
	const struct timespec delay = {.tv_nsec = 20000000};
	tailscale_status_t status;
	for (int i = 0; i < 250; i++) {
		tailscale_get_status(&status);
		if (status.state == state && (status.auth_url[0] != 0) == expect_url) {
			return status;
		}
		nanosleep(&delay, NULL);
	}
	fprintf(stderr, "expected state %d, got %d\n", state, status.state);
	assert(false);
}

static pid_t daemon_pid(void) {
	FILE *file = fopen(FIXTURE_STATE "/daemon.pid", "r");
	assert(file);
	int pid;
	assert(fscanf(file, "%d", &pid) == 1 && pid > 0);
	fclose(file);
	return pid;
}

static void touch(const char *path) {
	int fd = open(path, O_WRONLY | O_CREAT, 0600);
	assert(fd >= 0);
	assert(close(fd) == 0);
}

static void wait_for_file(const char *path) {
	const struct timespec delay = {.tv_nsec = 10000000};
	for (int i = 0; i < 250 && access(path, F_OK) != 0; i++) {
		nanosleep(&delay, NULL);
	}
	assert(access(path, F_OK) == 0);
}

static bool cancel_retry(int fd, void *context) {
	if (fd >= 0) {
		struct sockaddr_un peer = {0};
		socklen_t size = sizeof(peer);
		assert(getpeername(fd, (struct sockaddr *)&peer, &size) == 0);
		if (!peer.sun_path[0]) {
			// A retry wait publishes an anonymous socketpair endpoint.
			*(bool *)context = true;
			assert(shutdown(fd, SHUT_RDWR) == 0);
		}
	}
	return true;
}

static void *dial_after_wake(void *result) {
	const char *error;
	*(int *)result = tailscale_dial("audio.fixture.ts.net", 443, 1, &error, NULL, NULL);
	return NULL;
}

static void assert_stopped(pid_t pid) {
	assert(kill(pid, 0) < 0 && errno == ESRCH);
}

static void wait_for_share(bool active) {
	const struct timespec delay = {.tv_nsec = 10000000};
	for (int i = 0; i < 250; i++) {
		char url[320];
		tailscale_transfer_url(url, sizeof(url));
		bool live = access(FIXTURE_STATE "/transfer-live", F_OK) == 0;
		if (live == active && !strcmp(url, active ? "https://r1.fixture.ts.net" : "")) {
			return;
		}
		nanosleep(&delay, NULL);
	}
	assert(false);
}

static void assert_identity_removed(void) {
	assert(access(FIXTURE_STATE "/tailscaled.state", F_OK) != 0);
	assert(access(FIXTURE_STATE "/tailscaled.state.tmp42", F_OK) != 0);
	assert(access(FIXTURE_STATE "/tka-profiles", F_OK) != 0);
	assert(access(FIXTURE_STATE "/certs", F_OK) != 0);
	assert(access(FIXTURE_STATE "/forget-pending", F_OK) != 0);
	assert(access(FIXTURE_STATE "/unrelated", F_OK) == 0);
}

int main(int argc, char **argv) {
	assert(argc == 3);
	config_init(argv[2]);
	if (!strcmp(argv[1], "disabled-saved")) {
		tailscale_init();
		tailscale_status_t saved = wait_for(TAILSCALE_OFF, false);
		assert(saved.has_identity && !saved.dns_name[0] && !saved.ipv4[0] && !saved.ipv6[0]);
		tailscale_shutdown();
		return 0;
	}
	if (!strcmp(argv[1], "interrupted-forget")) {
		config_set_bool("subsonic", "tailscale", true);
		tailscale_init();
		wait_for(TAILSCALE_OFF, false);
		assert(!tailscale_enabled());
		assert_identity_removed();
		assert(access(FIXTURE_STATE "/daemon.pid", F_OK) != 0);
		tailscale_shutdown();
		return 0;
	}
	if (!strcmp(argv[1], "rollback")) {
		config_set_bool("subsonic", "tailscale", true);
		tailscale_init();
		assert(!tailscale_available() && tailscale_settings_visible() && tailscale_enabled());
		assert(tailscale_set_enabled(false) && !tailscale_enabled());
		assert(!config_get_bool("tailscale", "enabled", true));
		assert(config_get_bool("subsonic", "tailscale", false));
		tailscale_shutdown();
		return 0;
	}

	// Simulate an existing SonixLink listener without FD_CLOEXEC. The daemon
	// must not keep this port bound after Sonix closes its copy.
	int listener = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	assert(listener >= 0 && bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0);
	assert(listen(listener, 1) == 0);
	socklen_t size = sizeof(address);
	assert(getsockname(listener, (struct sockaddr *)&address, &size) == 0);

	tailscale_init();
	touch(FIXTURE_STATE "/status-unavailable");
	assert(tailscale_set_enabled(true));
	wait_for_file(FIXTURE_STATE "/daemon.pid");
	pid_t first = daemon_pid();
	const struct timespec startup_poll = {.tv_nsec = 50000000};
	struct stat startup_misses = {0};
	for (int i = 0; i < 250 && startup_misses.st_size < 9; i++) {
		tailscale_network_changed();
		nanosleep(&startup_poll, NULL);
		stat(FIXTURE_STATE "/status-errors", &startup_misses);
	}
	assert(startup_misses.st_size >= 9 && daemon_pid() == first);
	assert(unlink(FIXTURE_STATE "/status-unavailable") == 0);
	tailscale_status_t fresh = wait_for(TAILSCALE_SIGN_IN, false);
	assert(unlink(FIXTURE_STATE "/status-errors") == 0);
	assert(!fresh.has_identity && !fresh.dns_name[0]);
	assert(daemon_pid() == first);
	close(listener);
	listener = socket(AF_INET, SOCK_STREAM, 0);
	assert(listener >= 0 && bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0);
	close(listener);

	tailscale_sign_in();
	wait_for(TAILSCALE_SIGN_IN_FAILED, false);
	touch(FIXTURE_STATE "/allow-login");
	// Fail the status request servicing this press. Enrollment must
	// continue on the next usable poll without another button press.
	touch(FIXTURE_STATE "/fail-status-once");
	tailscale_sign_in();
	tailscale_status_t sign_in = wait_for(TAILSCALE_SIGN_IN, true);
	assert(strcmp(sign_in.auth_url, "https://login.tailscale.com/a/fixture-only") == 0);
	assert(!sign_in.has_identity);
	struct stat attempts;
	assert(stat(FIXTURE_STATE "/login-attempts", &attempts) == 0 && attempts.st_size == 2);
	touch(FIXTURE_STATE "/approved");
	tailscale_status_t connected = wait_for(TAILSCALE_CONNECTED, false);
	assert(connected.has_identity && !strcmp(connected.dns_name, "r1.fixture.ts.net"));
	assert(!strcmp(connected.ipv4, "100.64.0.10") && !strcmp(connected.ipv6, "fd7a:115c:a1e0::10"));

	struct stat polls;
	assert(stat(FIXTURE_STATE "/status-polls", &polls) == 0);
	const struct timespec idle = {.tv_sec = 2, .tv_nsec = 100000000};
	nanosleep(&idle, NULL);
	struct stat still;
	assert(stat(FIXTURE_STATE "/status-polls", &still) == 0 && still.st_size == polls.st_size);

	tailscale_transfer_set_active(true);
	wait_for_share(true);
	assert(tailscale_transfer_release_card());
	wait_for_share(false);

	touch(FIXTURE_STATE "/transfer-lost-response");
	tailscale_transfer_set_active(true);
	for (int i = 0; i < 250 && access(FIXTURE_STATE "/transfer-lost-response", F_OK) == 0; i++) {
		const struct timespec delay = {.tv_nsec = 10000000};
		nanosleep(&delay, NULL);
	}
	assert(access(FIXTURE_STATE "/transfer-lost-response", F_OK) != 0);
	wait_for_share(false);
	tailscale_transfer_set_active(false);

	// Hold the worker in a status poll so it cannot observe the intervening
	// disabled state. A subsequent enable must still replace that daemon.
	touch(FIXTURE_STATE "/hold-status");
	tailscale_watch_status(true);
	const struct timespec delay = {.tv_nsec = 10000000};
	for (int i = 0; i < 250 && access(FIXTURE_STATE "/status-held", F_OK) != 0; i++) {
		nanosleep(&delay, NULL);
	}
	assert(access(FIXTURE_STATE "/status-held", F_OK) == 0);
	assert(tailscale_set_enabled(false));
	assert(tailscale_set_enabled(true));
	assert(unlink(FIXTURE_STATE "/hold-status") == 0);
	wait_for(TAILSCALE_CONNECTED, false);
	assert_stopped(first);
	first = daemon_pid();

	tailscale_watch_status(false);
	network = false;
	tailscale_network_changed();
	wait_for(TAILSCALE_WAIT_WIFI, false);
	assert(daemon_pid() == first && kill(first, 0) == 0);
	network = true;
	tailscale_network_changed();
	wait_for(TAILSCALE_CONNECTED, false);
	assert(daemon_pid() == first);
	wait_for_file(FIXTURE_STATE "/rebinds");
	struct stat rebinds;
	assert(stat(FIXTURE_STATE "/rebinds", &rebinds) == 0 && rebinds.st_size == 1);

	route = false;
	parked = true;
	radio = network = false;
	tailscale_network_changed();
	wait_for(TAILSCALE_WAIT_WIFI, false);
	assert(daemon_pid() == first && kill(first, 0) == 0);
	radio = true;
	parked = false;
	tailscale_network_changed();
	wait_for(TAILSCALE_WAIT_WIFI, false);

	pthread_t dial;
	int tunnel;
	assert(pthread_create(&dial, NULL, dial_after_wake, &tunnel) == 0);
	const struct timespec settling = {.tv_nsec = 350000000};
	nanosleep(&settling, NULL);
	assert(access(FIXTURE_STATE "/dial-failed", F_OK) != 0);
	network = true;
	tailscale_network_changed();
	nanosleep(&settling, NULL);
	assert(access(FIXTURE_STATE "/dial-failed", F_OK) != 0);
	assert(stat(FIXTURE_STATE "/rebinds", &rebinds) == 0 && rebinds.st_size == 1);
	touch(FIXTURE_STATE "/hold-rebind");
	route = true;
	tailscale_network_changed();
	wait_for_file(FIXTURE_STATE "/rebind-held");
	nanosleep(&settling, NULL);
	assert(access(FIXTURE_STATE "/dial-failed", F_OK) != 0);
	assert(unlink(FIXTURE_STATE "/hold-rebind") == 0);
	wait_for_file(FIXTURE_STATE "/dial-failed");
	touch(FIXTURE_STATE "/dial-ready");
	assert(pthread_join(dial, NULL) == 0);
	assert(tunnel >= 0 && close(tunnel) == 0);
	assert(unlink(FIXTURE_STATE "/dial-ready") == 0);
	wait_for(TAILSCALE_CONNECTED, false);
	assert(daemon_pid() == first);
	assert(stat(FIXTURE_STATE "/rebinds", &rebinds) == 0 && rebinds.st_size == 2);

	bool cancelled = false;
	const char *error;
	// A secondary fetch must fall back promptly while the main route recovers.
	assert(tailscale_try_dial("audio.fixture.ts.net", 443, 1, &error, cancel_retry, &cancelled) < 0);
	assert(!cancelled);
	assert(tailscale_dial("audio.fixture.ts.net", 443, 1, &error, cancel_retry, &cancelled) < 0);
	assert(cancelled);
	radio = network = false;
	tailscale_network_changed();
	wait_for(TAILSCALE_WAIT_WIFI, false);
	assert_stopped(first);
	assert(unlink(FIXTURE_STATE "/daemon.pid") == 0);
	radio = network = true;
	tailscale_network_changed();
	wait_for(TAILSCALE_CONNECTED, false);
	pid_t second = daemon_pid();
	assert(second != first);

	// A busy daemon can still open tunnels when the status endpoint fails.
	touch(FIXTURE_STATE "/status-unavailable");
	touch(FIXTURE_STATE "/dial-ready");
	tailscale_watch_status(true);
	wait_for(TAILSCALE_STARTING, false);
	const struct timespec status_delay = {.tv_nsec = 50000000};
	struct stat misses = {0};
	for (int i = 0; i < 250 && misses.st_size < 9; i++) {
		nanosleep(&status_delay, NULL);
		stat(FIXTURE_STATE "/status-errors", &misses);
	}
	assert(misses.st_size >= 9 && daemon_pid() == second);
	tunnel = tailscale_dial("audio.fixture.ts.net", 443, 1, &error, NULL, NULL);
	assert(tunnel >= 0 && close(tunnel) == 0);
	assert(unlink(FIXTURE_STATE "/dial-ready") == 0);
	assert(unlink(FIXTURE_STATE "/status-unavailable") == 0);
	wait_for(TAILSCALE_CONNECTED, false);

	assert(tailscale_set_enabled(false));
	assert(tailscale_dial("audio.fixture.ts.net", 443, 1, &error, NULL, NULL) < 0);
	assert(strcmp(error, "tailscale_unavailable") == 0);

	assert(tailscale_set_enabled(true));
	wait_for(TAILSCALE_CONNECTED, false);
	assert_stopped(second);
	pid_t third = daemon_pid();

	// Losing the settings write must not prevent deletion of the identity
	// when the daemon's private state directory can still be written.
	char config_temp[512];
	snprintf(config_temp, sizeof(config_temp), "%s.tmp", argv[2]);
	assert(mkdir(config_temp, 0700) == 0);
	assert(tailscale_forget() && !tailscale_enabled());
	tailscale_shutdown();
	assert_stopped(third);
	assert(rmdir(config_temp) == 0);
	assert_identity_removed();
	return 0;
}
