#include "syncthing.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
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

#ifndef SYNCTHING_MEMINFO
#define SYNCTHING_MEMINFO "/proc/meminfo"
#endif
#ifndef SYNCTHING_PROGRESS_GRACE
#define SYNCTHING_PROGRESS_GRACE 30
#endif
#ifndef SYNCTHING_STARTUP_GRACE
#define SYNCTHING_STARTUP_GRACE 120
#endif
#define SYNCTHING_IDLE_RECHECK 300
#ifndef SYNCTHING_MEMORY_SETTLE
#define SYNCTHING_MEMORY_SETTLE 3
#endif

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t monitor_wake = PTHREAD_COND_INITIALIZER;
static bool monitor_started, monitoring, control_requested, probe_requested, probing;
static unsigned monitor_epoch;
static int event_socket = -1;
static pid_t daemon_pid = -1;
static bool daemon_uses_tailnet, starting, shutting_down;
static time_t retry_at;
static unsigned retry_delay;
static time_t memory_ready_at;
static time_t manual_until;
static _Atomic(time_t) progress_until;
static _Atomic(unsigned) screen_wakes;
static unsigned seen_wake;
static atomic_bool screen_on = true, foreground_busy, indexing;
static _Atomic syncthing_status_t status;
static bool profile_loaded, paired, uses_tailnet;
static syncthing_peer_t active_peer;
static char api_headers[64];
static atomic_bool manual_sync;
static _Atomic(time_t) last_sync;
static bool freshly_connected;
static char previous_generation[33], observed_generation[33];
static char indexing_revision[65], failed_revision[65];
static char changed_dir[512];
static bool delta_valid, delta_seen, delta_unsettled;
// The R1 build runs one puller. Keep a few cursors for normal upstream
// packages as well. A repeated snapshot or a forget event is not progress.
static struct {
	uint32_t item;
	long long bytes;
} downloads[4];
static long long scanned_bytes;
static atomic_int index_result;
static pthread_mutex_t setup_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool setup_cancel;
static syncthing_setup_t setup_state;
static syncthing_action_t setup_action;
static syncthing_peer_t setup_peer;
static char device_id[SYNCTHING_ID_SIZE];

bool syncthing_enabled(void) { return config_get_bool("syncthing", "enabled", true); }

static void *monitor_daemon(void *unused);

static time_t monotonic_seconds(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec;
}

static void note_progress(time_t now) {
	starting = false;
	atomic_store(&progress_until, now + SYNCTHING_PROGRESS_GRACE);
}

bool syncthing_transfer_active(void) {
	time_t until = atomic_load(&progress_until);
	return atomic_load(&indexing) || (until && monotonic_seconds() < until);
}

void syncthing_screen_changed(bool on) {
	atomic_store(&screen_on, on);
	if (on) {
		atomic_fetch_add(&screen_wakes, 1);
	}
}

void syncthing_set_foreground_busy(bool busy) { atomic_store(&foreground_busy, busy); }

static void wake_monitor_locked(void) {
	monitor_epoch++;
	if (event_socket >= 0) {
		shutdown(event_socket, SHUT_RDWR);
	}
	pthread_cond_signal(&monitor_wake);
}

static void start_monitor_locked(void) {
	if (!monitor_started && !shutting_down) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, monitor_daemon, NULL) == 0) {
			monitor_started = true;
			pthread_detach(thread);
		}
	}
}

static void request_control(void) {
	pthread_mutex_lock(&lock);
	control_requested = true;
	start_monitor_locked();
	wake_monitor_locked();
	pthread_mutex_unlock(&lock);
}

static void clear_monitor_locked(void) {
	if (monitoring) {
		monitoring = false;
		wake_monitor_locked();
	}
}

static bool rest_get(const char *endpoint, const char *headers, json_doc_t *doc, char **body) {
	char url[256];
	snprintf(url, sizeof(url), "http://127.0.0.1:8384/rest/%s", endpoint);
	const http_req_t request = {.extra_headers = headers, .no_redirect = true};
	if (!http_request(url, &request, body, NULL, 64 * 1024, 1, NULL)) {
		return false;
	}
	if (!json_parse(*body, doc)) {
		free(*body);
		return false;
	}
	return true;
}

