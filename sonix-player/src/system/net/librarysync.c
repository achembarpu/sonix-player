#include "librarysync.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/gui/shell/gui.h"
#include "src/system/core/config.h"
#include "src/system/core/sha256.h"
#include "src/system/device/system.h"
#include "src/system/library/library.h"
#include "src/system/library/playlists.h"
#include "src/system/net/http.h"
#include "src/system/net/wifi.h"

#define MANIFEST ".sonix-library-sync.tsv"
#define NEXT ".sonix-library-sync.next"
#define PART ".sonix-library-sync.part"
#define PART_ID ".sonix-library-sync.partial-id"
#define CATALOG_LIMIT (4 * 1024 * 1024)
#define IO_TIMEOUT 5
#define FILE_RETRIES 3

static atomic_bool active, cancelled;

bool library_sync_active(void) { return atomic_load(&active); }
void library_sync_cancel(void) { atomic_store(&cancelled, true); }

static bool write_all(int fd, const char *data, size_t count) {
	while (count) {
		ssize_t n = write(fd, data, count);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			return false;
		}
		data += n;
		count -= (size_t)n;
	}
	return true;
}

static bool read_hash(int fd, sha256_ctx *hash, char *buffer, size_t capacity) {
	ssize_t size;
	while (!atomic_load(&cancelled)) {
		size = read(fd, buffer, capacity);
		if (size < 0 && errno == EINTR) {
			continue;
		}
		if (size <= 0) {
			return size == 0;
		}
		sha256_update(hash, buffer, (size_t)size);
	}
	return false;
}

// Only normal local paths are accepted. Each directory is subsequently opened
// relative to the card descriptor, with symlinks rejected at every component.
static bool path_allowed(const char *name) {
	if (!*name || *name == '/' || strpbrk(name, "\\:\r\t")) {
		return false;
	}
	for (const char *component = name; component; ) {
		const char *slash = strchr(component, '/');
		if (!*component || *component == '.' || (slash && slash == component)) {
			return false;
		}
		component = slash ? slash + 1 : NULL;
	}
	return true;
}

