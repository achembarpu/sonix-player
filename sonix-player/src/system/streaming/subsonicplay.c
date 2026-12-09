#include "subsonicplay.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "src/gui/shell/gui.h"
#include "src/system/audio/audio.h"
#include "src/system/core/lang.h"
#include "src/system/decode/growfile.h"
#include "src/system/decode/mp4.h"
#include "src/system/device/system.h"
#include "src/system/playback/device_state.h"
#include "src/system/streaming/streamturn.h"
#include "subsonicsession.h"

#define CACHE_NAME "subsonic-stream"
#define CACHE_PART "/.local/" CACHE_NAME "/"
#define FILE_LIMIT (512L * 1024 * 1024)
#define MP4_FOOTER_LIMIT (256L * 1024)
#define MIN_PREBUFFER (32L * 1024)

typedef struct {
	char path[512];
	double position;
	int duration;
	subsonic_profile_t profile;
	char id[SUBSONIC_ID_SIZE];
	unsigned generation;
} job_t;

typedef struct {
	char path[512];
	char error[192];
	double position;
	unsigned generation;
} result_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t available = PTHREAD_COND_INITIALIZER;
static bool worker_started;
static bool queued;
static bool waiting;
static bool busy;
static unsigned generation;
static job_t next_job;
static int active_fd = -1, index_fd = -1;
static char requested_path[512], ready_path[512], failed_path[512];

static subsonic_item_t *tracks;
static int track_count;
static unsigned queue_number;
static char queue_dir[472], queue_account[65];

// The mount path is selected by storage. Refuse symlinks below it so a card
// cannot redirect temporary audio or boot cleanup into another directory.
static int cache_open(const char *root, bool create) {
	if (!root || !root[0]) {
		return -1;
	}
	int card = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (card < 0) {
		return -1;
	}
	const int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
	if (create && mkdirat(card, ".local", 0755) != 0 && errno != EEXIST) {
		close(card);
		return -1;
	}
	int local = openat(card, ".local", flags);
	close(card);
	if (local < 0) {
		return -1;
	}
	if (create && mkdirat(local, CACHE_NAME, 0700) != 0 && errno != EEXIST) {
		close(local);
		return -1;
	}
	int cache = openat(local, CACHE_NAME, flags);
	close(local);
	return cache;
}

static int cache_open_for_file(const char *path, const char **name) {
	const char *slash = strrchr(path, '/');
	size_t prefix = sizeof(CACHE_PART) - 1;
	if (!slash || (size_t)(slash + 1 - path) <= prefix ||
		memcmp(slash + 1 - prefix, CACHE_PART, prefix) != 0) {
		return -1;
	}
	char root[512];
	size_t root_len = (size_t)(slash + 1 - path) - prefix;
	if (root_len >= sizeof(root)) {
		return -1;
	}
	memcpy(root, path, root_len);
	root[root_len] = '\0';
	*name = slash + 1;
	return cache_open(root, false);
}

static void remove_cached(const char *path) {
	const char *name;
	int cache = cache_open_for_file(path, &name);
	if (cache >= 0) {
		unlinkat(cache, name, 0);
		close(cache);
	}
}

bool subsonic_play_owns(const char *path) { return path && strstr(path, CACHE_PART) != NULL; }

static const subsonic_item_t *lookup(const char *path) {
	if (!tracks || strncmp(path, queue_dir, strlen(queue_dir)) != 0) {
		return NULL;
	}
	unsigned serial, index;
	const char *leaf = path + strlen(queue_dir);
	if (sscanf(leaf, "%8x-%3u.", &serial, &index) != 2 || serial != queue_number || index >= (unsigned)track_count) {
		return NULL;
	}
	char expected[32];
	snprintf(expected, sizeof(expected), "%08x-%03u.%s", serial, index, subsonic_extension(&tracks[index]));
	return strcmp(leaf, expected) == 0 ? &tracks[index] : NULL;
}

void subsonic_play_metadata(const char *path, song_metadata_t *metadata) {
	if (!subsonic_play_owns(path)) {
		return;
	}
	pthread_mutex_lock(&lock);
	const subsonic_item_t *item = lookup(path);
	if (item) {
		snprintf(metadata->title, sizeof(metadata->title), "%s", item->title);
		snprintf(metadata->artist, sizeof(metadata->artist), "%s", item->artist);
		snprintf(metadata->album, sizeof(metadata->album), "%s", item->album);
	}
	pthread_mutex_unlock(&lock);
}

