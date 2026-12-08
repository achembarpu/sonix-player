#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "lvgl/lvgl.h"
#include "src/system/audio/audio.h"
#include "src/system/library/playcount.h"
#include "src/system/playback/device_state.h"
#include "src/system/streaming/subsonicplay.h"
#include "src/system/streaming/subsonicsession.h"

static lv_timer_cb_t tick;
static time_t clock_seconds = 1796000123;
static const char *path = "/card/.local/subsonic-stream/00000001-000.flac";
static double position;
static unsigned seek_serial, track_serial;
static int reports;
static bool direct_skip;
static bool direct_counts;

lv_timer_t *lv_timer_create(lv_timer_cb_t cb, uint32_t period, void *user) {
	assert(period == 1000 && !user);
	tick = cb;
	return NULL;
}

int fixture_clock_gettime(clockid_t clock, struct timespec *time) {
	(void)clock;
	*time = (struct timespec){.tv_sec = clock_seconds};
	return 0;
}

time_t fixture_time(time_t *out) {
	assert(!out);
	return clock_seconds;
}

void audio_get_current_file(char *out, size_t size) { snprintf(out, size, "%s", path); }
audio_status_t audio_get_status(void) { return AUDIO_STATUS_PLAYING; }
void audio_get_listening_progress(double *at, double *length, unsigned *seek) {
	*at = position;
	*length = 30;
	*seek = seek_serial;
}
unsigned device_state_play_serial(void) { return track_serial; }

const song_metadata_t *device_state_loaded_metadata(const char **file) {
	static const song_metadata_t tags = {.title = "Title", .artist = "Artist"};
	*file = path;
	return &tags;
}

bool radio_is_active(void) { return false; }
bool audiobook_is_playing(void) { return false; }
bool podcastcache_is_episode(const char *file) {
	(void)file;
	return false;
}
bool subsonic_play_owns(const char *file) { return strstr(file, "/subsonic-stream/") != NULL; }
bool subsonic_play_identity(const char *file, char id[SUBSONIC_ID_SIZE], char account[65], int *duration) {
	if (!subsonic_play_owns(file)) {
		return false;
	}
	strcpy(id, "song:track");
	strcpy(account, "fixture");
	*duration = 30;
	return true;
}

bool subsonic_note_listen(const char *account, const char *id, long long started_ms) {
	assert(strcmp(account, "fixture") == 0 && strcmp(id, "song:track") == 0);
	assert(started_ms > 0);
	reports++;
	return true;
}

void library_note_play(const char *file) { assert(!subsonic_play_owns(file)); }
void gui_notify_popup(const char *text) {
	(void)text;
	assert(!"unexpected popup");
}

bool lastfm_active(void) { return false; }
void lastfm_note_play(const playcount_play_t *play) {
	(void)play;
	assert(!"unexpected Last.fm report");
}
bool listenbrainz_active(void) { return true; }
void listenbrainz_note_play(const playcount_play_t *play) {
	direct_skip = play->skip;
	direct_counts = play->counts;
}

int main(void) {
	playcount_init();
	assert(tick);
	tick(NULL);
	for (int i = 0; i < 25; i++) {
		clock_seconds++;
		position += 0.1; // a stalled stream delivered a fraction of each second
		tick(NULL);
	}
	assert(reports == 0 && direct_skip);

	for (int i = 0; i < 20; i++) {
		clock_seconds++;
		position += 0.5;
		seek_serial++; // a seek moved the progress display, not the audio
		tick(NULL);
	}
	assert(reports == 0 && direct_skip);

	for (int i = 0; i < 16; i++) {
		clock_seconds++;
		position += 1;
		tick(NULL);
	}
	assert(reports == 1 && direct_skip && direct_counts);

	clock_seconds++;
	position = 0;
	seek_serial++;
	tick(NULL);
	for (int i = 0; i < 16; i++) {
		clock_seconds++;
		position += 1;
		tick(NULL);
	}
	assert(reports == 1);

	track_serial++;
	position = 0;
	clock_seconds++;
	tick(NULL);
	for (int i = 0; i < 16; i++) {
		clock_seconds++;
		position += 1;
		tick(NULL);
	}
	assert(reports == 2 && direct_skip);

	path = "/card/local.flac";
	clock_seconds++;
	position = 0;
	tick(NULL);
	assert(!direct_skip);
	return 0;
}
