#include "subsonicpage.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/pagetimer.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/spinner.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/system/audio/audio.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/streaming/subsonic.h"
#include "src/system/streaming/subsonicplay.h"
#include "src/system/streaming/subsonicsession.h"

#define VISIBLE_ROWS 30

typedef struct {
	lv_obj_t *screen, *rows;
	subsonic_list_kind_t kind;
	char id[SUBSONIC_ID_SIZE];
	char title[160];
	char error[192];
	subsonic_list_t list;
	int offset;
	int first;
	unsigned generation;
	bool loading;
	bool reload;
} browse_t;

typedef struct {
	browse_t *page; // NULL for a connection test
	subsonic_profile_t profile;
	subsonic_list_kind_t kind;
	char id[SUBSONIC_ID_SIZE];
	int offset;
	unsigned generation;
	subsonic_list_t result;
	subsonic_error_t error;
	bool remember;
	bool ok;
	bool canceled;
	int fd;
} request_t;

lv_obj_t *subsonic_screen;
static lv_obj_t *home_rows, *history_status;
static lv_obj_t *connection, *connection_title, *connection_status, *connection_spinner, *fields[3];
static lv_obj_t *form, *remember_row, *remember_switch, *save_row, *disconnect_row, *feedback;
static int form_height, keyboard_height;
static keyboard_t *keyboard;
static bool connected_for_edit;
static browse_t collections, songs;
static unsigned connection_generation;
static bool connecting;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t available = PTHREAD_COND_INITIALIZER;
static request_t *queued;
static request_t *active;
static request_t *finished;
static bool worker_started;
static lv_timer_t *result_timer;

static void redraw_list(browse_t *page);
static void fetch_list(browse_t *page);
static void load_home(lv_event_t *event);

static void free_request(request_t *request) {
	if (request) {
		subsonic_clear(&request->profile, sizeof(request->profile));
		free(request->result.items);
		free(request);
	}
}

static bool watch_socket(int fd, void *context) {
	request_t *request = context;
	pthread_mutex_lock(&lock);
	bool allowed = fd < 0 || !request->canceled;
	if (allowed) {
		request->fd = fd;
	}
	pthread_mutex_unlock(&lock);
	return allowed;
}

static void cancel_request(browse_t *page) {
	pthread_mutex_lock(&lock);
	if (active && active->page == page) {
		active->canceled = true;
		if (active->fd >= 0) {
			shutdown(active->fd, SHUT_RDWR);
		}
	}
	if (queued && queued->page == page) {
		free_request(queued);
		queued = NULL;
	}
	if (finished && finished->page == page) {
		free_request(finished);
		finished = NULL;
	}
	pthread_mutex_unlock(&lock);
}

static void *browse_worker(void *arg) {
	(void)arg;
	pthread_mutex_lock(&lock);
	for (;;) {
		while (!queued) {
			pthread_cond_wait(&available, &lock);
		}
		request_t *request = queued;
		queued = NULL;
		request->fd = -1;
		active = request;
		pthread_mutex_unlock(&lock);

		if (request->page) {
			request->ok = subsonic_list(&request->profile, request->kind, request->id, request->offset,
										&request->result, &request->error, watch_socket, request);
			subsonic_clear(&request->profile, sizeof(request->profile));
		} else {
			request->ok = subsonic_ping(&request->profile, &request->error, watch_socket, request);
			if (!request->ok) {
				subsonic_clear(&request->profile, sizeof(request->profile));
			}
		}

		pthread_mutex_lock(&lock);
		active = NULL;
		if (request->canceled) {
			free_request(request);
		} else {
			free_request(finished);
			finished = request;
		}
	}
	return NULL;
}

static bool submit(request_t *request) {
	pthread_mutex_lock(&lock);
	if (!worker_started) {
		pthread_t thread;
		worker_started = pthread_create(&thread, NULL, browse_worker, NULL) == 0;
		if (worker_started) {
			pthread_detach(thread);
		}
	}
	bool ok = worker_started;
	if (ok) {
		free_request(queued);
		queued = request;
		pthread_cond_signal(&available);
	}
	pthread_mutex_unlock(&lock);
	if (ok) {
		lv_timer_resume(result_timer);
	} else {
		free_request(request);
	}
	return ok;
}

static void stop_remote_playback(void) {
	char file[512];
	audio_get_current_file(file, sizeof(file));
	if (subsonic_play_waiting() || subsonic_play_owns(file)) {
		audio_stop();
	}
}

