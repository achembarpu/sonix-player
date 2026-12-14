#include "librarysyncpage.h"

#include <stdint.h>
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
#include "src/system/net/librarysync.h"

static gui_config_t *config;
static lv_obj_t *screen, *edit_screen;
static lv_obj_t *status, *sync_row, *edit_row, *use_switch;
static lv_obj_t *playlists_pill, *full_library_pill;
static lv_obj_t *address_field, *token_field, *forget_row, *import_row;
static keyboard_t *keyboard;
static bool configured;

static void set_label(lv_obj_t *label, const char *text) {
	if (strcmp(lv_label_get_text(label), text)) {
		lv_label_set_text(label, text);
	}
}

static void paint_scope(void) {
	bool playlists_only = library_sync_playlists_only();
	settingsrow_pill_active(playlists_pill, playlists_only);
	settingsrow_pill_active(full_library_pill, !playlists_only);
}

static void refresh(lv_timer_t *timer) {
	(void)timer;
	bool enabled = library_sync_enabled();
	bool active = library_sync_active();
	const char *message = library_sync_status();
	if (!active) {
		message = !enabled ? "Off" : !configured ? "Setup needed" : message ? message : "Ready";
	}
	unsigned kib = library_sync_received_kib();
	char display[160];
	if ((active || (enabled && configured)) && kib) {
		snprintf(display, sizeof(display), "%s\n%s %u · %u.%u MiB", tr(message ? message : "Syncing library…"),
				 tr("Files received"), library_sync_files(), kib / 1024, kib % 1024 * 10 / 1024);
		set_label(status, display);
	} else {
		set_label(status, tr(message ? message : "Checking catalog…"));
	}
	set_label(settingsrow_name_label(sync_row), tr(active ? "Stop sync" : "Sync now"));
	lv_obj_set_state(sync_row, LV_STATE_DISABLED, !active && (!enabled || !configured));
	lv_obj_set_state(edit_row, LV_STATE_DISABLED, active);
	lv_obj_set_state(use_switch, LV_STATE_CHECKED, enabled);
	lv_obj_set_state(playlists_pill, LV_STATE_DISABLED, active);
	lv_obj_set_state(full_library_pill, LV_STATE_DISABLED, active);
}

static void sync_cb(lv_event_t *event) {
	(void)event;
	if (library_sync_active()) {
		library_sync_cancel();
	} else {
		library_sync_start();
	}
	refresh(NULL);
}

static void enabled_cb(lv_event_t *event) {
	library_sync_set_enabled(lv_obj_has_state(lv_event_get_target(event), LV_STATE_CHECKED));
	refresh(NULL);
}

static void scope_cb(lv_event_t *event) {
	bool playlists_only = (intptr_t)lv_event_get_user_data(event) != 0;
	if (playlists_only != library_sync_playlists_only()) {
		library_sync_set_playlists_only(playlists_only);
		paint_scope();
		refresh(NULL);
	}
}

static void hide_keyboard(void) {
	keyboard_set_visible(keyboard, false);
	keyboard_show_caret(address_field, false);
	keyboard_show_caret(token_field, false);
	lv_obj_set_hidden(import_row, false);
	lv_obj_set_hidden(forget_row, !configured);
}

static void keyboard_done_cb(lv_event_t *event) {
	(void)event;
	hide_keyboard();
}

static void field_cb(lv_event_t *event) {
	lv_obj_t *field = lv_event_get_target(event);
	keyboard_set_field(keyboard, field);
	keyboard_show_caret(address_field, field == address_field);
	keyboard_show_caret(token_field, field == token_field);
	lv_obj_set_hidden(import_row, true);
	lv_obj_set_hidden(forget_row, true);
	keyboard_set_visible(keyboard, true);
}

static void reset_fields(void) {
	char address[256] = "";
	configured = library_sync_address(address, sizeof(address));
	lv_textarea_set_text(address_field, address);
	lv_textarea_set_text(token_field, "");
	lv_textarea_set_placeholder_text(token_field, tr(configured ? "New personal API key" : "Personal API key"));
	keyboard_reset(keyboard);
	hide_keyboard();
	refresh(NULL);
}

static void clear_token_cb(lv_event_t *event) {
	(void)event;
	lv_textarea_set_text(token_field, "");
}

static void save_cb(lv_event_t *event) {
	(void)event;
	if (!library_sync_save_source(lv_textarea_get_text(address_field), lv_textarea_get_text(token_field))) {
		gui_notify_popup(tr("Check HTTPS address and API key"));
		return;
	}
	reset_fields();
	switch_screen_return_to(screen);
}

static void import_cb(lv_event_t *event) {
	(void)event;
	library_sync_import_source();
	reset_fields();
}

