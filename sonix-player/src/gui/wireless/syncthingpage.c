#include "syncthingpage.h"

#include <stdio.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/pagetimer.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/lang.h"
#include "src/system/device/sysinfo.h"
#include "src/system/net/syncthing.h"

lv_obj_t *syncthing_screen;
static lv_obj_t *pair_screen, *id_screen, *enabled_row, *enabled_switch, *install_row, *pair_row, *id_row;
static lv_obj_t *home_status, *fields[3], *pair_status, *id_label, *id_qr;
static keyboard_t *keyboard;
static bool paired, saving;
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
	lv_obj_set_hidden(install_row, installed);
	lv_obj_set_hidden(pair_row, !installed);
	lv_obj_set_hidden(id_row, !installed);
	lv_obj_set_hidden(enabled_row, !paired);
	lv_obj_set_state(install_row, LV_STATE_DISABLED, busy);
	lv_obj_set_state(pair_row, LV_STATE_DISABLED, busy);
	lv_obj_set_state(id_row, LV_STATE_DISABLED, busy);
	lv_obj_set_state(enabled_switch, LV_STATE_CHECKED, syncthing_enabled());
	const char *current = busy ? "syncthing_working" : !installed && result == SYNCTHING_SETUP_ERROR ?
		"syncthing_package_failed" : labels[syncthing_status()];
	label_text(home_status, *current ? tr(current) : "");
	lv_obj_set_hidden(home_status, !*current);
}

static void reload_home(lv_event_t *event) {
	(void)event;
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
	syncthing_setup_request(SYNCTHING_INSTALL_PACKAGE, NULL);
	refresh_home(NULL);
}

static void install_clicked(lv_event_t *event) {
	(void)event;
	confirm_show("syncthing_install_from_card", "syncthing_install_confirm", NULL, install_package, NULL);
}

static void fill_fields(const syncthing_peer_t *peer) {
	lv_textarea_set_text(fields[0], peer->id);
	lv_textarea_set_text(fields[1], peer->address);
	lv_textarea_set_text(fields[2], peer->folder);
}

static void open_pair(lv_event_t *event) {
	(void)event;
	saving = false;
	syncthing_peer_t peer = {0};
	syncthing_peer_read(&peer);
	fill_fields(&peer);
	keyboard_set_field(keyboard, fields[0]);
	keyboard_reset(keyboard);
	keyboard_set_visible(keyboard, false);
	for (int i = 0; i < 3; i++) {
		keyboard_show_caret(fields[i], false);
	}
	label_text(pair_status, "");
	switch_screen(pair_screen);
}

static void import_pair(lv_event_t *event) {
	(void)event;
	syncthing_peer_t peer;
	if (saving) {
		return;
	}
	if (syncthing_peer_import(&peer)) {
		fill_fields(&peer);
		label_text(pair_status, "");
	} else {
		confirm_notice("syncthing_import_pair", "syncthing_import_failed");
	}
}