static void show_connection_status(const char *text, bool busy) {
	// Like Qobuz, use the shared animated spinner while the worker is
	// authenticating. The back gesture still cancels the request.
	lv_label_set_text(connection_status, text);
	lv_obj_set_hidden(feedback, !*text && !busy);
	lv_obj_set_hidden(connection_spinner, !busy);
	lv_obj_set_style_pad_left(connection_status, busy ? 36 : 0, 0);
	for (int i = 0; i < 3; i++) {
		lv_obj_set_state(fields[i], LV_STATE_DISABLED, busy);
	}
	lv_obj_set_state(remember_switch, LV_STATE_DISABLED, busy);
	bool typing = keyboard_is_visible(keyboard);
	lv_obj_set_hidden(save_row, busy);
	lv_obj_set_hidden(disconnect_row, busy || typing || !connected_for_edit);
	lv_obj_set_height(form, form_height - (typing ? keyboard_height : 0));
	lv_obj_set_scrollbar_mode(form, typing ? LV_SCROLLBAR_MODE_OFF : LV_SCROLLBAR_MODE_AUTO);
}

static void result_tick(lv_timer_t *timer) {
	pthread_mutex_lock(&lock);
	request_t *request = finished;
	finished = NULL;
	if (!active && !queued) {
		lv_timer_pause(timer);
	}
	pthread_mutex_unlock(&lock);
	if (!request) {
		return;
	}
	browse_t *page = request->page;
	if (page && request->generation == page->generation) {
		page->loading = false;
		if (request->ok) {
			free(page->list.items);
			page->list = request->result;
			request->result.items = NULL;
		} else {
			snprintf(page->error, sizeof(page->error), "%s", request->error.text);
		}
		redraw_list(page);
	} else if (!page && request->generation == connection_generation) {
		connecting = false;
		if (request->ok && subsonic_session_set(&request->profile, request->remember)) {
			stop_remote_playback();
			config_set("subsonic", "server", request->profile.server);
			config_set("subsonic", "user", request->profile.user);
			if (subsonic_session_can_remember()) {
				config_set_bool("subsonic", "remember_sign_in", request->remember);
			}
			if (!config_save()) {
				gui_notify_popup("subsonic_settings_failed");
			}
			switch_screen_return_to(subsonic_screen);
		} else {
			show_connection_status(request->ok ? tr("subsonic_signin_storage_failed") : request->error.text, false);
		}
	}
	free_request(request);
}

static void fetch_list(browse_t *page) {
	request_t *request = calloc(1, sizeof(*request));
	page->error[0] = '\0';
	page->loading = false;
	if (!request) {
		snprintf(page->error, sizeof(page->error), "%s", tr("subsonic_worker_failed"));
	} else if (!subsonic_session_get(&request->profile)) {
		free_request(request);
		snprintf(page->error, sizeof(page->error), "%s", tr("subsonic_reopen"));
	} else {
		request->page = page;
		request->kind = page->kind;
		request->offset = page->offset;
		request->generation = ++page->generation;
		memcpy(request->id, page->id, sizeof(request->id));
		page->loading = submit(request);
		if (!page->loading) {
			snprintf(page->error, sizeof(page->error), "%s", tr("subsonic_worker_failed"));
		}
	}
	redraw_list(page);
}

static void open_list(browse_t *page, subsonic_list_kind_t kind, const char *id, const char *title) {
	page->kind = kind;
	page->reload = false;
	page->offset = 0;
	page->first = 0;
	snprintf(page->id, sizeof(page->id), "%s", id);
	snprintf(page->title, sizeof(page->title), "%s", title);
	free(page->list.items);
	page->list = (subsonic_list_t){0};
	lv_label_set_text(settingsrow_page_title(page->screen), page->title);
	fetch_list(page);
	switch_screen(page->screen);
}

static void open_collections(lv_event_t *event) {
	subsonic_list_kind_t kind = (subsonic_list_kind_t)(intptr_t)lv_event_get_user_data(event);
	open_list(&collections, kind, "", tr(kind == SUBSONIC_ALBUMS ? "albums" : "playlists"));
}

static void select_collection(lv_event_t *event) {
	int index = (int)(intptr_t)lv_event_get_user_data(event);
	const subsonic_item_t *item = &collections.list.items[index];
	subsonic_list_kind_t kind = collections.kind == SUBSONIC_ALBUMS ? SUBSONIC_ALBUM_TRACKS : SUBSONIC_PLAYLIST_TRACKS;
	open_list(&songs, kind, item->id, item->title);
}

