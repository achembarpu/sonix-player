#include "syncthingpage.h"

#include <stdio.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/pagetimer.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/spinner.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/lang.h"
#include "src/system/device/sysinfo.h"
#include "src/system/net/syncthing.h"

lv_obj_t *syncthing_screen;
static lv_obj_t *connection, *form, *enabled_row, *enabled_switch, *install_row, *pair_row, *home_status, *sync_row, *last_sync_label;
static lv_obj_t *fields[3], *save_row, *import_row, *feedback, *pair_status, *spinner;
static lv_obj_t *identity_row, *id_panel, *id_label, *id_qr;
static keyboard_t *keyboard;
static bool paired, saving, showing_id, installing;
static int form_height, keyboard_height;
static syncthing_setup_t previous_result;

static void label_text(lv_obj_t *label, const char *text) {
	if (strcmp(lv_label_get_text(label), text)) {
		lv_label_set_text(label, text);
	}
}

static void refresh_home(lv_timer_t *timer) {
	(void)timer;
	static const char *const labels[] = {
		[SYNCTHING_OFF] = "",
		[SYNCTHING_INSTALL] = "",
		[SYNCTHING_PAIR] = "",
		[SYNCTHING_CARD] = "syncthing_card",
		[SYNCTHING_WIFI] = "tailscale_wait_wifi",
		[SYNCTHING_TAILNET] = "syncthing_tailnet_wait",
		[SYNCTHING_RUNNING] = "syncthing_running",
		[SYNCTHING_CONNECTED] = "connected",
		[SYNCTHING_SYNCING] = "syncthing_syncing",
		[SYNCTHING_INDEXING] = "syncthing_indexing",
		[SYNCTHING_CURRENT] = "syncthing_current",
		[SYNCTHING_SYNC_ERROR] = "syncthing_sync_error",
		[SYNCTHING_FAILED] = "syncthing_failed",
	};
	syncthing_setup_t result = syncthing_setup_result(NULL);
	bool installed = syncthing_package_installed();
	if (previous_result != result) {
		syncthing_peer_t peer;
		paired = syncthing_peer_read(&peer);
		previous_result = result;
	}
	bool busy = result == SYNCTHING_SETUP_BUSY;
	lv_obj_set_hidden(install_row, installed && !syncthing_package_available());
	label_text(settingsrow_name_label(install_row), tr(installed ? "addon_update_from_card" : "syncthing_install_from_card"));
	lv_obj_set_hidden(pair_row, !installed);
	lv_obj_set_hidden(enabled_row, !installed || !paired);
	label_text(settingsrow_name_label(pair_row), tr(paired ? "syncthing_edit_connection" : "syncthing_pair_device"));
	lv_obj_set_state(install_row, LV_STATE_DISABLED, busy);
	lv_obj_set_state(pair_row, LV_STATE_DISABLED, busy);
	lv_obj_set_state(enabled_switch, LV_STATE_CHECKED, syncthing_enabled());
	syncthing_status_t status = syncthing_status();
	lv_obj_set_hidden(sync_row, !installed || !paired || !syncthing_enabled());
	lv_obj_set_state(sync_row, LV_STATE_DISABLED, busy || status < SYNCTHING_TAILNET ||
					 status == SYNCTHING_SYNCING || status == SYNCTHING_INDEXING);
	const char *current = labels[status];
	if (busy) {
		current = "syncthing_working";
	} else if (installing && result == SYNCTHING_SETUP_NO_SPACE) {
		current = "addon_no_space";
	} else if (installing && result == SYNCTHING_SETUP_ERROR) {
		current = "syncthing_package_failed";
	}
	label_text(home_status, *current ? tr(current) : "");
	lv_obj_set_hidden(home_status, !*current);
	time_t last = syncthing_last_sync();
	struct tm local;
	char date[32], message[96];
	bool dated = last > 0 && localtime_r(&last, &local) && strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &local);
	if (dated) {
		snprintf(message, sizeof(message), tr("syncthing_last_sync"), date);
		label_text(last_sync_label, message);
	}
	lv_obj_set_hidden(last_sync_label, !dated);
}

static void sync_now(lv_event_t *event) {
	(void)event;
	syncthing_sync_now();
	refresh_home(NULL);
}