bool subsonic_play_identity(const char *path, char id[SUBSONIC_ID_SIZE], char account[65], int *duration) {
	if (!subsonic_play_owns(path)) {
		return false;
	}
	pthread_mutex_lock(&lock);
	const subsonic_item_t *item = lookup(path);
	if (item) {
		if (id) {
			memcpy(id, item->id, sizeof(item->id));
		}
		if (account) {
			memcpy(account, queue_account, sizeof(queue_account));
		}
		if (duration) {
			*duration = item->duration;
		}
	}
	pthread_mutex_unlock(&lock);
	return item != NULL;
}

static void cancel_locked(void) {
	generation++;
	queued = waiting = false;
	subsonic_clear(&next_job, sizeof(next_job));
	requested_path[0] = '\0';
	if (active_fd >= 0) {
		if (ready_path[0]) {
			memcpy(failed_path, ready_path, sizeof(failed_path));
		}
		shutdown(active_fd, SHUT_RDWR);
	}
	if (index_fd >= 0) {
		shutdown(index_fd, SHUT_RDWR);
	}
	if (ready_path[0]) {
		remove_cached(ready_path);
		ready_path[0] = '\0';
	}
}

void subsonic_play_cancel_except(const char *path) {
	pthread_mutex_lock(&lock);
	if (requested_path[0] && (!path || strcmp(requested_path, path) != 0)) {
		cancel_locked();
	}
	pthread_mutex_unlock(&lock);
}

static void abandon(void) { subsonic_play_cancel_except(NULL); }

bool subsonic_play_waiting(void) {
	pthread_mutex_lock(&lock);
	bool value = waiting;
	pthread_mutex_unlock(&lock);
	return value;
}

bool subsonic_play_failed(const char *path) {
	pthread_mutex_lock(&lock);
	bool value = strcmp(failed_path, path) == 0;
	pthread_mutex_unlock(&lock);
	return value;
}

void subsonic_play_decode_failed(const char *path) {
	if (!subsonic_play_owns(path)) {
		return;
	}
	pthread_mutex_lock(&lock);
	bool current_file = strcmp(ready_path, path) == 0;
	if (current_file) {
		cancel_locked();
		snprintf(failed_path, sizeof(failed_path), "%s", path);
	}
	pthread_mutex_unlock(&lock);
	if (current_file) {
		gui_notify_popup("subsonic_bad_audio");
	}
}

bool subsonic_play_network_wanted(void) {
	pthread_mutex_lock(&lock);
	bool value = queued || busy;
	pthread_mutex_unlock(&lock);
	return value;
}

static bool current(const job_t *job) {
	pthread_mutex_lock(&lock);
	bool value = job->generation == generation;
	pthread_mutex_unlock(&lock);
	return value;
}

static void show_result(void *arg) {
	result_t *result = arg;
	pthread_mutex_lock(&lock);
	bool applicable = result->generation == generation;
	if (applicable) {
		waiting = false;
	}
	bool ready = applicable && strcmp(ready_path, result->path) == 0;
	pthread_mutex_unlock(&lock);
	if (applicable && result->error[0]) {
		gui_notify_popup(result->error);
		char playing[512];
		audio_get_current_file(playing, sizeof(playing));
		if (strcmp(playing, result->path) == 0) {
			audio_stop();
		}
	} else if (ready) {
		device_state_resume_prepared(result->path, result->position);
	}
	free(result);
}

static void post_result(const job_t *job, const char *error) {
	result_t *result = calloc(1, sizeof(*result));
	if (result) {
		memcpy(result->path, job->path, sizeof(result->path));
		result->position = job->position;
		result->generation = job->generation;
		if (error) {
			snprintf(result->error, sizeof(result->error), "%s", error);
		}
		if (gui_post(show_result, result)) {
			return;
		}
		free(result);
	}
	pthread_mutex_lock(&lock);
	if (job->generation == generation) {
		waiting = false;
	}
	pthread_mutex_unlock(&lock);
}

typedef struct {
	const job_t *job;
	int *fd;
} socket_watch_t;

static bool watch_socket(int fd, void *context) {
	socket_watch_t *watch = context;
	pthread_mutex_lock(&lock);
	bool allowed = fd < 0 || watch->job->generation == generation;
	if (allowed) {
		*watch->fd = fd;
	}
	pthread_mutex_unlock(&lock);
	return allowed;
}