static void select_song(lv_event_t *event) {
	int index = (int)(intptr_t)lv_event_get_user_data(event);
	if (subsonic_play_list(&songs.list, index)) {
		player_refresh_now_playing();
		switch_screen(player_screen);
	}
}

static void retry_list(lv_event_t *event) { fetch_list(lv_event_get_user_data(event)); }

static void move_page(lv_event_t *event) {
	bool next = (intptr_t)lv_event_get_user_data(event) > 0;
	browse_t *page = lv_screen_active() == songs.screen ? &songs : &collections;
	int step = next ? VISIBLE_ROWS : -VISIBLE_ROWS;
	if (page->kind == SUBSONIC_ALBUMS) {
		page->offset += step;
		fetch_list(page);
	} else {
		page->first += step;
		redraw_list(page);
	}
}

static void page_note(lv_obj_t *rows, const char *text) {
	lv_obj_t *label = settingsrow_heading(rows, "");
	lv_label_set_text(label, text);
}

static void redraw_list(browse_t *page) {
	lv_obj_clean(page->rows);
	lv_obj_scroll_to_y(page->rows, 0, LV_ANIM_OFF);
	if (page->loading) {
		page_note(page->rows, tr("loading"));
		return;
	}
	bool albums = page->kind == SUBSONIC_ALBUMS;
	if ((albums ? page->offset : page->first) > 0) {
		settingsrow_action(page->rows, "subsonic_previous", move_page, (void *)(intptr_t)-1);
	}
	if (page->error[0]) {
		page_note(page->rows, page->error);
		settingsrow_action(page->rows, "subsonic_retry", retry_list, page);
		return;
	}
	if (page->list.count == 0) {
		page_note(page->rows, tr("no_results"));
		return;
	}
	int end = page->first + VISIBLE_ROWS;
	if (end > page->list.count) {
		end = page->list.count;
	}
	for (int i = page->first; i < end; i++) {
		const subsonic_item_t *item = &page->list.items[i];
		const char *title = item->title[0] ? item->title : tr("subsonic_untitled");
		char label[sizeof(item->title) + sizeof(item->artist) + 10];
		if (item->artist[0] && (albums || page->kind == SUBSONIC_PLAYLIST_TRACKS)) {
			snprintf(label, sizeof(label), "%s\n%s", title, item->artist);
		} else {
			snprintf(label, sizeof(label), "%s", title);
		}
		lv_obj_t *row = settingsrow_add(page->rows, "", NULL, page == &songs ? select_song : select_collection,
										(void *)(intptr_t)i);
		lv_label_set_text(settingsrow_name_label(row), label);
		settingsrow_name_lines(row, 2);
	}
	if (albums ? page->list.more : end < page->list.count) {
		settingsrow_action(page->rows, "subsonic_next", move_page, (void *)(intptr_t)1);
	} else if (!albums && page->list.more) {
		page_note(page->rows, tr("subsonic_list_limited"));
	}
}

static void load_list(lv_event_t *event) {
	browse_t *page = lv_event_get_user_data(event);
	if (page->reload) {
		page->reload = false;
		fetch_list(page);
	}
}

static void unload_list(lv_event_t *event) {
	browse_t *page = lv_event_get_user_data(event);
	if (page->loading) {
		page->generation++;
		page->loading = false;
		page->reload = true;
		cancel_request(page);
	}
}

static void open_connection(lv_event_t *event) {
	(void)event;
	subsonic_profile_t profile;
	bool connected = subsonic_session_get(&profile);
	connected_for_edit = connected;
	lv_textarea_set_text(fields[0], connected ? profile.server : config_get("subsonic", "server", ""));
	lv_textarea_set_text(fields[1], connected ? profile.user : config_get("subsonic", "user", ""));
	lv_textarea_set_text(fields[2], connected ? profile.password : "");
	subsonic_clear(&profile, sizeof(profile));
	lv_label_set_text(connection_title, tr(connected ? "subsonic_edit_connection" : "Subsonic"));
	lv_label_set_text(settingsrow_name_label(save_row), tr(connected ? "subsonic_save" : "sign_in"));
	bool can_remember = subsonic_session_can_remember();
	bool remember = can_remember && (subsonic_session_remembered() ||
					  config_get_bool("subsonic", "remember_sign_in", true));
	lv_obj_set_hidden(remember_row, !can_remember);
	lv_obj_set_state(remember_switch, LV_STATE_CHECKED, remember);
	bool known_server = lv_textarea_get_text(fields[0])[0] != '\0';
	for (int i = 0; i < 3; i++) {
		keyboard_show_caret(fields[i], !connected && i == (known_server ? 2 : 0));
	}
	keyboard_set_field(keyboard, fields[known_server ? 2 : 0]);
	keyboard_reset(keyboard);
	keyboard_set_visible(keyboard, !connected);
	show_connection_status("", false);
	switch_screen(connection);
}