static int open_parent(int root, char *path, char **leaf) {
	int dir = dup(root);
	char *part = path;
	char *slash;
	while (dir >= 0 && (slash = strchr(part, '/'))) {
		*slash = '\0';
		if (mkdirat(dir, part, 0755) != 0 && errno != EEXIST) {
			close(dir);
			return -1;
		}
		int child = openat(dir, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		close(dir);
		dir = child;
		part = slash + 1;
	}
	*leaf = part;
	return dir;
}

typedef struct {
	char base[256];
	char auth[160];
	char buffer[32768];
	bool audio_changed;
	char subtree[1025];
} sync_job_t;

typedef enum { BODY_COMPLETE, BODY_INTERRUPTED, BODY_STOPPED } body_result_t;

static bool can_retry(void) {
	if (atomic_load(&cancelled) || !storage_sd_ready()) {
		return false;
	}
	wifi_status_t wifi;
	wifi_get_status(&wifi);
	return wifi.state == WIFI_STATE_CONNECTED;
}

static body_result_t copy_body(http_stream_t *stream, int fd, long long *remaining, sha256_ctx *hash,
							   sync_job_t *job) {
	while (*remaining && !atomic_load(&cancelled) && storage_sd_ready()) {
		int want = *remaining > (long long)sizeof(job->buffer) ? (int)sizeof(job->buffer) : (int)*remaining;
		int size = http_stream_read(stream, job->buffer, want);
		if (size <= 0) {
			return BODY_INTERRUPTED;
		}
		if (!write_all(fd, job->buffer, (size_t)size)) {
			return BODY_STOPPED;
		}
		sha256_update(hash, job->buffer, (size_t)size);
		*remaining -= size;
	}
	return *remaining == 0 && !atomic_load(&cancelled) ? BODY_COMPLETE : BODY_STOPPED;
}

static bool track_in_place(int dir, const char *leaf, off_t size, const char *digest, sync_job_t *job) {
	int fd = openat(dir, leaf, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	struct stat info;
	sha256_ctx hash;
	char actual[65];
	sha256_init(&hash);
	bool ok = fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size == size &&
			  read_hash(fd, &hash, job->buffer, sizeof(job->buffer));
	sha256_final_hex(&hash, actual);
	close(fd);
	return ok && !strcmp(actual, digest);
}

static bool catalog_file(int root, const char *path, const char *digest, off_t size, sync_job_t *job, bool *published) {
	char relative[1025], *leaf;
	snprintf(relative, sizeof(relative), "%s", path);
	int dir = open_parent(root, relative, &leaf);
	if (dir < 0) {
		return false;
	}
	if (track_in_place(dir, leaf, size, digest, job)) {
		close(dir);
		return true;
	}
	char partial_id[65];
	int id = openat(root, PART_ID, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	bool same_partial = id >= 0 && read(id, partial_id, sizeof(partial_id)) == 64 && !memcmp(partial_id, digest, 64);
	if (id >= 0) {
		close(id);
	}
	if (!same_partial) {
		unlinkat(root, PART, 0);
		id = openat(root, PART_ID, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
		bool written = id >= 0 && write_all(id, digest, 64) && fsync(id) == 0;
		if (id >= 0) {
			close(id);
		}
		if (!written) {
			close(dir);
			return false;
		}
	}
	int fd = openat(root, PART, O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
	struct stat info;
	off_t offset = fd >= 0 && fstat(fd, &info) == 0 && S_ISREG(info.st_mode) ? info.st_size : -1;
	bool ok = false;
	if (offset > size && ftruncate(fd, 0) == 0) {
		offset = 0;
	}
	if (offset < 0 || offset > size || atomic_load(&cancelled)) {
		goto done;
	}
	sha256_ctx hash;
	sha256_init(&hash);
	if (offset && !read_hash(fd, &hash, job->buffer, sizeof(job->buffer))) {
		goto done;
	}
	bool was_stalled = false;
	for (int attempt = 0; offset < size; ++attempt) {
		char url[336], headers[360], expected[96], validator[68];
		snprintf(url, sizeof(url), "%s/file/%s", job->base, digest);
		snprintf(validator, sizeof(validator), "\"%s\"", digest);
		if (offset) {
			snprintf(headers, sizeof(headers), "%sRange: bytes=%lld-\r\nIf-Range: %s\r\n", job->auth,
					 (long long)offset, validator);
		} else {
			snprintf(headers, sizeof(headers), "%s", job->auth);
		}
		http_stream_t stream;
		http_file_reply_t reply;
		long long remaining = size - offset;
		body_result_t body = BODY_STOPPED;
		if (http_file_get(&stream, url, headers, IO_TIMEOUT, &reply)) {
			snprintf(expected, sizeof(expected), "bytes %lld-%lld/%lld", (long long)offset, (long long)size - 1,
					 (long long)size);
			bool valid = !strcmp(validator, reply.etag) && reply.length == remaining &&
						 (offset ? reply.status == 206 && !strcmp(expected, reply.range) : reply.status == 200);
			body = valid ? copy_body(&stream, fd, &remaining, &hash, job) : BODY_STOPPED;
			http_stream_close(&stream);
		} else if (reply.status <= 0) {
			body = BODY_INTERRUPTED;
		}
		if (body == BODY_COMPLETE) {
			break;
		}
		bool stalled = remaining == size - offset;
		if (attempt == FILE_RETRIES || body != BODY_INTERRUPTED || (stalled && was_stalled) || !can_retry()) {
			goto done;
		}
		// Keep the open file and hash while the link is up. A dead connection
		// gets at most one retry without progress, even after a saved partial.
		was_stalled = stalled;
		offset = size - remaining;
	}
	char actual[65];
	sha256_final_hex(&hash, actual);
	if (strcmp(actual, digest)) {
		ok = false;
		unlinkat(root, PART, 0);
		goto done;
	}
	*published = !atomic_load(&cancelled) && storage_sd_ready() && fsync(fd) == 0 &&
				 renameat(root, PART, dir, leaf) == 0;
	if (*published) {
		unlinkat(root, PART_ID, 0);
		ok = fsync(dir) == 0;
	}
done:
	if (fd >= 0) {
		close(fd);
	}
	close(dir);
	return ok;
}

#define ROW_SIZE 1152

static bool row_read(FILE *fp, char line[ROW_SIZE]) {
	if (!fgets(line, ROW_SIZE, fp)) {
		line[0] = '\0';
		return feof(fp) != 0;
	}
	char *end = strchr(line, '\n');
	if (end) {
		*end = '\0';
	}
	return end != NULL;
}

static void note_audio(sync_job_t *job, const char *path) {
	if (!job->audio_changed) {
		snprintf(job->subtree, sizeof(job->subtree), "%s", path);
		char *end = strrchr(job->subtree, '/');
		if (end) {
			*end = '\0';
		} else {
			job->subtree[0] = '\0';
		}
	} else {
		size_t len = strlen(job->subtree);
		while (len && (strncmp(path, job->subtree, len) || path[len] != '/')) {
			char *slash = strrchr(job->subtree, '/');
			len = slash ? (size_t)(slash - job->subtree) : 0;
			job->subtree[len] = '\0';
		}
	}
	job->audio_changed = true;
}

static bool reconcile(int root, FILE *applied, FILE *next, sync_job_t *job) {
	char line[ROW_SIZE], previous[1028] = "", old[ROW_SIZE];
	rewind(applied);
	rewind(next);
	if (!row_read(applied, old)) {
		return false;
	}
	while (row_read(next, line)) {
		if (!line[0]) {
			return feof(next) != 0;
		}
		if (line[1] != '\t' || (line[0] != 'A' && line[0] != 'P')) {
			return false;
		}
		char *relative = line + 2;
		char *tab = strchr(relative, '\t');
		char *digest = tab ? tab + 1 : NULL;
		char *size_text = digest ? strchr(digest, '\t') : NULL;
		if (!size_text || size_text - digest != 64) {
			return false;
		}
		// Check the key independently of its digest, so each path appears once.
		char key[1028];
		if ((size_t)(tab - line) >= sizeof(key) || (size_t)(tab - relative) > 1024) {
			return false;
		}
		memcpy(key, line, (size_t)(tab - line));
		key[tab - line] = '\0';
		if (strcmp(previous, key) >= 0) {
			return false;
		}
		strcpy(previous, key);
		while (old[0] && strncmp(old, line, (size_t)(tab - line) + 1) < 0) {
			if (!row_read(applied, old)) {
				return false;
			}
		}
		bool unchanged = !strcmp(line, old);
		*tab = '\0';
		*size_text++ = '\0';
		char *end;
		errno = 0;
		long long size = strtoll(size_text, &end, 10);
		bool playlist = !strncmp(relative, "_sonix_playlists/", sizeof("_sonix_playlists/") - 1);
		if (errno || end == size_text || *end || size < 0 || size > 0xffffffffLL || !path_allowed(relative) ||
			playlist != (line[0] == 'P') || strspn(digest, "0123456789abcdef") != 64) {
			return false;
		}
		if (!unchanged) {
			bool published = false;
			bool ok = !atomic_load(&cancelled) && catalog_file(root, relative, digest, size, job, &published);
			if (published && !playlist) {
				note_audio(job, relative);
			}
			if (!ok) {
				return false;
			}
		}
	}
	return false;
}

static const char *sync_card(int root, sync_job_t *job) {
	int saved = openat(root, MANIFEST, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	struct stat info;
	sha256_ctx hash;
	sha256_init(&hash);
	if (saved < 0 || fstat(saved, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size > CATALOG_LIMIT ||
		!read_hash(saved, &hash, job->buffer, sizeof(job->buffer))) {
		if (saved >= 0) {
			close(saved);
		}
		return "Prepare this card for library sync on the Mac";
	}
	char current[65], url[272], headers[256];
	sha256_final_hex(&hash, current);
	snprintf(url, sizeof(url), "%s/manifest", job->base);
	snprintf(headers, sizeof(headers), "%sIf-None-Match: \"%s\"\r\n", job->auth, current);
	http_stream_t stream;
	http_file_reply_t reply;
	bool reached = http_file_get(&stream, url, headers, IO_TIMEOUT, &reply);
	if (!reached && reply.status <= 0 && can_retry()) {
		reached = http_file_get(&stream, url, headers, IO_TIMEOUT, &reply);
	}
	if (!reached) {
		close(saved);
		return reply.status == 304 ? "Library is up to date" : "Cannot reach the library source";
	}
	int staging = openat(root, NEXT, O_RDWR | O_CREAT | O_TRUNC | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
	sha256_init(&hash);
	long long remaining = reply.length;
	bool ok = staging >= 0 && reply.status == 200 && remaining > 0 && remaining <= CATALOG_LIMIT &&
			  copy_body(&stream, staging, &remaining, &hash, job) == BODY_COMPLETE;
	http_stream_close(&stream);
	char actual[65], validator[68];
	sha256_final_hex(&hash, actual);
	snprintf(validator, sizeof(validator), "\"%s\"", actual);
	FILE *applied = fdopen(saved, "r");
	FILE *next = staging < 0 ? NULL : fdopen(staging, "r+");
	ok = ok && applied && next && !strcmp(reply.etag, validator) && reconcile(root, applied, next, job) &&
		 fsync(staging) == 0 && renameat(root, NEXT, root, MANIFEST) == 0 && fsync(root) == 0;
	if (applied) fclose(applied); else close(saved);
	if (next) fclose(next); else if (staging >= 0) close(staging);
	unlinkat(root, NEXT, 0);
	return ok ? "Library sync complete" : "Library sync interrupted. Try again";
}

static void *run(void *arg) {
	sync_job_t *job = arg;
	char card_path[512], scope[1600];
	snprintf(card_path, sizeof(card_path), "%s", storage_sd_root());
	int card = open(card_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	bool fresh = card >= 0 && mkdirat(card, OFFLINE_MUSIC_DIR, 0755) == 0;
	int root = card < 0 ? -1 : openat(card, OFFLINE_MUSIC_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fresh && root >= 0) {
		int seed = openat(root, MANIFEST, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (seed >= 0) close(seed);
	}
	const char *result = root >= 0 ? sync_card(root, job) : "Library card is unavailable";
	if (root >= 0) close(root);
	if (card >= 0) close(card);
	if (job->audio_changed && !atomic_load(&cancelled) && storage_sd_ready()) {
		snprintf(scope, sizeof(scope), "%s/%s%s%s", card_path, OFFLINE_MUSIC_DIR, job->subtree[0] ? "/" : "",
				 job->subtree);
		library_refresh_after_sync(card_path, scope, NULL);
	}
	free(job);
	if (!atomic_load(&cancelled)) {
		gui_notify_popup(result);
	}
	atomic_store(&active, false);
	return NULL;
}

void library_sync_start(void) {
	if (library_sync_active()) {
		gui_notify_popup("Library sync is running");
		return;
	}
	if (!storage_sd_ready() || !storage_sd_writable()) {
		gui_notify_popup("Insert a writable microSD card");
		return;
	}
	const char *base = config_get("library_sync", "url", "");
	const char *token = config_get("library_sync", "token", "");
	size_t len = strlen(base), token_length = strlen(token);
	if (len < 9 || len >= sizeof(((sync_job_t *)0)->base) || strncmp(base, "https://", 8) ||
		strpbrk(base + 8, "/?#@ \r\n\t") || token_length < 32 || token_length > 128 || strpbrk(token, " \r\n\t")) {
		gui_notify_popup("Configure a library sync source first");
		return;
	}
	if (atomic_exchange(&active, true)) {
		return;
	}
	atomic_store(&cancelled, false);
	sync_job_t *job = calloc(1, sizeof(*job));
	pthread_t worker;
	if (job) {
		snprintf(job->base, sizeof(job->base), "%s", base);
		snprintf(job->auth, sizeof(job->auth), "Authorization: Bearer %s\r\n", token);
		if (pthread_create(&worker, NULL, run, job) == 0) {
			pthread_detach(worker);
			gui_notify_popup("Syncing library…");
			return;
		}
	}
	free(job);
	atomic_store(&active, false);
	gui_notify_popup("Could not start library sync");
}