// Fetch only the bounded tail containing the index. Keep it separate from
// the sequential file so a reader can never see holes as downloaded audio,
// and FAT need not zero-fill the original file out to the end of the track.
static int fetch_mp4_index(const job_t *job, const http_stream_t *stream, long start, int cache, const char *name,
						  mp4_stream_layout_t *layout) {
	if (!stream->accepts_ranges || !stream->last_modified[0] || start >= stream->content_length ||
		stream->content_length - start > MP4_FOOTER_LIMIT) {
		return -1;
	}

	char scratch[64];
	snprintf(scratch, sizeof(scratch), ".%s.index", name);
	int fd = openat(cache, scratch, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0) {
		return -1;
	}
	if (unlinkat(cache, scratch, 0) != 0) {
		close(fd);
		return -1;
	}

	http_stream_t tail;
	http_file_range_t range = {.start = start, .original = stream};
	socket_watch_t watch = {.job = job, .fd = &index_fd};
	if (!subsonic_stream_range(&job->profile, job->id, &tail, watch_socket, &watch, &range)) {
		close(fd);
		return -1;
	}

	struct timespec begun;
	clock_gettime(CLOCK_MONOTONIC, &begun);
	long remaining = tail.content_length;
	while (remaining > 0 && current(job)) {
		char chunk[8192];
		int want = remaining < (long)sizeof(chunk) ? (int)remaining : (int)sizeof(chunk);
		int n = http_stream_read(&tail, chunk, want);
		if (n <= 0 || write(fd, chunk, (size_t)n) != n) {
			break;
		}
		remaining -= n;
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec - begun.tv_sec >= 2) {
			break;
		}
	}
	http_stream_close(&tail);

	if (remaining == 0) {
		*layout = mp4_stream_layout(fd, start, stream->content_length, stream->content_length);
		if (layout->index_end > 0) {
			return fd;
		}
	}
	close(fd);
	return -1;
}

static const char *transfer(const job_t *job, http_stream_t *stream, int fd, int cache, const char *name,
							bool *retry) {
	const char *suffix = strrchr(job->path, '.');
	long total = stream->content_length;
	bool progressive = total > 0 && job->position <= 0 && (!strcmp(suffix, ".flac") || !strcmp(suffix, ".mp3"));
	bool mp4 = total > 0 && job->position <= 0 && !strcmp(suffix, ".m4a");
	// Cold resume can seek anywhere, so let it use the complete file.
	long estimated = job->duration > 0 ? total / job->duration * 3 : STREAM_PREBUFFER;
	long floor = mp4 ? MIN_PREBUFFER : STREAM_PREBUFFER;
	long head = estimated > floor ? estimated : floor;
	if (head > 8 * 1024 * 1024) {
		head = 8 * 1024 * 1024;
	}
	bool follow = false;
	int footer = -1;

	long done = 0;
	bool announced = false;
	bool framed_end = false;
	bool interrupted = false;
	const char *error = NULL;
	while ((!total || done < total) && current(job)) {
		char bytes[32 * 1024];
		int want = total && total - done < (long)sizeof(bytes) ? (int)(total - done) : (int)sizeof(bytes);
		int n = http_stream_read(stream, bytes, want);
		if (!n && stream->chunk_done && done > 0) {
			framed_end = true;
			break;
		}
		if (n <= 0) {
			interrupted = !announced && !progressive;
			error = tr("subsonic_stream_interrupted");
			break;
		}
		if (n > FILE_LIMIT - done) {
			error = tr("subsonic_track_large");
			break;
		}
		if (write(fd, bytes, (size_t)n) != n) {
			error = tr("subsonic_card_failed");
			break;
		}
		done += n;
		if (follow) {
			growfile_progress(job->path, done);
		}
		if (!announced && done >= head && done < total && (progressive || mp4)) {
			mp4_stream_layout_t layout = {0};
			long footer_start = 0;
			bool ready = progressive;
			if (mp4) {
				layout = mp4_stream_layout(fd, 0, done, total);
				if (layout.index_end > 0) {
					ready = done - layout.index_end >= head;
				} else if (layout.media_end > 0) {
					footer_start = layout.media_end;
					footer = fetch_mp4_index(job, stream, footer_start, cache, name, &layout);
					ready = footer >= 0;
					mp4 = ready; // A rejected range falls back to one complete transfer.
				}
			}
			if (!ready || !current(job)) {
				continue;
			}
			growfile_announce(job->path, total);
			if (mp4) {
				growfile_mp4_index(job->path, layout.index_start, layout.index_end, footer, footer_start);
			}
			growfile_progress(job->path, done);
			follow = true;
			pthread_mutex_lock(&lock);
			bool still_wanted = job->generation == generation;
			if (still_wanted) {
				memcpy(ready_path, job->path, sizeof(ready_path));
			}
			pthread_mutex_unlock(&lock);
			if (still_wanted) {
				announced = true;
				post_result(job, NULL);
			}
		}
	}
	if (close(fd) != 0 && !error) {
		error = tr("subsonic_card_failed");
	}

	pthread_mutex_lock(&lock);
	bool still_wanted = job->generation == generation;
	bool complete = still_wanted && (framed_end || (total > 0 && done == total)) && !error;
	if (complete) {
		memcpy(ready_path, job->path, sizeof(ready_path));
	} else if (still_wanted) {
		ready_path[0] = '\0';
	}
	pthread_mutex_unlock(&lock);
	if (!complete) {
		bool discarded = unlinkat(cache, name, 0) == 0 || errno == ENOENT;
		// A stalled download can retry before a decoder consumes the file.
		if (retry) {
			*retry = interrupted && still_wanted && discarded;
		}
	}
	if (follow) {
		growfile_finish(job->path, complete);
	}
	if (footer >= 0) {
		close(footer);
	}
	if (complete && !announced) {
		post_result(job, NULL);
	}
	return error;
}