static void disconnect_confirmed(void *user) {
	(void)user;
	if (!subsonic_session_set(NULL, false)) {
		gui_notify_popup("subsonic_signin_storage_failed");
		return;
	}
	stop_remote_playback();
	switch_screen_return_to(subsonic_screen);
}

static void disconnect(lv_event_t *event) {
	(void)event;
	confirm_show("disconnect", "subsonic_disconnect_note", "disconnect", disconnect_confirmed, NULL);
}

static void history_tick(lv_timer_t *timer) {
	(void)timer;
	if (!history_status) {
		return;
	}
	int pending, unconfirmed;
	subsonic_listen_status(&pending, &unconfirmed);
	char message[144] = "";
	if (pending || unconfirmed) {
		snprintf(message, sizeof(message), tr("subsonic_history_status"), pending, unconfirmed);
	}
	if (strcmp(lv_label_get_text(history_status), message) != 0) {
		lv_label_set_text(history_status, message);
	}
	lv_obj_set_hidden(history_status, !message[0]);
}

static void load_home(lv_event_t *event) {
	(void)event;
	lv_obj_clean(home_rows);
	history_status = NULL;
	subsonic_profile_t profile;
	bool connected = subsonic_session_get(&profile);
	if (connected) {
		settingsrow_add(home_rows, "albums", NULL, open_collections, (void *)(intptr_t)SUBSONIC_ALBUMS);
		settingsrow_add(home_rows, "playlists", NULL, open_collections, (void *)(intptr_t)SUBSONIC_PLAYLISTS);
	}
	settingsrow_add(home_rows, connected ? "subsonic_edit_connection" : "sign_in", NULL, open_connection, NULL);
	if (connected) {
		history_status = settingsrow_heading(home_rows, "");
		history_tick(NULL);
	}
	subsonic_clear(&profile, sizeof(profile));
}

static void close_keyboard(void) {
	keyboard_commit(keyboard);
	keyboard_set_visible(keyboard, false);
	for (int i = 0; i < 3; i++) {
		keyboard_show_caret(fields[i], false);
	}
}

static void finish_typing(lv_event_t *event) {
	(void)event;
	close_keyboard();
	show_connection_status("", false);
}

static void authenticate(lv_event_t *event) {
	(void)event;
	if (connecting) {
		return;
	}
	close_keyboard();
	request_t *request = calloc(1, sizeof(*request));
	if (!request) {
		show_connection_status(tr("subsonic_worker_failed"), false);
		return;
	}
	if (!subsonic_profile_create(&request->profile, lv_textarea_get_text(fields[0]), lv_textarea_get_text(fields[1]),
								 lv_textarea_get_text(fields[2]))) {
		free_request(request);
		show_connection_status(tr("subsonic_credentials"), false);
		return;
	}
	request->generation = ++connection_generation;
	request->remember = subsonic_session_can_remember() && lv_obj_has_state(remember_switch, LV_STATE_CHECKED);
	connecting = submit(request);
	show_connection_status(tr(connecting ? "subsonic_signing_in" : "subsonic_worker_failed"), connecting);
}

static void connection_unloaded(lv_event_t *event) {
	(void)event;
	connection_generation++;
	connecting = false;
	lv_textarea_set_text(fields[2], "");
	cancel_request(NULL);
}

static void field_touched(lv_event_t *event) {
	if (connecting) {
		return;
	}
	lv_obj_t *field = lv_event_get_target(event);
	keyboard_commit(keyboard);
	for (int i = 0; i < 3; i++) {
		keyboard_show_caret(fields[i], fields[i] == field);
	}
	keyboard_set_field(keyboard, field);
	keyboard_set_visible(keyboard, true);
	show_connection_status("", false);
	lv_obj_scroll_to_view(field, LV_ANIM_OFF);
}

