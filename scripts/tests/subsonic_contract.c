#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/decode/growfile.h"
#include "src/system/decode/mp4.h"
#include "src/system/net/http.h"
#include "src/system/net/tailscale.h"
#include "src/system/net/wifi.h"
#include "src/system/streaming/subsonic.h"
#include "src/system/streaming/subsonicplay.h"
#include "src/system/streaming/subsonicsession.h"

#define SONG "song:name%3AArtist%20%26%20Title"
#define SECOND_SONG "song:second"
#define USER "fixture+listener"
#define PASSWORD "fixture-secret"
#define TIME_MS 1796000123000LL

static const char *card_root;
static char paths[3][512];
static char notice[192];
static int resumed;

const char *tr(const char *text) { return text; }
static bool fixture_wifi;
bool wifi_get_enabled(void) { return fixture_wifi; }
bool wifi_get_enabled_or_parked(void) { return fixture_wifi; }
bool wifi_has_default_route(void) { return fixture_wifi; }
bool wifi_interface_address(char *out, size_t size) { (void)out; (void)size; return fixture_wifi; }
const char *storage_sd_root(void) { return card_root; }
bool storage_sd_ready(void) { return true; }
bool storage_sd_writable(void) { return true; }
void audio_stop(void) { subsonic_play_cancel_except(NULL); }
void audio_get_current_file(char *out, size_t size) { snprintf(out, size, "%s", paths[1]); }
void gui_notify_popup(const char *text) { snprintf(notice, sizeof(notice), "%s", text); }

typedef struct {
	void (*call)(void *);
	void *arg;
} posted_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t available = PTHREAD_COND_INITIALIZER;
static posted_t posted;

bool gui_post(void (*call)(void *), void *arg) {
	pthread_mutex_lock(&lock);
	assert(!posted.call);
	posted = (posted_t){call, arg};
	pthread_cond_signal(&available);
	pthread_mutex_unlock(&lock);
	return true;
}

static posted_t take_post(void) {
	struct timespec deadline;
	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += 4;
	pthread_mutex_lock(&lock);
	while (!posted.call) {
		assert(pthread_cond_timedwait(&available, &lock, &deadline) == 0);
	}
	posted_t result = posted;
	posted = (posted_t){0};
	pthread_mutex_unlock(&lock);
	return result;
}

static bool proxy_track_case;
static double fixture_position = -1;

void device_state_play_list(const char *const *list, int count, int start) {
	assert(count == (proxy_track_case ? 1 : 3) && start == 0);
	for (int i = 0; i < count; i++) {
		snprintf(paths[i], sizeof(paths[i]), "%s", list[i]);
	}
	assert(!subsonic_play_prepare(paths[start], fixture_position));
}

void device_state_resume_prepared(const char *path, double position) {
	assert(strcmp(path, paths[proxy_track_case ? 0 : resumed + 1]) == 0);
	assert(position == (proxy_track_case ? fixture_position : 8.5));
	assert(subsonic_play_prepare(path, position));
	resumed++;
}