static void refresh_pair(lv_timer_t *timer) {
	(void)timer;
	if (!saving) {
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
		label_text(pair_status, tr("syncthing_pair_failed"));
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
	if (!syncthing_peer_validate(&peer, &tailnet)) {
		label_text(pair_status, tr("syncthing_invalid_peer"));
		return;
	}
	if (syncthing_setup_request(SYNCTHING_SAVE_PEER, &peer)) {
		saving = true;
		keyboard_set_visible(keyboard, false);
		label_text(pair_status, tr("syncthing_working"));
	}
}

static void finish_editing(lv_event_t *event) {
	(void)event;
	keyboard_set_visible(keyboard, false);
	for (int i = 0; i < 3; i++) {
		keyboard_show_caret(fields[i], false);
	}
}

static void field_touched(lv_event_t *event) {
	if (saving) {
		return;
	}
	lv_obj_t *field = lv_event_get_target(event);
	for (int i = 0; i < 3; i++) {
		keyboard_show_caret(fields[i], fields[i] == field);
	}
	keyboard_set_field(keyboard, field);
	keyboard_set_visible(keyboard, true);
}

static void update_id(lv_timer_t *timer) {
	(void)timer;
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

static void open_id(lv_event_t *event) {
	(void)event;
	char id[SYNCTHING_ID_SIZE];
	syncthing_setup_result(id);
	if (!id[0]) {
		syncthing_setup_request(SYNCTHING_READ_IDENTITY, NULL);
	}
	update_id(NULL);
	switch_screen(id_screen);
}

static void build_pair(gui_config_t *cfg) {
	pair_screen = lv_obj_create(NULL);
	lv_obj_t *rows = settingsrow_page(pair_screen, cfg, "syncthing_pair_nas");
	lv_obj_set_style_pad_row(rows, 14, 0);
	const char *const labels[] = {"syncthing_nas_id", "syncthing_nas_address", "syncthing_folder_id"};
	const unsigned limits[] = {sizeof(((syncthing_peer_t *)0)->id) - 1,
							   sizeof(((syncthing_peer_t *)0)->address) - 1,
							   sizeof(((syncthing_peer_t *)0)->folder) - 1};
	for (int i = 0; i < 3; i++) {
		lv_obj_t *field = fields[i] = lv_textarea_create(rows);
		lv_textarea_set_one_line(field, true);
		lv_textarea_set_max_length(field, limits[i]);
		lv_textarea_set_placeholder_text(field, tr(labels[i]));
		lv_obj_set_size(field, lv_pct(100), 54);
		lv_obj_add_style(field, &theme_style_card, 0);
		lv_obj_set_style_pad_all(field, 10, 0);
		lv_obj_set_style_text_font(field, &font_ui_24, 0);
		keyboard_style_caret(field);
		lv_obj_add_event_cb(field, field_touched, LV_EVENT_CLICKED, NULL);
	}
	pair_status = settingsrow_heading(rows, "");
	lv_obj_set_width(pair_status, lv_pct(100));
	lv_label_set_long_mode(pair_status, LV_LABEL_LONG_WRAP);
	settingsrow_action(rows, "syncthing_save_peer", save_pair, NULL);
	settingsrow_action(rows, "syncthing_import_pair", import_pair, NULL);
	keyboard = keyboard_create(pair_screen, cfg->screen_width, 308, fields[0], NULL, "ok", finish_editing, NULL);
	pagetimer_bind(lv_timer_create(refresh_pair, 300, NULL), pair_screen, NULL);
	switcher_attach_back_gesture(pair_screen);
}

static void build_id(gui_config_t *cfg) {
	id_screen = lv_obj_create(NULL);
	lv_obj_t *rows = settingsrow_page(id_screen, cfg, "syncthing_device_id");
	lv_obj_set_style_pad_row(rows, 22, 0);
	id_label = settingsrow_heading(rows, "");
	lv_obj_set_width(id_label, lv_pct(100));
	lv_label_set_long_mode(id_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_style_text_align(id_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_margin_top(id_label, 12, 0);
	id_qr = lv_qrcode_create(rows);
	lv_qrcode_set_size(id_qr, 220);
	lv_qrcode_set_dark_color(id_qr, lv_color_black());
	lv_qrcode_set_light_color(id_qr, lv_color_white());
	lv_obj_set_style_border_width(id_qr, 8, 0);
	lv_obj_set_style_border_color(id_qr, lv_color_white(), 0);
	pagetimer_bind(lv_timer_create(update_id, 300, NULL), id_screen, NULL);
	switcher_attach_back_gesture(id_screen);
}

static void load(lv_event_t *event) {
	gui_config_t *cfg = lv_event_get_user_data(event);
	lv_obj_remove_event_cb(syncthing_screen, load);
	lv_obj_t *rows = settingsrow_page(syncthing_screen, cfg, "Syncthing");
	lv_obj_set_style_pad_row(rows, 14, 0);
	enabled_row = settingsrow_toggle(rows, "syncthing_use", &enabled_switch, toggle);
	install_row = settingsrow_action(rows, "syncthing_install_from_card", install_clicked, NULL);
	pair_row = settingsrow_add(rows, "syncthing_pair_nas", NULL, open_pair, NULL);
	id_row = settingsrow_add(rows, "syncthing_device_id", NULL, open_id, NULL);
	home_status = settingsrow_heading(rows, "");
	lv_obj_set_style_margin_top(home_status, 8, 0);
	lv_obj_set_width(home_status, lv_pct(100));
	lv_label_set_long_mode(home_status, LV_LABEL_LONG_WRAP);
	build_pair(cfg);
	build_id(cfg);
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