static bool peer_connected(const char *id, const char *headers) {
	json_doc_t doc;
	char *body;
	if (!rest_get("system/connections", headers, &doc, &body)) {
		return false;
	}
	int connections = json_get(&doc, json_root(&doc), "connections");
	bool connected = json_obj_bool(&doc, json_get(&doc, connections, id), "connected", false);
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
	memset(downloads, 0, sizeof(downloads));
	scanned_bytes = 0;
	char revision[65];
	if (!read_receipt(previous_generation, revision)) {
		previous_generation[0] = '\0';
	}
	observed_generation[0] = '\0';
	freshly_connected = true;
	failed_revision[0] = '\0';
	delta_valid = delta_seen = delta_unsettled = false;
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

static void finish_index_locked(void) {
	if (!indexing_revision[0]) {
		return;
	}
	int result = atomic_exchange(&index_result, 0);
	if (!result) {
		return;
	}
	if (result < 0 || !save_indexed_revision(indexing_revision)) {
		strcpy(failed_revision, indexing_revision);
	}
	indexing_revision[0] = '\0';
	atomic_store(&indexing, false);
}

static syncthing_status_t read_progress(const syncthing_peer_t *peer, const char *headers) {
	if (!peer_connected(peer->id, headers)) {
		return SYNCTHING_RUNNING;
	}
	char endpoint[96];
	snprintf(endpoint, sizeof(endpoint), "db/status?folder=%s", peer->folder);
	json_doc_t doc;
	char *body;
	if (!rest_get(endpoint, headers, &doc, &body)) {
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
	return idle && needed == 0 && errors == 0 ? SYNCTHING_CURRENT : SYNCTHING_SYNCING;
}

// Restrict a receipt's update to a verified directory. If a parent was
// deleted, its nearest existing ancestor can account for the missing rows.
static bool delta_tree(char subtree[512]) {
	if (!delta_valid || !delta_seen) {
		return false;
	}
	int len = snprintf(subtree, 512, "%s/%s", storage_sd_root(), SYNCTHING_MUSIC_DIR);
	int dir = len > 0 && len < 512 ? open_card_child(SYNCTHING_MUSIC_DIR) : -1;
	if (dir < 0) {
		return false;
	}
	char path[sizeof(changed_dir)], *save = NULL;
	strcpy(path, changed_dir);
	struct stat music;
	bool valid = fstat(dir, &music) == 0;
	for (char *part = strtok_r(path, "/", &save); valid && part; part = strtok_r(NULL, "/", &save)) {
		int child = openat(dir, part, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
		if (child < 0) {
			valid = errno == ENOENT;
			break;
		}
		close(dir);
		dir = child;
		struct stat st;
		if (fstat(dir, &st) != 0 || st.st_dev != music.st_dev) {
			valid = false;
			break;
		}
		int added = snprintf(subtree + len, 512 - len, "/%s", part);
		if (added < 0 || added >= 512 - len) {
			valid = false;
			break;
		}
		len += added;
	}
	close(dir);
	return valid;
}

static syncthing_status_t sync_progress(syncthing_status_t live) {
	if (live != SYNCTHING_CURRENT) {
		if (live == SYNCTHING_RUNNING && !freshly_connected) {
			reset_completion();
		} else if (live == SYNCTHING_SYNCING) {
			observed_generation[0] = '\0';
		}
		return live;
	}
	char generation[33], revision[65];
	if (!read_receipt(generation, revision) || (freshly_connected && !strcmp(generation, previous_generation))) {
		return SYNCTHING_CONNECTED;
	}
	if (strcmp(generation, observed_generation)) {
		if (indexing_revision[0]) {
			delta_valid = false;
		}
		strcpy(observed_generation, generation);
		return SYNCTHING_SYNCING;
	}
	freshly_connected = false;
	finish_index_locked();
	if (indexing_revision[0]) {
		return SYNCTHING_INDEXING;
	}
	if (!revision_indexed(revision)) {
		if (!strcmp(revision, failed_revision)) {
			return SYNCTHING_SYNC_ERROR;
		}
		strcpy(indexing_revision, revision);
		char subtree[512];
		const char *scope = delta_tree(subtree) ? subtree : NULL;
		if (!library_refresh_after_sync(storage_sd_root(), scope, library_index_finished)) {
			indexing_revision[0] = '\0';
		} else {
			atomic_store(&indexing, true);
		}
		return SYNCTHING_INDEXING;
	}
	if (strcmp(generation, previous_generation)) {
		strcpy(previous_generation, generation);
		atomic_store(&last_sync, time(NULL));
		delta_valid = !delta_unsettled;
		delta_seen = delta_unsettled = false;
	}
	return SYNCTHING_CURRENT;
}

static bool exited(void) {
	pid_t child = waitpid(daemon_pid, NULL, WNOHANG);
	if (child == daemon_pid || (child < 0 && errno == ECHILD)) {
		daemon_pid = -1;
		clear_monitor_locked();
		return true;
	}
	return false;
}

static bool memory_pressure(bool resuming) {
	FILE *file = fopen(SYNCTHING_MEMINFO, "r");
	if (!file) {
		return false;
	}
	char line[128];
	unsigned long total = 0, free = 0, available = ULONG_MAX;
	bool found = false;
	while (fgets(line, sizeof(line), file)) {
		if (sscanf(line, "MemAvailable: %lu", &available) == 1) {
			continue;
		}
		if (sscanf(line, "SwapTotal: %lu", &total) == 1) {
			continue;
		}
		if (sscanf(line, "SwapFree: %lu", &free) == 1) {
			found = true;
			break;
		}
	}
	fclose(file);
	// A stopped receiver has already returned its working set. Reserve
	// room for the audio buffers and tunnel while it opens the index.
	if (resuming) {
		return available < 8192 || (total && found && free < total / 3);
	}
	return total && found && free < total / 2;
}

static bool stop_locked(void) {
	clear_monitor_locked();
	starting = false;
	atomic_store(&progress_until, 0);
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

bool syncthing_yield_for_tailscale(void) {
	if (!memory_pressure(false)) {
		return false;
	}
	pthread_mutex_lock(&lock);
	bool released = !shutting_down && daemon_pid > 0 && !exited() && stop_locked();
	if (released) {
		memory_ready_at = 0;
		retry_at = 0;
		atomic_store(&status, uses_tailnet ? SYNCTHING_TAILNET : SYNCTHING_RUNNING);
		fprintf(stderr, "syncthing: released RAM for Tailscale wake\n");
	}
	pthread_mutex_unlock(&lock);
	return released;
}

static bool card_directory(int root, const char *name, mode_t mode, dev_t device) {
	struct stat st;
	if (fstatat(root, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
		if (errno != ENOENT || (mkdirat(root, name, mode) != 0 && errno != EEXIST) ||
			fstatat(root, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			return false;
		}
	}
	return S_ISDIR(st.st_mode) && st.st_dev == device;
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
	struct stat card;
	bool ok = fstat(dir, &card) == 0 &&
			  card_directory(dir, SYNCTHING_MUSIC_DIR, 0777, card.st_dev) &&
			  card_directory(dir, ".sonix-syncthing", 0700, card.st_dev);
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
	if (accepted) {
		request_control();
	}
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
			profile_loaded = false;
			retry_at = 0;
		}
	}
	// Pairing and showing the device ID need the CLI. A published package
	// already succeeded, and a slow identity query must not report it failed.
	if (ok && action != SYNCTHING_INSTALL_PACKAGE && !id[0]) {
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

static void postpone(time_t now) {
	retry_delay = retry_delay < 60 ? (retry_delay ? retry_delay * 2 : 4) : 120;
	retry_at = now + retry_delay;
}

static bool receiver_admitted(time_t now) {
	if ((!atomic_load(&screen_on) && !manual_until) || atomic_load(&foreground_busy) ||
		memory_pressure(true)) {
		memory_ready_at = 0;
		return false;
	}
	if (!memory_ready_at) {
		memory_ready_at = now;
	}
	return manual_until || now - memory_ready_at >= SYNCTHING_MEMORY_SETTLE;
}

static void supervise(bool can_probe) {
	pthread_mutex_lock(&lock);
	if (storage_sd_ready()) {
		finish_index_locked();
	}
	if (!shutting_down) {
		setup_locked();
	}
	if (shutting_down || !syncthing_enabled()) {
		manual_until = retry_at = memory_ready_at = 0;
		retry_delay = 0;
		atomic_store(&manual_sync, false);
		atomic_store(&status, stop_locked() ? SYNCTHING_OFF : SYNCTHING_FAILED);
		pthread_mutex_unlock(&lock);
		return;
	}
	time_t now = monotonic_seconds();
	unsigned wake = atomic_load(&screen_wakes);
	if (seen_wake != wake) {
		seen_wake = wake;
		retry_at = memory_ready_at = 0;
	}
	if (manual_until && now >= manual_until) {
		manual_until = 0;
	}
	bool sync_now = atomic_exchange(&manual_sync, false);
	if (sync_now) {
		manual_until = now + SYNCTHING_PROGRESS_GRACE;
		retry_at = 0;
	}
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
		atomic_store(&progress_until, 0);
		postpone(now);
	}
	if (current == SYNCTHING_TAILNET && daemon_pid > 0 && !freshly_connected) {
		reset_completion();
	}
	// Give an interrupted transfer its remaining progress grace to recover.
	bool keep = current == SYNCTHING_RUNNING || (current == SYNCTHING_TAILNET && tailscale_enabled()) ||
				(current == SYNCTHING_WIFI && wifi_get_enabled() && storage_sd_ready());
	if (!keep || (daemon_pid > 0 && uses_tailnet != daemon_uses_tailnet)) {
		memory_ready_at = 0;
		if (!stop_locked()) {
			current = SYNCTHING_FAILED;
		}
	} else if (daemon_pid > 0 &&
			   (!syncthing_transfer_active() || (sync_now && atomic_load(&status) == SYNCTHING_CURRENT))) {
		syncthing_status_t previous = atomic_load(&status);
		bool startup_timeout = starting;
		if (!stop_locked()) {
			current = SYNCTHING_FAILED;
		} else if (previous == SYNCTHING_CURRENT) {
			retry_delay = 0;
			retry_at = now + SYNCTHING_IDLE_RECHECK;
			current = previous;
		} else {
			postpone(now);
		}
		if (current != SYNCTHING_FAILED) {
			fprintf(stderr, "syncthing: stopped receiver (%s)\n", startup_timeout ? "startup timeout" : "idle");
		}
		if (manual_until) {
			retry_at = 0;
		}
	}
	if (current == SYNCTHING_RUNNING && daemon_pid < 0) {
		if (now < retry_at && atomic_load(&status) == SYNCTHING_CURRENT) {
			current = SYNCTHING_CURRENT;
		}
		if (now >= retry_at && !probing && receiver_admitted(now)) {
			if (!can_probe) {
				probe_requested = true;
				start_monitor_locked();
				pthread_cond_signal(&monitor_wake);
			} else {
				unsigned epoch = monitor_epoch;
				syncthing_peer_t peer = active_peer;
				bool tailnet = uses_tailnet;
				probing = true;
				pthread_mutex_unlock(&lock);
				bool reachable = syncthing_peer_route_ready(&peer, tailnet);
				pthread_mutex_lock(&lock);
				probing = false;
				now = monotonic_seconds();
				if (epoch != monitor_epoch || shutting_down || !syncthing_enabled() ||
					!wifi_get_enabled() || !wifi_interface_address(NULL, 0) ||
					(tailnet && !tailscale_enabled()) || !card_data_dir(data, sizeof(data)) ||
					!receiver_admitted(now)) {
					pthread_mutex_unlock(&lock);
					return;
				}
				if (reachable) {
					reset_completion();
					daemon_pid = launch(data, tailnet);
					daemon_uses_tailnet = tailnet;
					if (daemon_pid > 0) {
						manual_until = 0;
						// Opening the persistent index on the R1 can take
						// longer than the ordinary no-progress timeout.
						starting = true;
						atomic_store(&progress_until, now + SYNCTHING_STARTUP_GRACE);
						fprintf(stderr, "syncthing: started receiver after peer route check\n");
					} else {
						current = SYNCTHING_FAILED;
						postpone(now);
					}
				} else {
					postpone(now);
				}
			}
		}
	}
	if (daemon_pid > 0 && current == SYNCTHING_RUNNING) {
		manual_until = 0;
	}
	if (current == SYNCTHING_RUNNING && daemon_pid >= 0 && api_headers[0]) {
		if (!monitoring) {
			atomic_store(&status, current);
			monitoring = true;
			wake_monitor_locked();
		}
		start_monitor_locked();
	} else {
		clear_monitor_locked();
		atomic_store(&status, current);
	}
	pthread_mutex_unlock(&lock);
}

void syncthing_poll(void) { supervise(false); }

typedef struct {
	unsigned epoch;
	long since;
	char headers[sizeof(api_headers)];
} event_request_t;

static bool watch_events(int fd, void *context) {
	const event_request_t *request = context;
	pthread_mutex_lock(&lock);
	bool current = fd < 0 || request->epoch == monitor_epoch;
	if (current) {
		event_socket = fd;
	}
	pthread_mutex_unlock(&lock);
	return current;
}

static bool remember_parent(char *item) {
	static const char playlists[] = "_sonix_playlists";
	if (strcmp(item, playlists) == 0 ||
		(strncmp(item, playlists, sizeof(playlists) - 1) == 0 && item[sizeof(playlists) - 1] == '/')) {
		return true;
	}
	for (char *part = item;;) {
		size_t len = strcspn(part, "/");
		if (!len || part[0] == '.' || memchr(part, '\\', len)) {
			return false;
		}
		if (!part[len]) {
			break;
		}
		part += len + 1;
	}
	char *name = strrchr(item, '/');
	if (name) {
		*name = '\0';
	} else {
		item[0] = '\0';
	}
	if (!delta_seen) {
		strcpy(changed_dir, item);
		delta_seen = true;
		return true;
	}
	size_t i = 0, parent = 0;
	while (item[i] && item[i] == changed_dir[i]) {
		if (item[i] == '/') {
			parent = i;
		}
		i++;
	}
	if ((!item[i] && (!changed_dir[i] || changed_dir[i] == '/')) || (!changed_dir[i] && item[i] == '/')) {
		parent = i;
	}
	changed_dir[parent] = '\0';
	return true;
}

static bool record_downloads(const json_doc_t *doc, int data) {
	int folder = json_get(doc, data, active_peer.folder);
	if (folder < 0 || doc->toks[folder].type != JSON_OBJECT) {
		return false;
	}
	bool advanced = false;
	for (int i = folder + 1; i < doc->count && doc->toks[i].start < doc->toks[folder].end; i++) {
		const json_tok_t *name = &doc->toks[i];
		if (name->parent != folder || name->type != JSON_STRING) {
			continue;
		}
		long long bytes = json_obj_llong(doc, i + 1, "bytesDone", 0);
		uint32_t item = UINT32_C(2166136261);
		for (int pos = name->start; pos < name->end; pos++) {
			item = (item ^ (unsigned char)doc->text[pos]) * UINT32_C(16777619);
		}
		size_t slot = item % (sizeof(downloads) / sizeof(downloads[0]));
		if (downloads[slot].item == item ? bytes > downloads[slot].bytes : bytes > 0) {
			advanced = true;
		}
		downloads[slot].item = item;
		downloads[slot].bytes = bytes;
	}
	return advanced;
}

static void record_event_paths(const json_doc_t *doc, int root, event_request_t *events) {
	long id = events->since;
	bool advanced = false;
	for (int entry = root + 1; entry < doc->count && doc->toks[entry].start < doc->toks[root].end; entry++) {
		if (doc->toks[entry].parent != root) {
			continue;
		}
		long next = json_obj_long(doc, entry, "id", -1);
		if (id < 0 || next <= id || next - id != 1) {
			delta_valid = false;
		}
		id = next;
		char type[32], folder[64], item[sizeof(changed_dir)];
		int data = json_get(doc, entry, "data");
		if (!json_obj_str(doc, entry, "type", type, sizeof(type))) {
			continue;
		}
		if (!strcmp(type, "DownloadProgress")) {
			advanced |= record_downloads(doc, data);
		}
		if (!json_obj_str(doc, data, "folder", folder, sizeof(folder)) || strcmp(folder, active_peer.folder)) {
			continue;
		}
		if (!strcmp(type, "FolderScanProgress")) {
			long long bytes = json_obj_llong(doc, data, "current", scanned_bytes);
			advanced |= bytes > scanned_bytes;
			scanned_bytes = bytes;
		}
		if (!strcmp(type, "ItemFinished")) {
			int error = json_get(doc, data, "error");
			advanced |= error < 0 || doc->toks[error].type == JSON_NULL;
			if (indexing_revision[0]) {
				delta_valid = false;
				delta_unsettled = true;
			} else if (delta_valid &&
					   (!json_str_exact(doc, json_get(doc, data, "item"), item, sizeof(item)) || !remember_parent(item))) {
				delta_valid = false;
			}
		}
	}
	if (advanced) {
		note_progress(monotonic_seconds());
		retry_delay = 0;
	}
}

static bool wait_for_events(event_request_t *events, int seconds) {
	char url[320];
	snprintf(url, sizeof(url),
			 "http://127.0.0.1:8384/rest/events?since=%ld&timeout=%d&limit=64"
			 "&events=DeviceConnected,DeviceDisconnected,StateChanged,RemoteIndexUpdated,ItemFinished,DownloadProgress"
			 ",FolderScanProgress",
			 events->since, seconds);
	const http_req_t request = {.extra_headers = events->headers, .no_redirect = true,
								.watch_fd = watch_events, .watch_context = events};
	char *body;
	if (!http_request(url, &request, &body, NULL, 64 * 1024, seconds + 2, NULL)) {
		return false;
	}
	json_doc_t doc;
	bool parsed = json_parse(body, &doc);
	bool valid = parsed && json_root(&doc) >= 0 && doc.toks[json_root(&doc)].type == JSON_ARRAY;
	if (valid) {
		int root = json_root(&doc);
		int count = json_len(&doc, root);
		if (count > 0) {
			long id = json_obj_long(&doc, json_at(&doc, root, count - 1), "id", -1);
			valid = id > events->since;
			pthread_mutex_lock(&lock);
			if (events->epoch == monitor_epoch && valid) {
				record_event_paths(&doc, root, events);
			}
			pthread_mutex_unlock(&lock);
			events->since = valid ? id : 0;
		}
	}
	if (parsed) {
		json_free(&doc);
	}
	free(body);
	return valid;
}

static void *monitor_daemon(void *unused) {
	(void)unused;
	event_request_t events = {0};
	pthread_mutex_lock(&lock);
	while (!shutting_down) {
		if (control_requested || probe_requested) {
			control_requested = false;
			probe_requested = false;
			pthread_mutex_unlock(&lock);
			supervise(true);
			pthread_mutex_lock(&lock);
			continue;
		}
		if (!monitoring) {
			pthread_cond_wait(&monitor_wake, &lock);
			continue;
		}
		if (events.epoch != monitor_epoch) {
			events.epoch = monitor_epoch;
			events.since = 0;
			memcpy(events.headers, api_headers, sizeof(events.headers));
		}
		syncthing_peer_t peer = active_peer;
		pthread_mutex_unlock(&lock);
		syncthing_status_t live = read_progress(&peer, events.headers);
		pthread_mutex_lock(&lock);
		if (events.epoch != monitor_epoch) {
			continue;
		}
		if (starting && live == SYNCTHING_CURRENT) {
			// Give the source a normal progress window to send its
			// receipt even when the initial scan finds no other changes.
			note_progress(monotonic_seconds());
		}
		syncthing_status_t progress = sync_progress(live);
		atomic_store(&status, progress);
		bool confirming = progress == SYNCTHING_INDEXING ||
						  (progress == SYNCTHING_SYNCING && observed_generation[0]);
		pthread_mutex_unlock(&lock);
		bool received = wait_for_events(&events, confirming ? 1 : 30);
		pthread_mutex_lock(&lock);
		if (events.epoch == monitor_epoch) {
			// Let bursts of completed items accumulate before requesting
			// folder status again. Explicit actions can interrupt this wait.
			struct timespec next;
			clock_gettime(CLOCK_REALTIME, &next);
			if (received) {
				next.tv_nsec += 250000000;
				if (next.tv_nsec >= 1000000000) {
					next.tv_sec++;
					next.tv_nsec -= 1000000000;
				}
			} else {
				delta_valid = false;
				next.tv_sec++;
			}
			pthread_cond_timedwait(&monitor_wake, &lock, &next);
		}
	}
	pthread_mutex_unlock(&lock);
	return NULL;
}

bool syncthing_set_enabled(bool on) {
	bool previous = syncthing_enabled();
	config_set_bool("syncthing", "enabled", on);
	if (!config_save()) {
		config_set_bool("syncthing", "enabled", previous);
		return false;
	}
	request_control();
	return true;
}

syncthing_status_t syncthing_status(void) {
	return atomic_load(&status);
}

void syncthing_sync_now(void) {
	atomic_store(&manual_sync, true);
	pthread_mutex_lock(&lock);
	control_requested = true;
	start_monitor_locked();
	if (event_socket >= 0) {
		shutdown(event_socket, SHUT_RDWR);
	}
	pthread_cond_signal(&monitor_wake);
	pthread_mutex_unlock(&lock);
}

time_t syncthing_last_sync(void) { return atomic_load(&last_sync); }

bool syncthing_release_card(void) {
	atomic_store(&setup_cancel, true);
	pthread_mutex_lock(&lock);
	bool stopped = stop_locked();
	if (stopped) {
		wake_monitor_locked();
		retry_at = 0;
		retry_delay = 0;
		memory_ready_at = manual_until = 0;
		atomic_store(&manual_sync, false);
		indexing_revision[0] = '\0';
		atomic_store(&indexing, false);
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
	wake_monitor_locked();
	pthread_mutex_unlock(&lock);
}