static void browse(const subsonic_profile_t *profile) {
	subsonic_error_t error;
	assert(subsonic_ping(profile, &error, NULL, NULL));
	subsonic_list_t list;
	assert(subsonic_list(profile, SUBSONIC_ALBUMS, "", 30, &list, &error, NULL, NULL));
	assert(list.count == 1 && !list.more);
	assert(strcmp(list.items[0].title, "Café") == 0);
	assert(strcmp(list.items[0].id, "album:name%3A1") == 0);
	free(list.items);
	assert(subsonic_list(profile, SUBSONIC_ALBUM_TRACKS, "album:name%3A1", 0, &list, &error, NULL, NULL));
	assert(list.count == 1 && strcmp(list.items[0].id, SONG) == 0);
	assert(strcmp(list.items[0].artist, "Fixture artist") == 0);
	free(list.items);

	assert(subsonic_list(profile, SUBSONIC_PLAYLISTS, "", 0, &list, &error, NULL, NULL));
	assert(list.count == 1 && strcmp(list.items[0].id, "shared:one%3Atwo") == 0);
	free(list.items);
	assert(subsonic_list(profile, SUBSONIC_PLAYLIST_TRACKS, "shared:one%3Atwo", 0, &list, &error, NULL, NULL));
	assert(list.count == 3 && strcmp(list.items[1].id, SONG) == 0 && list.items[1].duration == 120);
	assert(strcmp(subsonic_extension(&list.items[1]), "flac") == 0);

	http_stream_t stream;
	assert(subsonic_stream(profile, SONG, &stream, &error, NULL, NULL));
	char audio[5];
	assert(stream.content_length == sizeof(audio));
	assert(http_stream_read(&stream, audio, sizeof(audio)) == sizeof(audio));
	assert(memcmp(audio, "music", sizeof(audio)) == 0);
	http_stream_close(&stream);

	assert(subsonic_session_set(profile, false));
	subsonic_play_init();
	assert(subsonic_play_list(&list, 0));
	posted_t ready = take_post();
	assert(growfile_is_growing(paths[0]));

	// Change track before the pending GUI callback. It must not play the
	// stale track, and the next transfer must not wait on the old socket.
	assert(!subsonic_play_prepare(paths[1], 8.5));
	ready.call(ready.arg);
	assert(resumed == 0);
	ready = take_post();
	ready.call(ready.arg);
	assert(resumed == 1);
	assert(access(paths[0], F_OK) != 0);

	assert(!subsonic_play_prepare(paths[2], -1));
	posted_t failed = take_post();
	failed.call(failed.arg);
	assert(resumed == 1 && subsonic_play_failed(paths[2]));
	assert(strcmp(notice, "subsonic_stream_interrupted") == 0);

	// Retrying the same selection after reconnect must discard the partial
	// file and deliver the requested seek position to the decoder.
	assert(!subsonic_play_prepare(paths[2], 8.5));
	ready = take_post();
	ready.call(ready.arg);
	assert(resumed == 2 && !subsonic_play_failed(paths[2]));
	free(list.items);
}

static void cancel_dial(const subsonic_profile_t *profile, const char *settings) {
	subsonic_item_t tracks[] = {
		{.id = "flow-song:slow", .suffix = "flac"},
		{.id = SONG, .suffix = "flac"},
		{.id = "shared-song:short", .suffix = "flac"},
	};
	subsonic_list_t list = {.items = tracks, .count = 3};
	assert(subsonic_session_set(profile, false));
	subsonic_play_init();
	assert(subsonic_play_list(&list, 0));

	char stalled[512];
	snprintf(stalled, sizeof(stalled), "%s.stalled", settings);
	const struct timespec delay = {.tv_nsec = 10000000};
	for (int i = 0; i < 250 && access(stalled, F_OK) != 0; i++) {
		nanosleep(&delay, NULL);
	}
	assert(access(stalled, F_OK) == 0);

	// The first stream has not received a tunnel response. Changing track
	// must wake it now, well before the normal six-second network timeout.
	assert(!subsonic_play_prepare(paths[1], 8.5));
	posted_t ready = take_post();
	ready.call(ready.arg);
	assert(resumed == 1 && access(paths[0], F_OK) != 0);
}

static void cancel_before_headers(const subsonic_profile_t *profile) {
	assert(subsonic_session_set(profile, false));
	subsonic_play_init();
	subsonic_error_t error;
	subsonic_list_t list;
	assert(subsonic_list(profile, SUBSONIC_PLAYLIST_TRACKS, "shared:one%3Atwo", 0, &list, &error, NULL, NULL));
	assert(subsonic_play_list(&list, 0));
	// The fixture acknowledges this ping only once the stream request has
	// arrived. It withholds headers until the second stream arrives.
	assert(subsonic_ping(profile, &error, NULL, NULL));
	assert(!subsonic_play_prepare(paths[1], 8.5));
	posted_t ready = take_post();
	ready.call(ready.arg);
	assert(resumed == 1);
	free(list.items);
}

static void wait_for_outbox(int expected_pending, int expected_unconfirmed) {
	struct timespec delay = {.tv_nsec = 10000000};
	for (int i = 0; i < 1000; i++) {
		bool busy = subsonic_reporting_busy();
		int pending, unconfirmed;
		subsonic_listen_status(&pending, &unconfirmed);
		if (!busy && pending == expected_pending && unconfirmed == expected_unconfirmed) {
			return;
		}
		nanosleep(&delay, NULL);
	}
	assert(!"unexpected outbox state");
}

