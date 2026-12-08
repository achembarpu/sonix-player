#include "subsonicsession.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define OUTBOX_LIMIT 128
#define OUTBOX_MAGIC "SONIX-SUBSONIC-1"
#define RETRY_FIRST_SECS 5
#define RETRY_MAX_SECS 120
#define SIGN_IN_MAGIC "SONIX-SUBSONIC-SIGN-IN-1"
#define SIGN_IN_DIR "sonix-subsonic"
#ifndef SUBSONIC_DATA_ROOT
#define SUBSONIC_DATA_ROOT "/usr/data"
#endif

typedef struct {
	int64_t time;
	char account[65];
	char id[SUBSONIC_ID_SIZE];
	char unconfirmed;
} listen_t;

typedef struct {
	listen_t listen;
	// Retry timing is process state; only the listen is kept on disk.
	struct timespec retry_at;
	int retry_secs;
} pending_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t changed_once = PTHREAD_ONCE_INIT;
static pthread_cond_t changed;
static clockid_t retry_clock = CLOCK_REALTIME;
static subsonic_profile_t session;
static unsigned revision;
static pending_t outbox[OUTBOX_LIMIT];
static int count;
static char path[544];
static char sign_in_name[240];
static bool remembered;
static bool storage_ok;
static bool worker_started;
static bool sending;

static void init_changed(void) {
	pthread_condattr_t attr;
	if (pthread_condattr_init(&attr) == 0) {
		if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0) {
			retry_clock = CLOCK_MONOTONIC;
		}
		pthread_cond_init(&changed, &attr);
		pthread_condattr_destroy(&attr);
	} else {
		pthread_cond_init(&changed, NULL);
	}
}

static bool remove_file(const char *file) {
	return unlink(file) == 0 || errno == ENOENT;
}

static int sign_in_directory(bool create) {
	const int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
	int parent = open(SUBSONIC_DATA_ROOT, flags);
	if (parent < 0) {
		return -1;
	}
	if (create && mkdirat(parent, SIGN_IN_DIR, 0700) == 0) {
		if (fsync(parent) != 0) {
			int error = errno;
			close(parent);
			errno = error;
			return -1;
		}
	}
	int dir = openat(parent, SIGN_IN_DIR, flags);
	int error = errno;
	close(parent);
	if (dir < 0) {
		errno = error;
		return -1;
	}
	struct stat st;
	if (fstat(dir, &st) != 0 || st.st_uid != geteuid() || (st.st_mode & 0777) != 0700) {
		close(dir);
		errno = EACCES;
		return -1;
	}
	return dir;
}