static void forget_source(void *user) {
	(void)user;
	library_sync_forget_source();
	reset_fields();
}

static void forget_cb(lv_event_t *event) {
	(void)event;
	confirm_show(tr("Forget library source?"), NULL, tr("Forget source"), forget_source, NULL);
}

static lv_obj_t *add_field(lv_obj_t *parent, const char *name, unsigned max_length) {
	lv_obj_t *field = lv_textarea_create(parent);
	lv_textarea_set_one_line(field, true);
	lv_textarea_set_max_length(field, max_length);
	lv_textarea_set_placeholder_text(field, tr(name));
	lv_obj_set_width(field, LV_PCT(100));
	lv_obj_set_height(field, 64);
	lv_obj_add_style(field, &theme_style_card, 0);
	lv_obj_set_style_border_width(field, 0, 0);
	lv_obj_set_style_shadow_width(field, 0, 0);
	lv_obj_set_style_pad_all(field, 14, 0);
	lv_obj_set_style_text_font(field, &font_ui_24, 0);
	keyboard_style_caret(field);
	lv_obj_add_event_cb(field, field_cb, LV_EVENT_CLICKED, NULL);
	return field;
}

static void edit_cb(lv_event_t *event) {
	(void)event;
	if (!edit_screen) {
		edit_screen = lv_obj_create(NULL);
		lv_obj_t *content = settingsrow_page(edit_screen, config, "Edit connection");
		settingsrow_title_corner_slots(settingsrow_page_title(edit_screen), config, 0);
		lv_obj_set_style_pad_row(content, 14, 0);
		settingsrow_heading(content, "Aurral HTTPS address");
		address_field = add_field(content, "https://", 255);
		settingsrow_heading(content, "Aurral API key");
		token_field = add_field(content, "Personal API key", 128);
		keyboard_style_password(token_field, 0);
		settingsrow_action(content, "Save", save_cb, NULL);
		import_row = settingsrow_action(content, "Import setup file", import_cb, NULL);
		forget_row = settingsrow_action(content, "Forget source", forget_cb, NULL);
		keyboard = keyboard_create(edit_screen, config->screen_width, 308, address_field, NULL,
								   tr("done"), keyboard_done_cb, NULL);
		lv_obj_add_event_cb(edit_screen, clear_token_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
		switcher_attach_back_gesture(edit_screen);
	}
	reset_fields();
	switch_screen(edit_screen);
}

void librarysyncpage_init(gui_config_t *cfg) { config = cfg; }

void librarysyncpage_open(void) {
	if (!screen) {
		screen = lv_obj_create(NULL);
		lv_obj_t *content = settingsrow_page(screen, config, "Library Sync");
		settingsrow_title_corner_slots(settingsrow_page_title(screen), config, 0);
		lv_obj_set_style_pad_row(content, 14, 0);
		status = lv_label_create(content);
		lv_obj_set_width(status, LV_PCT(100));
		lv_obj_set_style_pad_ver(status, 12, 0);
		lv_obj_set_style_pad_hor(status, 14, 0);
		lv_obj_add_style(status, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(status, &font_ui_24, 0);
		settingsrow_toggle(content, "Use Library Sync", &use_switch, enabled_cb);
		lv_obj_t *pills = NULL;
		settingsrow_pills(content, "Sync scope", &pills);
		playlists_pill = settingsrow_pill(pills, "playlists", 1, scope_cb);
		full_library_pill = settingsrow_pill(pills, "Full library", 0, scope_cb);
		lv_obj_set_style_opa(playlists_pill, LV_OPA_50, LV_STATE_DISABLED);
		lv_obj_set_style_opa(full_library_pill, LV_OPA_50, LV_STATE_DISABLED);
		theme_register_refresh(paint_scope);
		sync_row = settingsrow_action(content, "Sync now", sync_cb, NULL);
		edit_row = settingsrow_add(content, "Edit connection", NULL, edit_cb, NULL);
		lv_obj_add_style(sync_row, &theme_style_card, LV_STATE_DISABLED);
		lv_obj_add_style(edit_row, &theme_style_card, LV_STATE_DISABLED);
		lv_obj_set_style_opa(sync_row, LV_OPA_50, LV_STATE_DISABLED);
		lv_obj_set_style_opa(edit_row, LV_OPA_50, LV_STATE_DISABLED);
		pagetimer_bind(lv_timer_create(refresh, 400, NULL), screen, NULL);
		switcher_attach_back_gesture(screen);
	}
	char address[256];
	configured = library_sync_address(address, sizeof(address));
	paint_scope();
	refresh(NULL);
	switch_screen(screen);
}