static void check_sign_in(const char *mode, const char *settings, const subsonic_profile_t *profile) {
	subsonic_session_init(settings);
	assert(subsonic_session_can_remember());
	subsonic_profile_t restored = {0};
	if (strcmp(mode, "remember-save") == 0) {
		assert(subsonic_session_set(profile, true));
		assert(subsonic_session_remembered());
	} else if (strcmp(mode, "remember-absent") == 0) {
		assert(!subsonic_session_get(&restored));
		assert(!subsonic_session_remembered());
	} else {
		assert(subsonic_session_get(&restored));
		assert(subsonic_session_remembered());
		assert(!strcmp(restored.server, profile->server));
		assert(!strcmp(restored.user, profile->user));
		assert(!strcmp(restored.password, profile->password));
		if (!strcmp(mode, "remember-sign-out")) {
			assert(subsonic_session_set(NULL, false));
			assert(!subsonic_session_get(&restored));
		} else if (!strcmp(mode, "remember-reset")) {
			assert(subsonic_session_reset());
			assert(!subsonic_session_get(&restored));
		} else if (!strcmp(mode, "remember-opt-out")) {
			assert(subsonic_session_set(profile, false));
			assert(subsonic_session_get(&restored));
			assert(!subsonic_session_remembered());
		} else {
			assert(!strcmp(mode, "remember-restore"));
		}
	}
	subsonic_clear(&restored, sizeof(restored));
}

static void check_proxy_track(const subsonic_profile_t *profile, bool truncated) {
	proxy_track_case = true;
	assert(subsonic_session_set(profile, false));
	subsonic_play_init();
	subsonic_item_t item = {.id = SONG, .suffix = "m4a"};
	subsonic_list_t list = {.items = &item, .count = 1};
	assert(subsonic_play_list(&list, 0));
	posted_t result = take_post();
	result.call(result.arg);
	assert(!subsonic_play_waiting());
	if (truncated) {
		assert(!resumed && subsonic_play_failed(paths[0]));
		assert(!strcmp(notice, "subsonic_stream_interrupted"));
		assert(access(paths[0], F_OK) != 0);
	} else {
		assert(resumed == 1 && !subsonic_play_failed(paths[0]));
		FILE *file = fopen(paths[0], "rb");
		char data[5];
		assert(file && fread(data, 1, sizeof(data), file) == sizeof(data) && fgetc(file) == EOF);
		assert(!memcmp(data, "music", sizeof(data)));
		fclose(file);
		subsonic_play_cancel_except(NULL);
	}
}

static void check_mp4_start(const subsonic_profile_t *profile, const char *mode) {
	proxy_track_case = true;
	bool resume = strncmp(mode, "mp4-resume", 10) == 0;
	bool ranged = resume && strcmp(mode, "mp4-resume-reject") != 0;
	if (resume) {
		fixture_position = 8.5;
	}
	assert(subsonic_session_set(profile, false));
	subsonic_play_init();
	subsonic_item_t item = {.id = SONG, .suffix = "m4a", .duration = 200};
	subsonic_list_t list = {.items = &item, .count = 1};

	struct timespec start, ready;
	clock_gettime(CLOCK_MONOTONIC, &start);
	assert(subsonic_play_list(&list, 0));
	posted_t result = take_post();
	result.call(result.arg);
	assert(resumed == 1 && !subsonic_play_waiting());

	growfile_t *source = NULL;
	mp4_file_t *mp4 = mp4_open_growing(paths[0], &source);
	unsigned char packet[4];
	assert(mp4 && mp4_read_audio_frame(mp4, 0, packet, sizeof(packet)) == sizeof(packet));
	assert(memcmp(packet, "song", sizeof(packet)) == 0);
	bool early = strcmp(mode, "mp4-invalid-range") != 0;
	assert(resume || (source != NULL) == early);
	assert(growfile_mp4_ranged(source) == ranged);
	if (ranged) {
		assert(!mp4_audio_frames_available(mp4, 2, 2));
		assert(mp4_audio_frames_available(mp4, 6, 8));
	}
	if (resume) {
		assert(mp4_frame_at_time(mp4, fixture_position) == 8);
		assert(mp4_read_audio_frame(mp4, 8, packet, sizeof(packet)) == sizeof(packet));
		assert(memcmp(packet, "t008", sizeof(packet)) == 0);
	}
	clock_gettime(CLOCK_MONOTONIC, &ready);
	long elapsed = (ready.tv_sec - start.tv_sec) * 1000 + (ready.tv_nsec - start.tv_nsec) / 1000000;
	if (resume) {
		assert(ranged ? elapsed < 2000 : elapsed >= 2000);
	}
	mp4_close(mp4);

	// Once the sequential download completes, the cache must still be the
	// original full MP4, usable by the ordinary reader.
	struct timespec delay = {.tv_nsec = 10000000};
	for (int i = 0; subsonic_play_network_wanted() && i < 400; i++) {
		nanosleep(&delay, NULL);
	}
	assert(!subsonic_play_network_wanted() && !subsonic_play_failed(paths[0]));
	mp4 = mp4_open(paths[0]);
	assert(mp4 && mp4_read_audio_frame(mp4, 0, packet, sizeof(packet)) == sizeof(packet));
	assert(memcmp(packet, "song", sizeof(packet)) == 0);
	mp4_close(mp4);
	printf("PASS %s first packet at %ld ms%s\n", mode, elapsed, early ? " during transfer" : " after complete download");
}