static void reload_home(lv_event_t *event) {
	(void)event;
	if (syncthing_setup_result(NULL) != SYNCTHING_SETUP_BUSY) {
		installing = false;
	}
	syncthing_peer_t peer;
	paired = syncthing_peer_read(&peer);
	refresh_home(NULL);
}

static void toggle(lv_event_t *event) {
	bool on = lv_obj_has_state(lv_event_get_target(event), LV_STATE_CHECKED);
	if (!syncthing_set_enabled(on)) {
		confirm_notice("Syncthing", "syncthing_settings_failed");
	}
	refresh_home(NULL);
}

static void install_package(void *unused) {
	(void)unused;
	installing = syncthing_setup_request(SYNCTHING_INSTALL_PACKAGE, NULL);
	refresh_home(NULL);
}

static void install_clicked(lv_event_t *event) {
	(void)event;
	const char *action = syncthing_package_installed() ? "addon_update_from_card" : "syncthing_install_from_card";
	confirm_show(action, "syncthing_install_confirm", NULL, install_package, NULL);
}

static void fill_fields(const syncthing_peer_t *peer) {
	lv_textarea_set_text(fields[0], peer->id);
	lv_textarea_set_text(fields[1], peer->address);
	lv_textarea_set_text(fields[2], peer->folder);
}

static void show_feedback(const char *text, bool busy) {
	label_text(pair_status, text);
	lv_obj_set_hidden(feedback, !*text && !busy);
	lv_obj_set_hidden(spinner, !busy);
	lv_obj_set_style_pad_left(pair_status, busy ? 36 : 0, 0);
	bool typing = keyboard_is_visible(keyboard);
	lv_obj_set_height(form, form_height - (typing ? keyboard_height : 0));
	lv_obj_set_scrollbar_mode(form, typing ? LV_SCROLLBAR_MODE_OFF : LV_SCROLLBAR_MODE_AUTO);
	lv_obj_set_hidden(save_row, busy || typing);
	lv_obj_set_hidden(import_row, busy || typing);
	lv_obj_set_hidden(identity_row, typing);
	lv_obj_set_state(identity_row, LV_STATE_DISABLED, busy);
	lv_obj_set_hidden(id_panel, busy || typing || !showing_id);
	for (int i = 0; i < 3; i++) {
		lv_obj_set_state(fields[i], LV_STATE_DISABLED, busy);
	}
}

static void open_pair(lv_event_t *event) {
	(void)event;
	saving = false;
	showing_id = false;
	syncthing_peer_t peer = {0};
	bool editing = syncthing_peer_read(&peer);
	fill_fields(&peer);
	label_text(settingsrow_page_title(connection), tr(editing ? "syncthing_edit_connection" : "syncthing_pair_device"));
	label_text(settingsrow_name_label(save_row), tr(editing ? "syncthing_save_connection" : "syncthing_pair"));
	label_text(settingsrow_name_label(identity_row), tr("syncthing_device_id"));
	keyboard_set_field(keyboard, fields[0]);
	keyboard_reset(keyboard);
	keyboard_set_visible(keyboard, false);
	for (int i = 0; i < 3; i++) {
		keyboard_show_caret(fields[i], false);
	}
	show_feedback("", false);
	switch_screen(connection);
}

static void import_pair(lv_event_t *event) {
	(void)event;
	syncthing_peer_t peer;
	if (saving) {
		return;
	}
	if (syncthing_peer_import(&peer)) {
		fill_fields(&peer);
		show_feedback("", false);
	} else {
		confirm_notice("syncthing_import_pair", "syncthing_import_failed");
	}
}

static void refresh_id(void);

static void refresh_pair(lv_timer_t *timer) {
	(void)timer;
	if (!saving) {
		refresh_id();
		return;
	}
	syncthing_setup_t result = syncthing_setup_result(NULL);
	if (result == SYNCTHING_SETUP_BUSY) {
		return;
	}
	saving = false;
	if (result == SYNCTHING_SETUP_DONE) {
		switch_screen_return_to(syncthing_screen);
	} else {
		show_feedback(tr("syncthing_pair_failed"), false);
	}
}

