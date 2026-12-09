#include "syncthing.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/core/childfds.h"
#include "src/system/core/json.h"
#include "src/system/device/system.h"
#include "src/system/library/library.h"
#include "src/system/net/http.h"
#include "src/system/net/tailscale.h"
#include "src/system/net/wifi.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pid_t daemon_pid = -1;
static bool daemon_uses_tailnet, shutting_down;
static time_t retry_at;
static _Atomic syncthing_status_t status;
static bool profile_loaded, paired, uses_tailnet;
static syncthing_peer_t active_peer;
static char api_headers[64];
static atomic_bool restart_requested;
static _Atomic(time_t) last_sync;
static bool freshly_connected;
static char previous_generation[33], observed_generation[33];
static char indexing_revision[65], failed_revision[65];
static atomic_int index_result;
static pthread_mutex_t setup_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool setup_cancel;
static syncthing_setup_t setup_state;
static syncthing_action_t setup_action;
static syncthing_peer_t setup_peer;
static char device_id[SYNCTHING_ID_SIZE];

bool syncthing_enabled(void) { return config_get_bool("syncthing", "enabled", true); }

static bool rest_get(const char *endpoint, json_doc_t *doc, char **body) {
	char url[256];
	snprintf(url, sizeof(url), "http://127.0.0.1:8384/rest/%s", endpoint);
	const http_req_t request = {.extra_headers = api_headers, .no_redirect = true};
	if (!http_request(url, &request, body, NULL, 64 * 1024, 1, NULL)) {
		return false;
	}
	if (!json_parse(*body, doc)) {
		free(*body);
		return false;
	}
	return true;
}

static bool peer_connected(void) {
	json_doc_t doc;
	char *body;
	if (!rest_get("system/connections", &doc, &body)) {
		return false;
	}
	int connections = json_get(&doc, json_root(&doc), "connections");
	bool connected = json_obj_bool(&doc, json_get(&doc, connections, active_peer.id), "connected", false);
	json_free(&doc);
	free(body);
	return connected;
}

static bool hex_string(const char *text, size_t count) {
	return strlen(text) == count && strspn(text, "0123456789abcdef") == count;
}