static void build_connection(gui_config_t *cfg) {
	connection = lv_obj_create(NULL);
	form = settingsrow_page(connection, cfg, "Subsonic");
	form_height = cfg->screen_height - settingsrow_content_top(cfg);
	connection_title = settingsrow_page_title(connection);
	lv_obj_set_style_pad_row(form, 12, 0);
	const char *const labels[] = {"subsonic_server", "subsonic_user", "password"};
	const unsigned limits[] = {sizeof(((subsonic_profile_t *)0)->server) - 1,
							   sizeof(((subsonic_profile_t *)0)->user) - 1,
							   sizeof(((subsonic_profile_t *)0)->password) - 1};
	for (int i = 0; i < 3; i++) {
		lv_obj_t *group = lv_obj_create(form);
		lv_obj_remove_style_all(group);
		lv_obj_set_size(group, lv_pct(100), LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(group, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(group, 4, 0);
		lv_obj_set_scrollable(group, false);
		lv_obj_t *label = lv_label_create(group);
		lv_label_set_text(label, tr(labels[i]));
		lv_obj_add_style(label, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(label, &font_ui_18, 0);
		lv_obj_t *field = fields[i] = lv_textarea_create(group);
		lv_textarea_set_one_line(field, true);
		lv_textarea_set_max_length(field, limits[i]);
		lv_obj_set_size(field, lv_pct(100), 48);
		lv_obj_add_style(field, &theme_style_card, 0);
		lv_obj_set_style_color_filter_opa(field, LV_OPA_TRANSP, LV_STATE_DISABLED);
		lv_obj_set_style_pad_ver(field, 7, 0);
		lv_obj_set_style_pad_hor(field, 12, 0);
		lv_obj_set_scrollbar_mode(field, LV_SCROLLBAR_MODE_OFF);
		lv_obj_set_style_text_font(field, &font_ui_24, 0);
		keyboard_style_caret(field);
		lv_obj_add_event_cb(field, field_touched, LV_EVENT_CLICKED, NULL);
	}
	remember_row = settingsrow_toggle(form, "subsonic_remember_signin", &remember_switch, NULL);
	lv_obj_set_height(remember_row, 58);
	save_row = settingsrow_action(form, "sign_in", authenticate, NULL);
	lv_obj_set_height(save_row, 64);
	lv_obj_add_style(save_row, &theme_style_accent_bg, 0);
	feedback = lv_obj_create(form);
	lv_obj_remove_style_all(feedback);
	lv_obj_set_width(feedback, lv_pct(100));
	lv_obj_set_height(feedback, LV_SIZE_CONTENT);
	lv_obj_set_style_min_height(feedback, 42, 0);
	lv_obj_set_scrollable(feedback, false);
	connection_status = lv_label_create(feedback);
	lv_obj_set_width(connection_status, lv_pct(100));
	lv_label_set_long_mode(connection_status, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(connection_status, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(connection_status, &font_ui_20, 0);
	lv_obj_align(connection_status, LV_ALIGN_LEFT_MID, 0, 0);
	connection_spinner = spinner_create(feedback, &icon_loader_big);
	lv_image_set_scale(connection_spinner, 128);
	lv_obj_add_flag(connection_spinner, LV_OBJ_FLAG_FLOATING);
	lv_obj_align(connection_spinner, LV_ALIGN_LEFT_MID, -13, 0);
	disconnect_row = settingsrow_action(form, "disconnect", disconnect, NULL);
	lv_obj_set_height(disconnect_row, 64);
	lv_obj_set_style_margin_top(disconnect_row, 22, 0);
	keyboard_height = cfg->screen_height >= 760 ? 238 : 224;
	keyboard = keyboard_create(connection, cfg->screen_width, keyboard_height, fields[0], NULL, "done", finish_typing, NULL);
	lv_obj_add_event_cb(connection, connection_unloaded, LV_EVENT_SCREEN_UNLOADED, NULL);
	switcher_attach_back_gesture(connection);
}

void subsonicpage_init(gui_config_t *cfg) {
	subsonic_screen = lv_obj_create(NULL);
	home_rows = settingsrow_page(subsonic_screen, cfg, "Subsonic");
	lv_obj_add_event_cb(subsonic_screen, load_home, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(subsonic_screen);

	browse_t *pages[] = {&collections, &songs};
	for (size_t i = 0; i < sizeof(pages) / sizeof(*pages); i++) {
		browse_t *page = pages[i];
		page->screen = lv_obj_create(NULL);
		page->rows = settingsrow_page(page->screen, cfg, "Subsonic");
		lv_obj_add_event_cb(page->screen, load_list, LV_EVENT_SCREEN_LOADED, page);
		lv_obj_add_event_cb(page->screen, unload_list, LV_EVENT_SCREEN_UNLOADED, page);
		switcher_attach_back_gesture(page->screen);
	}
	build_connection(cfg);
	result_timer = lv_timer_create(result_tick, 100, NULL);
	lv_timer_pause(result_timer);
	pagetimer_bind(lv_timer_create(history_tick, 1000, NULL), subsonic_screen, NULL);
}