static void save_pair(lv_event_t *event) {
	(void)event;
	if (saving) {
		return;
	}
	syncthing_peer_t peer;
	snprintf(peer.id, sizeof(peer.id), "%s", lv_textarea_get_text(fields[0]));
	snprintf(peer.address, sizeof(peer.address), "%s", lv_textarea_get_text(fields[1]));
	snprintf(peer.folder, sizeof(peer.folder), "%s", lv_textarea_get_text(fields[2]));
	bool tailnet;
	if (!syncthing_peer_validate(&peer, &tailnet) || tailnet) {
		show_feedback(tr("syncthing_invalid_peer"), false);
		return;
	}
	if (syncthing_setup_request(SYNCTHING_SAVE_PEER, &peer)) {
		saving = true;
		keyboard_set_visible(keyboard, false);
		show_feedback(tr("syncthing_working"), true);
	} else {
		show_feedback(tr("syncthing_working"), false);
	}
}

static void finish_editing(lv_event_t *event) {
	(void)event;
	keyboard_set_visible(keyboard, false);
	for (int i = 0; i < 3; i++) {
		keyboard_show_caret(fields[i], false);
	}
	show_feedback("", false);
}

static void field_touched(lv_event_t *event) {
	if (saving) {
		return;
	}
	lv_obj_t *field = lv_event_get_target(event);
	keyboard_commit(keyboard);
	showing_id = false;
	label_text(settingsrow_name_label(identity_row), tr("syncthing_device_id"));
	for (int i = 0; i < 3; i++) {
		keyboard_show_caret(fields[i], fields[i] == field);
	}
	keyboard_set_field(keyboard, field);
	keyboard_set_visible(keyboard, true);
	show_feedback("", false);
	lv_obj_scroll_to_view(field, LV_ANIM_OFF);
}

static void refresh_id(void) {
	if (!showing_id) {
		return;
	}
	char id[SYNCTHING_ID_SIZE];
	syncthing_setup_t result = syncthing_setup_result(id);
	if (!id[0]) {
		label_text(id_label, tr(result == SYNCTHING_SETUP_ERROR ? "syncthing_identity_failed" : "syncthing_working"));
		lv_obj_set_hidden(id_qr, true);
	} else if (strcmp(lv_label_get_text(id_label), id)) {
		label_text(id_label, id);
		lv_obj_set_hidden(id_qr, lv_qrcode_update(id_qr, id, strlen(id)) != LV_RESULT_OK);
	}
}

static void toggle_id(lv_event_t *event) {
	(void)event;
	showing_id = !showing_id;
	label_text(settingsrow_name_label(identity_row), tr(showing_id ? "syncthing_hide_device_id" : "syncthing_device_id"));
	if (showing_id) {
		char id[SYNCTHING_ID_SIZE];
		syncthing_setup_result(id);
		if (!id[0]) {
			syncthing_setup_request(SYNCTHING_READ_IDENTITY, NULL);
		}
		refresh_id();
	}
	show_feedback("", false);
}

