#include "syncthing.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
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

#ifndef SYNCTHING_HOME
#define SYNCTHING_HOME "/usr/data/sonix-syncthing"
#endif
#define SYNCTHING_BIN SYNCTHING_HOME "/syncthing"
#define SYNCTHING_XML SYNCTHING_HOME "/config.xml"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pid_t daemon_pid = -1;
static bool daemon_uses_tailnet, shutting_down;
static time_t retry_at;
static syncthing_status_t status;

bool syncthing_enabled(void) { return config_get_bool("syncthing", "enabled", false); }
bool syncthing_via_tailnet(void) { return config_get_bool("syncthing", "tailnet", false); }

static bool private_install(void) {
	struct stat st;
	return lstat(SYNCTHING_HOME, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() &&
		   (st.st_mode & 0777) == 0700 &&
		   lstat(SYNCTHING_XML, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
		   (st.st_mode & 0777) == 0600 &&
		   lstat(SYNCTHING_BIN, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
		   (st.st_mode & 07777) == 0700;
}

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
			  fstatat(dir, "Syncthing Music", &music, AT_SYMLINK_NOFOLLOW) == 0 &&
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

void syncthing_poll(void) {
	pthread_mutex_lock(&lock);
	if (shutting_down || !syncthing_enabled()) {
		status = stop_locked() ? SYNCTHING_OFF : SYNCTHING_FAILED;
		pthread_mutex_unlock(&lock);
		return;
	}
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	bool tailnet = syncthing_via_tailnet();
	bool wifi = wifi_get_enabled() && wifi_interface_address(NULL, 0);
	tailscale_status_t tail;
	tailscale_get_status(&tail);
	char data[PATH_MAX + 32];
	if (!private_install()) {
		status = SYNCTHING_INSTALL;
	} else if (!wifi) {
		status = SYNCTHING_WIFI;
	} else if (tailnet && (!tailscale_enabled() || tail.state != TAILSCALE_CONNECTED)) {
		status = SYNCTHING_TAILNET;
	} else if (!card_data_dir(data, sizeof(data))) {
		status = SYNCTHING_CARD;
	} else {
		status = SYNCTHING_RUNNING;
	}
	if (daemon_pid > 0 && exited()) {
		retry_at = now.tv_sec + 30;
	}
	if (status != SYNCTHING_RUNNING || (daemon_pid > 0 && tailnet != daemon_uses_tailnet)) {
		if (!stop_locked()) {
			status = SYNCTHING_FAILED;
		}
	} else if (daemon_pid < 0) {
		if (now.tv_sec >= retry_at) {
			daemon_pid = launch(data, tailnet);
			daemon_uses_tailnet = tailnet;
			retry_at = daemon_pid < 0 ? now.tv_sec + 30 : 0;
		}
		if (daemon_pid < 0) {
			status = SYNCTHING_FAILED;
		}
	}
	pthread_mutex_unlock(&lock);
}

static bool set_setting(const char *key, bool on) {
	pthread_mutex_lock(&lock);
	bool previous = config_get_bool("syncthing", key, false);
	config_set_bool("syncthing", key, on);
	bool saved = config_save();
	if (!saved) {
		config_set_bool("syncthing", key, previous);
	} else {
		retry_at = 0;
	}
	pthread_mutex_unlock(&lock);
	return saved;
}

bool syncthing_set_enabled(bool on) { return set_setting("enabled", on); }
bool syncthing_set_via_tailnet(bool on) { return set_setting("tailnet", on); }

syncthing_status_t syncthing_status(void) {
	pthread_mutex_lock(&lock);
	syncthing_status_t current = status;
	pthread_mutex_unlock(&lock);
	return current;
}

bool syncthing_release_card(void) {
	pthread_mutex_lock(&lock);
	bool stopped = stop_locked();
	if (stopped) {
		retry_at = 0;
		status = syncthing_enabled() ? SYNCTHING_CARD : SYNCTHING_OFF;
	}
	pthread_mutex_unlock(&lock);
	return stopped;
}

void syncthing_shutdown(void) {
	pthread_mutex_lock(&lock);
	shutting_down = true;
	stop_locked();
	pthread_mutex_unlock(&lock);
}