static bool read_sign_in(subsonic_profile_t *out) {
	if (!sign_in_name[0]) {
		return false;
	}
	int dir = sign_in_directory(false);
	if (dir < 0) {
		return false;
	}
	int fd = openat(dir, sign_in_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	close(dir);
	if (fd < 0) {
		return false;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
		(st.st_mode & 0777) != 0600 || st.st_nlink != 1) {
		close(fd);
		return false;
	}
	FILE *file = fdopen(fd, "rb");
	if (!file) {
		close(fd);
		return false;
	}
	char magic[sizeof(SIGN_IN_MAGIC)];
	subsonic_profile_t stored = {0};
	bool ok = fread(magic, 1, sizeof(magic), file) == sizeof(magic) &&
			  memcmp(magic, SIGN_IN_MAGIC, sizeof(magic)) == 0 &&
			  fread(&stored, sizeof(stored), 1, file) == 1 && fgetc(file) == EOF && !ferror(file) &&
			  memchr(stored.server, '\0', sizeof(stored.server)) &&
			  memchr(stored.user, '\0', sizeof(stored.user)) &&
			  memchr(stored.password, '\0', sizeof(stored.password)) &&
			  subsonic_profile_create(out, stored.server, stored.user, stored.password);
	fclose(file);
	subsonic_clear(&stored, sizeof(stored));
	return ok;
}

static bool remove_sign_in_file(int dir, const char *name) {
	return unlinkat(dir, name, 0) == 0 || errno == ENOENT;
}

static bool write_sign_in(const subsonic_profile_t *profile) {
	if (!sign_in_name[0]) {
		return profile == NULL;
	}
	int dir = sign_in_directory(profile != NULL);
	if (dir < 0) {
		return profile == NULL && errno == ENOENT;
	}
	char temp[sizeof(sign_in_name) + sizeof(".tmp")];
	snprintf(temp, sizeof(temp), "%s.tmp", sign_in_name);
	bool ok = remove_sign_in_file(dir, temp);
	if (!profile) {
		ok = remove_sign_in_file(dir, sign_in_name) && ok;
	} else if (ok) {
		int fd = openat(dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		FILE *file = fd < 0 ? NULL : fdopen(fd, "wb");
		ok = file != NULL;
		if (file) {
			ok = fwrite(SIGN_IN_MAGIC, 1, sizeof(SIGN_IN_MAGIC), file) == sizeof(SIGN_IN_MAGIC) &&
				 fwrite(profile, sizeof(*profile), 1, file) == 1 && fflush(file) == 0 && fsync(fd) == 0;
			ok = fclose(file) == 0 && ok;
		} else if (fd >= 0) {
			close(fd);
		}
		ok = ok && renameat(dir, temp, dir, sign_in_name) == 0;
		if (!ok) {
			unlinkat(dir, temp, 0);
		}
	}
	if (fsync(dir) != 0) {
		// If we could not make a new sign-in durable, don't silently opt in.
		if (ok && profile) {
			unlinkat(dir, sign_in_name, 0);
		}
		ok = false;
	}
	close(dir);
	return ok;
}

static bool save_outbox(void) {
	char tmp[sizeof(path) + sizeof(".tmp")];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	if (!remove_file(tmp)) {
		return false;
	}
	int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0) {
		return false;
	}
	FILE *file = fdopen(fd, "wb");
	if (!file) {
		close(fd);
		unlink(tmp);
		return false;
	}
	bool ok = fwrite(OUTBOX_MAGIC, 1, sizeof(OUTBOX_MAGIC), file) == sizeof(OUTBOX_MAGIC);
	for (int i = 0; ok && i < count; i++) {
		ok = fwrite(&outbox[i].listen, sizeof(listen_t), 1, file) == 1;
	}
	ok = ok && fflush(file) == 0 && fsync(fd) == 0;
	ok = fclose(file) == 0 && ok;
	if (ok && rename(tmp, path) == 0) {
		char parent[sizeof(path)];
		snprintf(parent, sizeof(parent), "%s", path);
		char *slash = strrchr(parent, '/');
		if (slash) {
			slash[slash == parent ? 1 : 0] = '\0';
		}
		int dir = open(slash ? parent : ".", O_RDONLY | O_DIRECTORY);
		ok = dir >= 0 && fsync(dir) == 0;
		if (dir >= 0) {
			close(dir);
		}
		return ok;
	}
	unlink(tmp);
	return false;
}

static bool load_outbox(void) {
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0) {
		return errno == ENOENT;
	}
	struct stat info;
	if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
		close(fd);
		return false;
	}
	FILE *file = fdopen(fd, "rb");
	if (!file) {
		close(fd);
		return false;
	}
	char magic[sizeof(OUTBOX_MAGIC)];
	bool ok = fread(magic, 1, sizeof(magic), file) == sizeof(magic) && memcmp(magic, OUTBOX_MAGIC, sizeof(magic)) == 0;
	while (ok) {
		listen_t entry;
		size_t bytes = fread(&entry, 1, sizeof(entry), file);
		if (bytes == 0 && feof(file)) {
			break;
		}
		ok = bytes == sizeof(entry) && count < OUTBOX_LIMIT && entry.time > 0 && entry.account[64] == '\0' &&
			 strlen(entry.account) == 64 && memchr(entry.id, '\0', sizeof(entry.id)) && entry.id[0] &&
			 (entry.unconfirmed == 0 || entry.unconfirmed == 1);
		if (ok) {
			outbox[count++] = (pending_t){.listen = entry};
		}
	}
	fclose(file);
	if (!ok) {
		count = 0;
	}
	return ok;
}

typedef struct {
	listen_t entry;
	unsigned revision;
	bool claimed;
} delivery_t;

static int find_listen(const listen_t *entry) {
	for (int i = 0; i < count; i++) {
		const listen_t *listen = &outbox[i].listen;
		if (listen->time == entry->time && strcmp(listen->account, entry->account) == 0 &&
			strcmp(listen->id, entry->id) == 0) {
			return i;
		}
	}
	return -1;
}

