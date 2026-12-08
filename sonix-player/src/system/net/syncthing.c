#include "syncthing.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/core/childfds.h"
#include "src/system/device/system.h"
#include "src/system/net/tailscale.h"
#include "src/system/net/wifi.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pid_t daemon_pid = -1;
static bool daemon_uses_tailnet, shutting_down;
static time_t retry_at;
static _Atomic syncthing_status_t status;
static bool profile_loaded, paired, uses_tailnet;
static pthread_mutex_t setup_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool setup_cancel;
static syncthing_setup_t setup_state;
static syncthing_action_t setup_action;
static syncthing_peer_t setup_peer;
static char device_id[SYNCTHING_ID_SIZE];

bool syncthing_enabled(void) { return config_get_bool("syncthing", "enabled", true); }

static bool exited(void) {
	pid_t child = waitpid(daemon_pid, NULL, WNOHANG);
	if (child == daemon_pid || (child < 0 && errno == ECHILD)) {
		daemon_pid = -1;
		return true;
	}
	return false;
}

static bool stop_locked(void) {
	if (daemon_pid < 0 || exited()) {
		return true;
	}
	kill(daemon_pid, SIGTERM);
	const struct timespec delay = {.tv_nsec = 50000000};
	for (int i = 0; i < 30; i++) {
		nanosleep(&delay, NULL);
		if (exited()) {
			return true;
		}
	}
	kill(daemon_pid, SIGKILL);
	for (int i = 0; i < 4; i++) {
		nanosleep(&delay, NULL);
		if (exited()) {
			return true;
		}
	}
	return false;
}

static bool card_data_dir(char *arg, size_t size) {
	if (!storage_sd_ready() || !storage_sd_writable()) {
		return false;
	}
	const char *root = storage_sd_root();
	int count = snprintf(arg, size, "--data=%s/.sonix-syncthing", root);
	int dir = count > 0 && (size_t)count < size ? open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
	if (dir < 0) {
		return false;
	}
	struct stat card, data, music;
	bool ok = fstat(dir, &card) == 0 &&
			  (mkdirat(dir, SYNCTHING_MUSIC_DIR, 0777) == 0 || errno == EEXIST) &&
			  fstatat(dir, SYNCTHING_MUSIC_DIR, &music, AT_SYMLINK_NOFOLLOW) == 0 &&
			  S_ISDIR(music.st_mode) && music.st_dev == card.st_dev &&
			  (mkdirat(dir, ".sonix-syncthing", 0700) == 0 || errno == EEXIST) &&
			  fstatat(dir, ".sonix-syncthing", &data, AT_SYMLINK_NOFOLLOW) == 0 &&
			  S_ISDIR(data.st_mode) && data.st_dev == card.st_dev;
	close(dir);
	return ok;
}

static pid_t launch(const char *data, bool tailnet) {
	const char *args[] = {SYNCTHING_BIN, "serve", "--config=" SYNCTHING_HOME, data,
						  "--gui-address=127.0.0.1:8384", "--no-browser", "--no-restart", "--no-upgrade",
						  "--log-file=/dev/null", NULL};
	const char *env[] = {"PATH=/usr/bin:/bin", "HOME=" SYNCTHING_HOME, "STMONITORED=1",
						 "STNODEFAULTFOLDER=1", "GOMAXPROCS=1", "GOGC=65", "GOMEMLIMIT=10MiB",
						 tailnet ? "ALL_PROXY=socks5://" TAILSCALE_LOOPBACK_SOCKS : NULL,
						 tailnet ? "ALL_PROXY_NO_FALLBACK=1" : NULL, NULL};
	pid_t parent = getpid();
	pid_t pid = fork();
	if (pid == 0) {
		if (prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() != parent || setpriority(PRIO_PROCESS, 0, 10)) {
			_exit(127);
		}
		int null = open("/dev/null", O_RDWR);
		if (null < 0 || dup2(null, 0) < 0 || dup2(null, 1) < 0 || dup2(null, 2) < 0 || !close_inherited_fds()) {
			_exit(127);
		}
		umask(077);
		execve(SYNCTHING_BIN, (char *const *)args, (char *const *)env);
		_exit(127);
	}
	return pid;
}

bool syncthing_setup_request(syncthing_action_t action, const syncthing_peer_t *peer) {
	pthread_mutex_lock(&setup_lock);
	bool accepted = setup_state != SYNCTHING_SETUP_BUSY && (action != SYNCTHING_SAVE_PEER || peer);
	if (accepted) {
		setup_action = action;
		if (peer) {
			setup_peer = *peer;
		}
		atomic_store(&setup_cancel, false);
		setup_state = SYNCTHING_SETUP_BUSY;
	}
	pthread_mutex_unlock(&setup_lock);
	return accepted;
}

syncthing_setup_t syncthing_setup_result(char id[SYNCTHING_ID_SIZE]) {
	pthread_mutex_lock(&setup_lock);
	syncthing_setup_t result = setup_state;
	if (id) {
		memcpy(id, device_id, SYNCTHING_ID_SIZE);
	}
	pthread_mutex_unlock(&setup_lock);
	return result;
}