static int open_card_child(const char *name) {
	int card = open(storage_sd_root(), O_RDONLY | O_CLOEXEC | O_DIRECTORY);
	if (card < 0) {
		return -1;
	}
	int dir = openat(card, name, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
	close(card);
	return dir;
}

static bool read_small_file(int dir, const char *name, char *out, size_t size) {
	if (dir < 0) {
		return false;
	}
	int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	struct stat st;
	ssize_t n = fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ? read(fd, out, size) : -1;
	if (fd >= 0) {
		close(fd);
	}
	if (n <= 0 || (size_t)n >= size || memchr(out, '\0', (size_t)n)) {
		return false;
	}
	out[n] = '\0';
	return true;
}

static bool read_receipt(char generation[33], char revision[65]) {
	int music = open_card_child(SYNCTHING_MUSIC_DIR);
	if (music < 0) {
		return false;
	}
	int lists = openat(music, "_sonix_playlists", O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
	close(music);
	if (lists < 0) {
		return false;
	}
	char content[256];
	bool read_ok = read_small_file(lists, "sync-receipt.json", content, sizeof(content));
	close(lists);
	json_doc_t doc;
	if (!read_ok || !json_parse(content, &doc)) {
		return false;
	}
	int root = json_root(&doc);
	bool ok = json_str_exact(&doc, json_get(&doc, root, "generation"), generation, 33) && hex_string(generation, 32) &&
			  json_str_exact(&doc, json_get(&doc, root, "audio"), revision, 65) && hex_string(revision, 64);
	json_free(&doc);
	return ok;
}

static void reset_completion(void) {
	char revision[65];
	if (!read_receipt(previous_generation, revision)) {
		previous_generation[0] = '\0';
	}
	observed_generation[0] = '\0';
	freshly_connected = true;
	failed_revision[0] = '\0';
}

static void library_index_finished(bool ok) {
	atomic_store(&index_result, ok ? 1 : -1);
}

static bool revision_indexed(const char *revision) {
	int dir = open_card_child(".sonix-syncthing");
	char indexed[66];
	bool matches = read_small_file(dir, "library-revision", indexed, sizeof(indexed)) && !strcmp(indexed, revision);
	if (dir >= 0) {
		close(dir);
	}
	return matches;
}

static bool save_indexed_revision(const char *revision) {
	int dir = open_card_child(".sonix-syncthing");
	if (dir < 0) {
		return false;
	}
	// A partial stamp after power loss triggers another incremental scan.
	int fd = openat(dir, "library-revision", O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
	struct stat st;
	bool ok = fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && ftruncate(fd, 0) == 0 &&
			  write(fd, revision, 64) == 64;
	if (fd >= 0) {
		ok = close(fd) == 0 && ok;
	}
	close(dir);
	return ok;
}

static syncthing_status_t sync_progress(void) {
	if (!peer_connected()) {
		if (!freshly_connected) {
			reset_completion();
		}
		return SYNCTHING_RUNNING;
	}
	char endpoint[96];
	snprintf(endpoint, sizeof(endpoint), "db/status?folder=%s", active_peer.folder);
	json_doc_t doc;
	char *body;
	if (!rest_get(endpoint, &doc, &body)) {
		return SYNCTHING_CONNECTED;
	}
	int root = json_root(&doc);
	long needed = json_obj_long(&doc, root, "needTotalItems", -1);
	long errors = json_obj_long(&doc, root, "pullErrors", -1);
	char state[32];
	bool idle = json_obj_str(&doc, root, "state", state, sizeof(state)) && !strcmp(state, "idle");
	json_free(&doc);
	free(body);
	if (errors > 0) {
		return SYNCTHING_SYNC_ERROR;
	}
	if (!idle || needed != 0 || errors != 0) {
		observed_generation[0] = '\0';
		return SYNCTHING_SYNCING;
	}
	char generation[33], revision[65];
	if (!read_receipt(generation, revision) || (freshly_connected && !strcmp(generation, previous_generation))) {
		return SYNCTHING_CONNECTED;
	}
	if (strcmp(generation, observed_generation)) {
		strcpy(observed_generation, generation);
		return SYNCTHING_SYNCING;
	}
	freshly_connected = false;
	if (indexing_revision[0]) {
		int result = atomic_exchange(&index_result, 0);
		if (!result) {
			return SYNCTHING_INDEXING;
		}
		bool saved = result > 0 && save_indexed_revision(indexing_revision);
		if (!saved) {
			strcpy(failed_revision, indexing_revision);
		}
		indexing_revision[0] = '\0';
		if (!saved) {
			return SYNCTHING_SYNC_ERROR;
		}
	}
	if (!revision_indexed(revision)) {
		if (!strcmp(revision, failed_revision)) {
			return SYNCTHING_SYNC_ERROR;
		}
		strcpy(indexing_revision, revision);
		if (!library_refresh_after_sync(storage_sd_root(), library_index_finished)) {
			indexing_revision[0] = '\0';
		}
		return SYNCTHING_INDEXING;
	}
	if (strcmp(generation, previous_generation)) {
		strcpy(previous_generation, generation);
		atomic_store(&last_sync, time(NULL));
	}
	return SYNCTHING_CURRENT;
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
	const char *binary = syncthing_executable();
	if (!binary) {
		return -1;
	}
	const char *args[] = {binary, "serve", "--config=" SYNCTHING_HOME, data,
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
		execve(binary, (char *const *)args, (char *const *)env);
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

static bool stop_for_install(void *unused) {
	(void)unused;
	return stop_locked();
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
	syncthing_setup_t failure = SYNCTHING_SETUP_ERROR;
	if (ok && action == SYNCTHING_INSTALL_PACKAGE) {
		cardaddon_result_t installed = syncthing_package_install(&setup_cancel, stop_for_install);
		ok = installed == CARDADDON_OK;
		if (installed == CARDADDON_NO_SPACE) {
			failure = SYNCTHING_SETUP_NO_SPACE;
		}
		if (ok) {
			id[0] = '\0';
			profile_loaded = false;
			retry_at = 0;
		}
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
			atomic_store(&last_sync, 0);
		}
	}

	pthread_mutex_lock(&setup_lock);
	if (id[0]) {
		memcpy(device_id, id, sizeof(id));
	}
	setup_state = ok ? SYNCTHING_SETUP_DONE : failure;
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
		char key[49];
		paired = syncthing_peer_read(&active_peer) && syncthing_peer_validate(&active_peer, &uses_tailnet);
		api_headers[0] = '\0';
		if (paired && syncthing_api_key(key)) {
			snprintf(api_headers, sizeof(api_headers), "X-API-Key: %s\r\n", key);
		}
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
	if (current == SYNCTHING_RUNNING && atomic_exchange(&restart_requested, false) && !stop_locked()) {
		current = SYNCTHING_FAILED;
	}
	if (current == SYNCTHING_TAILNET && daemon_pid > 0 && !freshly_connected) {
		reset_completion();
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
			reset_completion();
			daemon_pid = launch(data, uses_tailnet);
			daemon_uses_tailnet = uses_tailnet;
			retry_at = daemon_pid < 0 ? now.tv_sec + 30 : 0;
		}
		if (daemon_pid < 0) {
			current = SYNCTHING_FAILED;
		}
	} else if (current == SYNCTHING_RUNNING && api_headers[0]) {
		current = sync_progress();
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
	syncthing_status_t current = atomic_load(&status);
	return current >= SYNCTHING_RUNNING && atomic_load(&restart_requested) ? SYNCTHING_SYNCING : current;
}

void syncthing_sync_now(void) { atomic_store(&restart_requested, true); }

time_t syncthing_last_sync(void) { return atomic_load(&last_sync); }

bool syncthing_release_card(void) {
	atomic_store(&setup_cancel, true);
	pthread_mutex_lock(&lock);
	bool stopped = stop_locked();
	if (stopped) {
		retry_at = 0;
		indexing_revision[0] = '\0';
		atomic_store(&last_sync, 0);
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