static void build_identity(void) {
	identity_row = settingsrow_action(form, "syncthing_device_id", toggle_id, NULL);
	lv_obj_set_height(identity_row, 64);
	id_panel = lv_obj_create(form);
	lv_obj_remove_style_all(id_panel);
	lv_obj_set_size(id_panel, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(id_panel, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(id_panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_scrollable(id_panel, false);
	lv_obj_set_style_pad_row(id_panel, 14, 0);
	lv_obj_set_style_pad_ver(id_panel, 12, 0);
	id_qr = lv_qrcode_create(id_panel);
	lv_qrcode_set_size(id_qr, 192);
	lv_qrcode_set_dark_color(id_qr, lv_color_black());
	lv_qrcode_set_light_color(id_qr, lv_color_white());
	lv_obj_set_style_border_width(id_qr, 8, 0);
	lv_obj_set_style_border_color(id_qr, lv_color_white(), 0);
	lv_obj_set_hidden(id_qr, true);
	id_label = settingsrow_heading(id_panel, "");
	lv_obj_set_width(id_label, lv_pct(100));
	lv_label_set_long_mode(id_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_style_text_align(id_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_hidden(id_panel, true);
}

static void build_pair(gui_config_t *cfg) {
	connection = lv_obj_create(NULL);
	form = settingsrow_page(connection, cfg, "syncthing_pair_device");
	form_height = cfg->screen_height - settingsrow_content_top(cfg);
	lv_obj_set_style_pad_row(form, 14, 0);
	build_identity();
	const char *const labels[] = {"syncthing_peer_id", "syncthing_peer_address", "syncthing_folder_id"};
	const unsigned limits[] = {sizeof(((syncthing_peer_t *)0)->id) - 1,
							   sizeof(((syncthing_peer_t *)0)->address) - 1,
							   sizeof(((syncthing_peer_t *)0)->folder) - 1};
	for (int i = 0; i < 3; i++) {
		lv_obj_t *group = lv_obj_create(form);
		lv_obj_remove_style_all(group);
		lv_obj_set_size(group, lv_pct(100), LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(group, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(group, 5, 0);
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
	save_row = settingsrow_action(form, "syncthing_pair", save_pair, NULL);
	lv_obj_set_height(save_row, 64);
	lv_obj_add_style(save_row, &theme_style_accent_bg, 0);

	feedback = lv_obj_create(form);
	lv_obj_remove_style_all(feedback);
	lv_obj_set_size(feedback, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_min_height(feedback, 42, 0);
	lv_obj_set_scrollable(feedback, false);
	pair_status = settingsrow_heading(feedback, "");
	lv_obj_set_width(pair_status, lv_pct(100));
	lv_label_set_long_mode(pair_status, LV_LABEL_LONG_WRAP);
	lv_obj_align(pair_status, LV_ALIGN_LEFT_MID, 0, 0);
	spinner = spinner_create(feedback, &icon_loader_big);
	lv_image_set_scale(spinner, 128);
	lv_obj_set_floating(spinner, true);
	lv_obj_align(spinner, LV_ALIGN_LEFT_MID, -13, 0);
	import_row = settingsrow_action(form, "syncthing_import_pair", import_pair, NULL);
	lv_obj_set_height(import_row, 64);
	keyboard_height = cfg->screen_height >= 760 ? 238 : 224;
	keyboard = keyboard_create(connection, cfg->screen_width, keyboard_height, fields[0], NULL, "done", finish_editing, NULL);
	pagetimer_bind(lv_timer_create(refresh_pair, 300, NULL), connection, NULL);
	switcher_attach_back_gesture(connection);
}

static void load(lv_event_t *event) {
	gui_config_t *cfg = lv_event_get_user_data(event);
	lv_obj_remove_event_cb(syncthing_screen, load);
	lv_obj_t *rows = settingsrow_page(syncthing_screen, cfg, "Syncthing");
	lv_obj_set_style_pad_row(rows, 14, 0);
	enabled_row = settingsrow_toggle(rows, "syncthing_use", &enabled_switch, toggle);
	install_row = settingsrow_action(rows, "syncthing_install_from_card", install_clicked, NULL);
	pair_row = settingsrow_add(rows, "syncthing_pair_device", NULL, open_pair, NULL);
	sync_row = settingsrow_action(rows, "syncthing_sync_now", sync_now, NULL);
	home_status = settingsrow_heading(rows, "");
	lv_obj_set_style_margin_top(home_status, 8, 0);
	lv_obj_set_width(home_status, lv_pct(100));
	lv_label_set_long_mode(home_status, LV_LABEL_LONG_WRAP);
	last_sync_label = settingsrow_heading(rows, "");
	lv_obj_set_width(last_sync_label, lv_pct(100));
	lv_label_set_long_mode(last_sync_label, LV_LABEL_LONG_WRAP);
	build_pair(cfg);
	pagetimer_bind(lv_timer_create(refresh_home, 500, NULL), syncthing_screen, NULL);
	lv_obj_add_event_cb(syncthing_screen, reload_home, LV_EVENT_SCREEN_LOADED, NULL);
	reload_home(NULL);
}

void syncthingpage_init(gui_config_t *cfg) {
	if (strcmp(sysinfo_device_name(), "HiBy R1") == 0) {
		syncthing_screen = lv_obj_create(NULL);
		switcher_attach_back_gesture(syncthing_screen);
		lv_obj_add_event_cb(syncthing_screen, load, LV_EVENT_SCREEN_LOADED, cfg);
	}
}