static bool mark_sending(void *user) {
	delivery_t *delivery = user;
	pthread_mutex_lock(&lock);
	int i = find_listen(&delivery->entry);
	if (i >= 0 && !outbox[i].listen.unconfirmed && delivery->revision == revision) {
		// If power is cut after the body leaves, Aurral may already have
		// recorded the play. v3.1.0 does not deduplicate retry timestamps.
		outbox[i].listen.unconfirmed = 1;
		delivery->claimed = save_outbox();
		if (!delivery->claimed) {
			outbox[i].listen.unconfirmed = 0;
		}
	}
	pthread_mutex_unlock(&lock);
	return delivery->claimed;
}

static void remove_listen(int i) {
	memmove(outbox + i, outbox + i + 1, (size_t)(count - i - 1) * sizeof(*outbox));
	count--;
}

static struct timespec retry_deadline(int *delay) {
	struct timespec until;
	clock_gettime(retry_clock, &until);
	int seconds = *delay ? *delay : RETRY_FIRST_SECS;
	until.tv_sec += seconds;
	*delay = seconds < RETRY_MAX_SECS / 2 ? seconds * 2 : RETRY_MAX_SECS;
	return until;
}

static bool before(struct timespec a, struct timespec b) {
	return a.tv_sec < b.tv_sec || (a.tv_sec == b.tv_sec && a.tv_nsec < b.tv_nsec);
}

static int pending_listen(struct timespec *wake) {
	struct timespec now;
	clock_gettime(retry_clock, &now);
	for (int i = 0; session.password[0] && i < count; i++) {
		const pending_t *pending = &outbox[i];
		if (pending->listen.unconfirmed || strcmp(pending->listen.account, session.account) != 0) {
			continue;
		}
		if (!before(now, pending->retry_at)) {
			return i;
		}
		if (!wake->tv_sec || before(pending->retry_at, *wake)) {
			*wake = pending->retry_at;
		}
	}
	return -1;
}

static void *report_worker(void *unused) {
	(void)unused;
	pthread_mutex_lock(&lock);
	int server_delay = 0;
	for (;;) {
		struct timespec wake = {0};
		int i = pending_listen(&wake);
		if (i < 0) {
			if (wake.tv_sec) {
				pthread_cond_timedwait(&changed, &lock, &wake);
			} else {
				pthread_cond_wait(&changed, &lock);
			}
			server_delay = 0;
			continue;
		}
		delivery_t delivery = {.entry = outbox[i].listen, .revision = revision};
		subsonic_profile_t profile = session;
		sending = true;
		pthread_mutex_unlock(&lock);

		subsonic_error_t error;
		bool ok = subsonic_scrobble(&profile, delivery.entry.id, delivery.entry.time, mark_sending, &delivery, &error);
		subsonic_clear(&profile, sizeof(profile));

		pthread_mutex_lock(&lock);
		sending = false;
		i = find_listen(&delivery.entry);
		bool same_session = delivery.revision == revision;
		bool server_rejected = error.status == 429 || error.code == 40 || error.code == 41;
		bool listen_rejected = error.code == 50;
		if (i >= 0 && ok) {
			remove_listen(i);
			// A failed save leaves the durable record unconfirmed rather
			// than replaying an already acknowledged listen on reboot.
			save_outbox();
		} else if (i >= 0 && delivery.claimed && (server_rejected || listen_rejected)) {
			pending_t *pending = &outbox[i];
			pending->listen.unconfirmed = 0;
			if (!save_outbox()) {
				pending->listen.unconfirmed = 1;
			} else if (listen_rejected && same_session) {
				// Permission to submit this listen may change. Retry it later
				// while allowing other listens on the account through.
				pending->retry_at = retry_deadline(&pending->retry_secs);
			}
		}

		if (!ok && same_session && (!delivery.claimed || server_rejected)) {
			struct timespec until = retry_deadline(&server_delay);
			// A new listen does not reset a server outage's backoff.
			while (revision == delivery.revision && pthread_cond_timedwait(&changed, &lock, &until) == 0) {
			}
			if (revision != delivery.revision) {
				server_delay = 0;
			}
		} else {
			server_delay = 0;
		}
	}
	return NULL;
}

static void set_session_locked(const subsonic_profile_t *profile) {
	subsonic_clear(&session, sizeof(session));
	if (profile) {
		session = *profile;
		if (storage_ok && !worker_started) {
			pthread_t thread;
			worker_started = pthread_create(&thread, NULL, report_worker, NULL) == 0;
			if (worker_started) {
				pthread_detach(thread);
			}
		}
	}
	revision++;
	pthread_cond_broadcast(&changed);
}

