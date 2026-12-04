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
#define RETRY_MAX_SECS 120

typedef struct {
	int64_t time;
	char account[65];
	char id[SUBSONIC_ID_SIZE];
	char unconfirmed;
} listen_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static subsonic_profile_t session;
static unsigned revision;
static listen_t outbox[OUTBOX_LIMIT];
static int count;
static char path[544];
static bool storage_ok;
static bool worker_started;
static bool sending;

static bool save_outbox(void) {
	char tmp[sizeof(path) + 10];
	snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
	int fd = mkstemp(tmp);
	if (fd < 0) {
		return false;
	}
	FILE *file = fdopen(fd, "wb");
	if (!file) {
		close(fd);
		unlink(tmp);
		return false;
	}
	bool ok = fwrite(OUTBOX_MAGIC, 1, sizeof(OUTBOX_MAGIC), file) == sizeof(OUTBOX_MAGIC) &&
			  fwrite(outbox, sizeof(*outbox), (size_t)count, file) == (size_t)count && fflush(file) == 0 &&
			  fsync(fd) == 0;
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
			outbox[count++] = entry;
		}
	}
	fclose(file);
	if (!ok) {
		count = 0;
	}
	return ok;
}

void subsonic_session_init(const char *settings_path) {
	if (settings_path && strlen(settings_path) + sizeof(".subsonic-listens") <= sizeof(path)) {
		snprintf(path, sizeof(path), "%s.subsonic-listens", settings_path);
		storage_ok = load_outbox();
	}
}

typedef struct {
	listen_t entry;
	unsigned revision;
	bool claimed;
} delivery_t;

static int find_listen(const listen_t *entry) {
	for (int i = 0; i < count; i++) {
		if (outbox[i].time == entry->time && strcmp(outbox[i].account, entry->account) == 0 &&
			strcmp(outbox[i].id, entry->id) == 0) {
			return i;
		}
	}
	return -1;
}

static bool mark_sending(void *user) {
	delivery_t *delivery = user;
	pthread_mutex_lock(&lock);
	int i = find_listen(&delivery->entry);
	if (i >= 0 && !outbox[i].unconfirmed && delivery->revision == revision) {
		// If power is cut after the body leaves, Aurral may already have
		// recorded the play. v3.1.0 does not deduplicate retry timestamps.
		outbox[i].unconfirmed = 1;
		delivery->claimed = save_outbox();
		if (!delivery->claimed) {
			outbox[i].unconfirmed = 0;
		}
	}
	pthread_mutex_unlock(&lock);
	return delivery->claimed;
}

static void remove_listen(int i) {
	memmove(outbox + i, outbox + i + 1, (size_t)(count - i - 1) * sizeof(*outbox));
	count--;
}

static int pending_listen(void) {
	for (int i = 0; session.password[0] && i < count; i++) {
		if (!outbox[i].unconfirmed && strcmp(outbox[i].account, session.account) == 0) {
			return i;
		}
	}
	return -1;
}

static void *report_worker(void *unused) {
	(void)unused;
	pthread_mutex_lock(&lock);
	int retry = 5;
	for (;;) {
		int i = pending_listen();
		if (i < 0) {
			pthread_cond_wait(&changed, &lock);
			retry = 5;
			continue;
		}
		delivery_t delivery = {.entry = outbox[i], .revision = revision};
		subsonic_profile_t profile = session;
		sending = true;
		pthread_mutex_unlock(&lock);

		subsonic_error_t error;
		bool ok = subsonic_scrobble(&profile, delivery.entry.id, delivery.entry.time, mark_sending, &delivery, &error);
		subsonic_clear(&profile, sizeof(profile));

		pthread_mutex_lock(&lock);
		sending = false;
		i = find_listen(&delivery.entry);
		bool rejected = error.status == 429 || error.code == 40 || error.code == 41 || error.code == 50;
		if (i >= 0 && ok) {
			remove_listen(i);
			// A failed save leaves the durable record unconfirmed rather
			// than replaying an already acknowledged listen on reboot.
			save_outbox();
		} else if (i >= 0 && delivery.claimed && rejected) {
			outbox[i].unconfirmed = 0;
			if (!save_outbox()) {
				outbox[i].unconfirmed = 1;
			}
		}

		if (!ok && revision == delivery.revision && (!delivery.claimed || rejected)) {
			struct timespec until;
			clock_gettime(CLOCK_REALTIME, &until);
			until.tv_sec += retry;
			// A new listen does not reset a server outage's backoff.
			while (revision == delivery.revision && pthread_cond_timedwait(&changed, &lock, &until) == 0) {
			}
			retry = retry < RETRY_MAX_SECS / 2 ? retry * 2 : RETRY_MAX_SECS;
		} else {
			retry = 5;
		}
	}
	return NULL;
}

void subsonic_session_set(const subsonic_profile_t *profile) {
	pthread_mutex_lock(&lock);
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
	pthread_mutex_unlock(&lock);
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
				if (outbox[i].unconfirmed && (slot == count || outbox[i].time < outbox[slot].time)) {
					slot = i;
				}
			}
		}
		if (slot < OUTBOX_LIMIT) {
			bool append = slot == count;
			listen_t previous = outbox[slot];
			outbox[slot] = entry;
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
		if (strcmp(outbox[i].account, session.account) == 0) {
			if (outbox[i].unconfirmed) {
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