static const char *download_once(job_t *job, subsonic_error_t *response, bool *retry) {
	http_stream_t stream;
	if (!current(job)) {
		return NULL;
	}
	socket_watch_t watch = {.job = job, .fd = &active_fd};
	if (!subsonic_stream(&job->profile, job->id, &stream, response, watch_socket, &watch)) {
		return response->text;
	}

	const char *error = NULL;
	if (current(job)) {
		if (stream.content_length > FILE_LIMIT) {
			error = tr("subsonic_track_large");
		} else {
			const char *name;
			int cache = cache_open_for_file(job->path, &name);
			int fd = cache < 0 ? -1 : openat(cache, name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
			error = fd < 0 ? tr("subsonic_card_failed") : transfer(job, &stream, fd, cache, name, retry);
			if (cache >= 0) {
				close(cache);
			}
		}
	}
	http_stream_close(&stream);
	return error;
}

static void download(job_t *job) {
	streamturn_acquire();
	subsonic_error_t response;
	bool retry = false;
	const char *error = download_once(job, &response, &retry);
	if (retry && current(job)) {
		fprintf(stderr, "subsonic: retrying interrupted audio before playback\n");
		error = download_once(job, &response, NULL);
	}
	streamturn_release();
	pthread_mutex_lock(&lock);
	bool failed = error && job->generation == generation;
	if (failed) {
		snprintf(failed_path, sizeof(failed_path), "%s", job->path);
	}
	pthread_mutex_unlock(&lock);
	if (failed) {
		fprintf(stderr, "subsonic: transfer failed (HTTP %d, API %d)\n", response.status, response.code);
		post_result(job, error);
	}
}

static void *play_worker(void *unused) {
	(void)unused;
	pthread_mutex_lock(&lock);
	for (;;) {
		while (!queued) {
			pthread_cond_wait(&available, &lock);
		}
		job_t job = next_job;
		subsonic_clear(&next_job, sizeof(next_job));
		queued = false;
		busy = true;
		pthread_mutex_unlock(&lock);
		download(&job);
		subsonic_clear(&job, sizeof(job));
		pthread_mutex_lock(&lock);
		busy = false;
	}
	return NULL;
}

void subsonic_play_init(void) { streamturn_register_abandon(abandon); }

bool subsonic_play_prepare(const char *path, double position) {
	if (!subsonic_play_owns(path)) {
		subsonic_play_cancel_except(path);
		return true;
	}
	pthread_mutex_lock(&lock);
	bool ready = strcmp(ready_path, path) == 0 && access(path, R_OK) == 0;
	pthread_mutex_unlock(&lock);
	if (ready) {
		return true;
	}

	audio_stop();
	streamturn_abandon_all();
	if (!storage_sd_ready() || !storage_sd_writable()) {
		gui_notify_popup("subsonic_need_card");
		return false;
	}

	subsonic_profile_t profile;
	bool connected = subsonic_session_get(&profile);
	pthread_mutex_lock(&lock);
	const subsonic_item_t *item = lookup(path);
	bool matches = connected && strcmp(profile.account, queue_account) == 0;
	if (matches && item && !worker_started) {
		pthread_t thread;
		worker_started = pthread_create(&thread, NULL, play_worker, NULL) == 0;
		if (worker_started) {
			pthread_detach(thread);
		}
	}
	if (matches && item && worker_started) {
		next_job =
			(job_t){.position = position, .duration = item->duration, .profile = profile, .generation = ++generation};
		snprintf(next_job.path, sizeof(next_job.path), "%s", path);
		memcpy(next_job.id, item->id, sizeof(item->id));
		snprintf(requested_path, sizeof(requested_path), "%s", path);
		failed_path[0] = '\0';
		waiting = queued = true;
		pthread_cond_signal(&available);
	}
	bool started = waiting;
	bool found = item != NULL;
	pthread_mutex_unlock(&lock);
	subsonic_clear(&profile, sizeof(profile));
	if (!started) {
		gui_notify_popup(!matches || !found ? "subsonic_reopen" : "subsonic_worker_failed");
	}
	return false;
}

static bool cache_path(char *out, size_t size, const char *root) {
	if (!root || !root[0]) {
		return false;
	}
	int n = snprintf(out, size, "%s%s", root, CACHE_PART);
	return n > 0 && (size_t)n < size;
}

void subsonic_play_card_ready(const char *root) {
	char dir[sizeof(queue_dir)];
	if (!cache_path(dir, sizeof(dir), root)) {
		return;
	}
	int cache = cache_open(root, false);
	if (cache < 0) {
		return;
	}
	DIR *files = fdopendir(cache);
	if (files) {
		size_t dir_len = strlen(dir);
		struct dirent *entry;
		while ((entry = readdir(files))) {
			unsigned serial, index;
			int suffix = 0;
			sscanf(entry->d_name, "%8x-%3u.%n", &serial, &index, &suffix);
			if (suffix == 13 && strlen(entry->d_name + suffix) <= 4) {
				subsonic_item_t item = {0};
				snprintf(item.suffix, sizeof(item.suffix), "%s", entry->d_name + suffix);
				if (subsonic_extension(&item)) {
					pthread_mutex_lock(&lock);
					if (strncmp(requested_path, dir, dir_len) != 0 ||
						strcmp(requested_path + dir_len, entry->d_name) != 0) {
						unlinkat(cache, entry->d_name, 0);
					}
					pthread_mutex_unlock(&lock);
				}
			}
		}
		closedir(files);
	} else {
		close(cache);
	}
}

bool subsonic_play_list(const subsonic_list_t *list, int selected) {
	const char *root = storage_sd_root();
	if (!storage_sd_ready() || !storage_sd_writable()) {
		gui_notify_popup("subsonic_need_card");
		return false;
	}
	char dir[sizeof(queue_dir)];
	if (!cache_path(dir, sizeof(dir), root)) {
		gui_notify_popup("subsonic_card_failed");
		return false;
	}
	int cache = cache_open(root, true);
	if (cache < 0) {
		gui_notify_popup("subsonic_card_failed");
		return false;
	}
	close(cache);

	subsonic_profile_t profile;
	if (!subsonic_session_get(&profile)) {
		gui_notify_popup("subsonic_reopen");
		return false;
	}
	char account[sizeof(profile.account)];
	memcpy(account, profile.account, sizeof(account));
	subsonic_clear(&profile, sizeof(profile));

	subsonic_item_t *items = calloc((size_t)list->count, sizeof(*items));
	char (*paths)[512] = calloc((size_t)list->count, sizeof(*paths));
	const char **pointers = calloc((size_t)list->count, sizeof(*pointers));
	if (!items || !paths || !pointers) {
		free(items);
		free(paths);
		free(pointers);
		gui_notify_popup("subsonic_worker_failed");
		return false;
	}

	pthread_mutex_lock(&lock);
	unsigned serial = queue_number + 1;
	pthread_mutex_unlock(&lock);
	int count = 0, start = -1;
	for (int i = 0; i < list->count; i++) {
		const subsonic_item_t *item = &list->items[i];
		const char *extension = subsonic_extension(item);
		if (!extension) {
			continue;
		}
		if (i == selected) {
			start = count;
		}
		items[count] = *item;
		snprintf(paths[count], sizeof(*paths), "%s%08x-%03u.%s", dir, serial, (unsigned)count, extension);
		pointers[count] = paths[count];
		count++;
	}
	if (start >= 0) {
		pthread_mutex_lock(&lock);
		cancel_locked();
		free(tracks);
		tracks = items;
		items = NULL;
		track_count = count;
		queue_number = serial;
		snprintf(queue_dir, sizeof(queue_dir), "%s", dir);
		memcpy(queue_account, account, sizeof(queue_account));
		pthread_mutex_unlock(&lock);

		device_state_play_list(pointers, count, start);
	} else {
		gui_notify_popup("subsonic_unsupported");
	}
	free(items);
	free(paths);
	free(pointers);
	return start >= 0;
}