static void setup_locked(void) {
	pthread_mutex_lock(&setup_lock);
	if (setup_state != SYNCTHING_SETUP_BUSY) {
		pthread_mutex_unlock(&setup_lock);
		return;
	}
	syncthing_action_t action = setup_action;
	syncthing_peer_t peer = setup_peer;
	char id[SYNCTHING_ID_SIZE];
	memcpy(id, device_id, sizeof(id));
	pthread_mutex_unlock(&setup_lock);

	bool ok = !atomic_load(&setup_cancel);
	if (ok && action == SYNCTHING_INSTALL_PACKAGE) {
		ok = syncthing_package_install(&setup_cancel);
	}
	if (ok && !id[0]) {
		ok = syncthing_identity(id, &setup_cancel);
	}
	if (ok && action == SYNCTHING_SAVE_PEER) {
		bool tailnet;
		ok = syncthing_peer_validate(&peer, &tailnet) && strcmp(peer.id, id) &&
			storage_sd_ready() && storage_sd_writable() && !atomic_load(&setup_cancel) &&
			stop_locked() && !atomic_load(&setup_cancel) && syncthing_peer_write(&peer);
		if (ok) {
			profile_loaded = false;
			retry_at = 0;
		}
	}

	pthread_mutex_lock(&setup_lock);
	if (id[0]) {
		memcpy(device_id, id, sizeof(id));
	}
	setup_state = ok ? SYNCTHING_SETUP_DONE : SYNCTHING_SETUP_ERROR;
	pthread_mutex_unlock(&setup_lock);
}

void syncthing_poll(void) {
	pthread_mutex_lock(&lock);
	if (!shutting_down) {
		setup_locked();
	}
	if (shutting_down || !syncthing_enabled()) {
		atomic_store(&status, stop_locked() ? SYNCTHING_OFF : SYNCTHING_FAILED);
		pthread_mutex_unlock(&lock);
		return;
	}
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	bool installed = syncthing_package_installed();
	if (installed && !profile_loaded) {
		syncthing_peer_t peer;
		paired = syncthing_peer_read(&peer) && syncthing_peer_validate(&peer, &uses_tailnet);
		profile_loaded = true;
	}
	bool wifi = wifi_get_enabled() && wifi_interface_address(NULL, 0);
	tailscale_status_t tail;
	if (uses_tailnet) {
		tailscale_get_status(&tail);
	}
	char data[PATH_MAX + 32];
	syncthing_status_t current;
	if (!installed) {
		current = SYNCTHING_INSTALL;
	} else if (!paired) {
		current = SYNCTHING_PAIR;
	} else if (!wifi) {
		current = SYNCTHING_WIFI;
	} else if (!card_data_dir(data, sizeof(data))) {
		current = SYNCTHING_CARD;
	} else if (uses_tailnet && (!tailscale_enabled() || tail.state != TAILSCALE_CONNECTED)) {
		current = SYNCTHING_TAILNET;
	} else {
		current = SYNCTHING_RUNNING;
	}
	if (daemon_pid > 0 && exited()) {
		retry_at = now.tv_sec + 30;
	}
	// A temporary tailnet reconnect doesn't require re-opening the index.
	// An explicit Tailscale disable still stops the tailnet-only receiver.
	bool keep = current == SYNCTHING_RUNNING || (current == SYNCTHING_TAILNET && tailscale_enabled());
	if (!keep || (daemon_pid > 0 && uses_tailnet != daemon_uses_tailnet)) {
		if (!stop_locked()) {
			current = SYNCTHING_FAILED;
		}
	} else if (current == SYNCTHING_RUNNING && daemon_pid < 0) {
		if (now.tv_sec >= retry_at) {
			daemon_pid = launch(data, uses_tailnet);
			daemon_uses_tailnet = uses_tailnet;
			retry_at = daemon_pid < 0 ? now.tv_sec + 30 : 0;
		}
		if (daemon_pid < 0) {
			current = SYNCTHING_FAILED;
		}
	}
	atomic_store(&status, current);
	pthread_mutex_unlock(&lock);
}

bool syncthing_set_enabled(bool on) {
	bool previous = syncthing_enabled();
	config_set_bool("syncthing", "enabled", on);
	if (!config_save()) {
		config_set_bool("syncthing", "enabled", previous);
		return false;
	}
	return true;
}

syncthing_status_t syncthing_status(void) {
	return atomic_load(&status);
}

bool syncthing_release_card(void) {
	atomic_store(&setup_cancel, true);
	pthread_mutex_lock(&lock);
	bool stopped = stop_locked();
	if (stopped) {
		retry_at = 0;
		atomic_store(&status, syncthing_enabled() ? SYNCTHING_CARD : SYNCTHING_OFF);
	}
	pthread_mutex_unlock(&lock);
	return stopped;
}

void syncthing_shutdown(void) {
	atomic_store(&setup_cancel, true);
	pthread_mutex_lock(&lock);
	shutting_down = true;
	stop_locked();
	pthread_mutex_unlock(&lock);
}