void subsonic_session_init(const char *settings_path) {
	if (!settings_path || strlen(settings_path) + sizeof(SUBSONIC_OUTBOX_SUFFIX) > sizeof(path)) {
		return;
	}
	snprintf(path, sizeof(path), "%s" SUBSONIC_OUTBOX_SUFFIX, settings_path);
	storage_ok = load_outbox();
	const char prefix[] = SUBSONIC_DATA_ROOT "/";
	if (strncmp(settings_path, prefix, sizeof(prefix) - 1) != 0) {
		return;
	}
	const char *leaf = settings_path + sizeof(prefix) - 1;
	if (!*leaf || *leaf == '.' || strchr(leaf, '/') || strlen(leaf) >= sizeof(sign_in_name)) {
		return;
	}
	snprintf(sign_in_name, sizeof(sign_in_name), "%s", leaf);
	subsonic_profile_t profile = {0};
	if (read_sign_in(&profile)) {
		pthread_once(&changed_once, init_changed);
		pthread_mutex_lock(&lock);
		remembered = true;
		set_session_locked(&profile);
		pthread_mutex_unlock(&lock);
	}
	subsonic_clear(&profile, sizeof(profile));
}

bool subsonic_session_set(const subsonic_profile_t *profile, bool remember) {
	pthread_once(&changed_once, init_changed);
	pthread_mutex_lock(&lock);
	bool saved = write_sign_in(remember ? profile : NULL);
	if (saved) {
		remembered = remember && profile;
		set_session_locked(profile);
	}
	pthread_mutex_unlock(&lock);
	return saved;
}

bool subsonic_session_can_remember(void) { return sign_in_name[0] != '\0'; }

bool subsonic_session_remembered(void) {
	pthread_mutex_lock(&lock);
	bool value = remembered;
	pthread_mutex_unlock(&lock);
	return value;
}

bool subsonic_session_reset(void) {
	pthread_once(&changed_once, init_changed);
	pthread_mutex_lock(&lock);
	subsonic_clear(&session, sizeof(session));
	revision++;
	count = 0;
	storage_ok = false;
	bool ok = write_sign_in(NULL);
	remembered = false;
	if (path[0]) {
		char tmp[sizeof(path) + sizeof(".tmp")];
		snprintf(tmp, sizeof(tmp), "%s.tmp", path);
		ok = remove_file(path) && ok;
		ok = remove_file(tmp) && ok;
	}
	pthread_cond_broadcast(&changed);
	pthread_mutex_unlock(&lock);
	return ok;
}

bool subsonic_session_get(subsonic_profile_t *profile) {
	pthread_mutex_lock(&lock);
	*profile = session;
	pthread_mutex_unlock(&lock);
	return profile->password[0] != '\0';
}

bool subsonic_note_listen(const char *account, const char *id, long long started_ms) {
	if (started_ms <= 0) {
		return false;
	}
	listen_t entry = {.time = started_ms};
	snprintf(entry.account, sizeof(entry.account), "%s", account);
	snprintf(entry.id, sizeof(entry.id), "%s", id);
	pthread_mutex_lock(&lock);
	bool ok = false;
	if (find_listen(&entry) >= 0) {
		ok = true;
	} else if (storage_ok && worker_started) {
		int slot = count;
		if (count == OUTBOX_LIMIT && !sending) {
			for (int i = 0; i < count; i++) {
				if (outbox[i].listen.unconfirmed &&
					(slot == count || outbox[i].listen.time < outbox[slot].listen.time)) {
					slot = i;
				}
			}
		}
		if (slot < OUTBOX_LIMIT) {
			bool append = slot == count;
			pending_t previous = outbox[slot];
			outbox[slot] = (pending_t){.listen = entry};
			count += append;
			ok = save_outbox();
			if (!ok) {
				outbox[slot] = previous;
				count -= append;
			}
			pthread_cond_signal(&changed);
		}
	}
	pthread_mutex_unlock(&lock);
	return ok;
}

void subsonic_listen_status(int *pending, int *unconfirmed) {
	*pending = *unconfirmed = 0;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < count; i++) {
		const listen_t *listen = &outbox[i].listen;
		if (strcmp(listen->account, session.account) == 0) {
			if (listen->unconfirmed) {
				(*unconfirmed)++;
			} else {
				(*pending)++;
			}
		}
	}
	pthread_mutex_unlock(&lock);
}

bool subsonic_reporting_busy(void) {
	pthread_mutex_lock(&lock);
	bool busy = sending;
	pthread_mutex_unlock(&lock);
	return busy;
}