int main(int argc, char **argv) {
	assert(argc == 8);
	const char *mode = argv[1], *url = argv[2], *ca = argv[3], *settings = argv[4], *user = argv[6];
	card_root = argv[5];
	signal(SIGPIPE, SIG_IGN);
	config_init(settings);
	config_set("network", "ca_bundle", ca);
	subsonic_profile_t profile;
	assert(!subsonic_profile_create(&profile, "http://localhost", USER, PASSWORD));
	assert(!subsonic_profile_create(&profile, "http://music.fixture.example", USER, PASSWORD));
	assert(!subsonic_profile_create(&profile, "music.fixture.example/p?key=value", USER, PASSWORD));
	assert(!subsonic_profile_create(&profile, "https://u@localhost", USER, PASSWORD));
	assert(!subsonic_profile_create(&profile, "https://localhost/a?b=c", USER, PASSWORD));
	subsonic_profile_t full, host;
	assert(subsonic_profile_create(&full, "https://music.fixture.example:443/library", USER, PASSWORD));
	assert(subsonic_profile_create(&host, "  MUSIC.fixture.example:443/library/\t", USER, PASSWORD));
	assert(strcmp(full.server, host.server) == 0 && strcmp(full.account, host.account) == 0);
	subsonic_clear(&full, sizeof(full));
	subsonic_clear(&host, sizeof(host));
	assert(subsonic_profile_create(&profile, url, user, PASSWORD));
	config_set_bool("tailscale", "enabled", strcmp(argv[7], "1") == 0);
	fixture_wifi = strcmp(mode, "wake-tls") == 0;
	tailscale_init();
	subsonic_error_t error;

	if (!strncmp(mode, "remember-", sizeof("remember-") - 1)) {
		check_sign_in(mode, settings, &profile);
	} else if (strcmp(mode, "http") == 0) {
		char *body = NULL;
		size_t length = 0;
		int status = 0;
		assert(http_get_ex(url, NULL, false, &body, &length, 1024, 3, &status));
		assert(status == 200 && strcmp(body, "network fixture") == 0);
		free(body);
	} else if (!strncmp(mode, "proxy-track", sizeof("proxy-track") - 1)) {
		check_proxy_track(&profile, !strcmp(mode, "proxy-track-short"));
	} else if (strncmp(mode, "mp4-", 4) == 0) {
		check_mp4_start(&profile, mode);
	} else if (strcmp(mode, "browse") == 0) {
		browse(&profile);
	} else if (strcmp(mode, "cancel-dial") == 0) {
		cancel_dial(&profile, settings);
	} else if (strcmp(mode, "invalid-id") == 0) {
		subsonic_list_t list;
		assert(!subsonic_list(&profile, SUBSONIC_ALBUM_TRACKS, "album:name%3A1", 0, &list, &error, NULL, NULL));
		assert(!list.items && strcmp(error.text, "subsonic_bad_response") == 0);
	} else if (strcmp(mode, "generic-mime") == 0 || strcmp(mode, "wake-tls") == 0) {
		http_stream_t stream;
		assert(subsonic_stream(&profile, SONG, &stream, &error, NULL, NULL));
		http_stream_close(&stream);
	} else if (strcmp(mode, "drip") == 0) {
		char ping[256];
		snprintf(ping, sizeof(ping), "%s/rest/ping.view", url);
		http_req_t request = {.method = "POST", .body = "c=Sonix&v=1.16.1&f=json&u=fixture%2Blistener", .direct_https = true};
		char *body = NULL;
		assert(!http_request(ping, &request, &body, NULL, 64, 1, NULL));
	} else if (strcmp(mode, "cancel-before-headers") == 0) {
		cancel_before_headers(&profile);
	} else if (strcmp(mode, "auth-fail") == 0) {
		assert(!subsonic_ping(&profile, &error, NULL, NULL));
		assert(error.code == 41 && strcmp(error.text, "subsonic_auth_failed") == 0);
	} else if (strcmp(mode, "redirect") == 0) {
		assert(!subsonic_ping(&profile, &error, NULL, NULL));
		assert(error.status == 307 && strcmp(error.text, "subsonic_redirect") == 0);
		http_stream_t stream;
		assert(!subsonic_stream(&profile, SONG, &stream, &error, NULL, NULL));
		assert(error.status == 307);
	} else if (strcmp(mode, "tailnet-offline") == 0 || strcmp(mode, "tailnet-unrouted") == 0) {
		const char *message = strcmp(mode, "tailnet-offline") == 0 ? "tailscale_unavailable" :
																 "tailscale_service_unreachable";
		assert(!subsonic_ping(&profile, &error, NULL, NULL) && strcmp(error.text, message) == 0);
		http_stream_t stream;
		assert(!subsonic_stream(&profile, SONG, &stream, &error, NULL, NULL) && strcmp(error.text, message) == 0);
	} else if (strcmp(mode, "tailnet-drip") == 0) {
		const char *message;
		int port = atoi(strrchr(url, ':') + 1);
		assert(tailscale_dial("fixture.sonix-test.ts.net", port, 1, &message, NULL, NULL) < 0);
		assert(strcmp(message, "tailscale_unavailable") == 0);
	} else if (strcmp(mode, "tls-fail") == 0) {
		assert(!subsonic_ping(&profile, &error, NULL, NULL));
		assert(strncmp(error.text, "tls_cert_", 9) == 0);
	} else if (strcmp(mode, "bad-cache") == 0) {
		assert(subsonic_session_set(&profile, false));
		subsonic_play_card_ready(card_root);
		subsonic_item_t track = {.id = SONG, .suffix = "flac"};
		subsonic_list_t list = {.items = &track, .count = 1};
		assert(!subsonic_play_list(&list, 0));
		assert(strcmp(notice, "subsonic_card_failed") == 0);
	} else if (strcmp(mode, "reset") == 0) {
		subsonic_session_init(settings);
		assert(subsonic_session_set(&profile, false));
		assert(subsonic_session_reset());
		assert(!subsonic_session_get(&profile));
	} else {
		subsonic_session_init(settings);
		assert(subsonic_session_set(&profile, false));
		bool item_retry = strcmp(mode, "item-retry") == 0;
		bool send = strcmp(mode, "send") == 0;
		if (strcmp(mode, "queue") == 0 || strcmp(mode, "uncertain") == 0 || strcmp(mode, "retry") == 0 ||
			item_retry || send) {
			assert(subsonic_note_listen(profile.account, SONG, TIME_MS));
		}
		if (item_retry) {
			assert(subsonic_note_listen(profile.account, SECOND_SONG, TIME_MS + 1000));
		}
		if (strcmp(mode, "uncertain") == 0 || strcmp(mode, "uncertain-restart") == 0) {
			wait_for_outbox(0, 1);
		} else if (strcmp(mode, "drain") == 0 || strcmp(mode, "retry") == 0 || item_retry || send) {
			wait_for_outbox(0, 0);
		}
	}
	subsonic_clear(&profile, sizeof(profile));
	return 0;
}
