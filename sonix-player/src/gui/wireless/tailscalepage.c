#include "tailscalepage.h"

#include <string.h>

#include "src/gui/shell/confirm.h"
#include "src/gui/shell/pagetimer.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/system/core/lang.h"
#include "src/system/net/tailscale.h"

lv_obj_t *tailscale_screen;
static lv_obj_t *tailscale_label, *tailscale_switch, *tailscale_qr, *tailscale_login;
static char displayed_url[sizeof(((tailscale_status_t *)0)->auth_url)];

static void clear_login_data(void *data, size_t size) {
	volatile unsigned char *p = data;
	while (size--) {
		*p++ = 0;
	}
}

static void tailscale_tick(lv_timer_t *timer) {
	(void)timer;
	static const char *const labels[] = {
		[TAILSCALE_OFF] = "off",
		[TAILSCALE_WAIT_WIFI] = "tailscale_wait_wifi",
		[TAILSCALE_STARTING] = "tailscale_starting",
		[TAILSCALE_SIGN_IN] = "tailscale_sign_in_needed",
		[TAILSCALE_SIGN_IN_FAILED] = "tailscale_sign_in_failed",
		[TAILSCALE_APPROVAL] = "tailscale_wait_approval",
		[TAILSCALE_CONNECTED] = "tailscale_connected",
		[TAILSCALE_FAILED] = "tailscale_failed",
		[TAILSCALE_FORGETTING] = "tailscale_forgetting",
		[TAILSCALE_FORGET_FAILED] = "tailscale_forget_failed",
	};
	tailscale_status_t current;
	tailscale_get_status(&current);
	if (tailscale_enabled()) {
		lv_obj_add_state(tailscale_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(tailscale_switch, LV_STATE_CHECKED);
	}
	bool can_sign_in = current.state == TAILSCALE_SIGN_IN || current.state == TAILSCALE_SIGN_IN_FAILED;
	lv_obj_set_hidden(tailscale_login, !can_sign_in || current.auth_url[0] != 0);
	if (strcmp(displayed_url, current.auth_url) != 0) {
		if (current.auth_url[0] &&
			lv_qrcode_update(tailscale_qr, current.auth_url, strlen(current.auth_url)) == LV_RESULT_OK) {
			memcpy(displayed_url, current.auth_url, sizeof(displayed_url));
		} else {
			clear_login_data(displayed_url, sizeof(displayed_url));
			lv_qrcode_update(tailscale_qr, " ", 1);
		}
	}
	lv_obj_set_hidden(tailscale_qr, !displayed_url[0]);
	const char *label = tr(displayed_url[0] ? "tailscale_scan" : labels[current.state]);
	if (strcmp(lv_label_get_text(tailscale_label), label) != 0) {
		lv_label_set_text(tailscale_label, label);
	}
	clear_login_data(&current, sizeof(current));
}

static void tailscale_page_unloaded(lv_event_t *event) {
	(void)event;
	tailscale_watch_status(false);
	clear_login_data(displayed_url, sizeof(displayed_url));
	lv_qrcode_update(tailscale_qr, " ", 1);
	lv_obj_set_hidden(tailscale_qr, true);
}

static void tailscale_toggle(lv_event_t *event) {
	bool on = lv_obj_has_state(lv_event_get_target(event), LV_STATE_CHECKED);
	tailscale_status_t current;
	tailscale_get_status(&current);
	if (!tailscale_set_enabled(on)) {
		const char *error = current.state == TAILSCALE_FORGET_FAILED ? "tailscale_forget_failed" : "tailscale_failed";
		confirm_notice("Tailscale", error);
	}
	clear_login_data(&current, sizeof(current));
	tailscale_tick(NULL);
}

static void tailscale_login_clicked(lv_event_t *event) {
	(void)event;
	tailscale_sign_in();
}

static void tailscale_forget_confirmed(void *user) {
	(void)user;
	if (!tailscale_forget()) {
		confirm_notice("Tailscale", "tailscale_forget_failed");
	}
	tailscale_tick(NULL);
}

static void tailscale_forget_clicked(lv_event_t *event) {
	(void)event;
	confirm_show("tailscale_forget", "tailscale_forget_note", "tailscale_forget", tailscale_forget_confirmed, NULL);
}

static void tailscale_page_opened(lv_event_t *event) {
	(void)event;
	tailscale_watch_status(true);
	tailscale_tick(NULL);
}

static void tailscale_page_loaded(lv_event_t *event) {
	gui_config_t *cfg = lv_event_get_user_data(event);
	lv_obj_remove_event_cb(tailscale_screen, tailscale_page_loaded);
	lv_obj_t *rows = settingsrow_page(tailscale_screen, cfg, "Tailscale");
	settingsrow_toggle(rows, "tailscale_use", &tailscale_switch, tailscale_toggle);
	tailscale_label = settingsrow_heading(rows, "");
	tailscale_login = settingsrow_action(rows, "sign_in", tailscale_login_clicked, NULL);
	tailscale_qr = lv_qrcode_create(rows);
	lv_qrcode_set_size(tailscale_qr, 220);
	lv_qrcode_set_dark_color(tailscale_qr, lv_color_black());
	lv_qrcode_set_light_color(tailscale_qr, lv_color_white());
	settingsrow_action(rows, "tailscale_forget", tailscale_forget_clicked, NULL);
	pagetimer_bind(lv_timer_create(tailscale_tick, 500, NULL), tailscale_screen, NULL);
	lv_obj_add_event_cb(tailscale_screen, tailscale_page_unloaded, LV_EVENT_SCREEN_UNLOADED, NULL);
	lv_obj_add_event_cb(tailscale_screen, tailscale_page_opened, LV_EVENT_SCREEN_LOADED, NULL);
	tailscale_page_opened(NULL);
}


void tailscalepage_init(gui_config_t *cfg) {
	if (tailscale_settings_visible()) {
		tailscale_screen = lv_obj_create(NULL);
		switcher_attach_back_gesture(tailscale_screen);
		lv_obj_add_event_cb(tailscale_screen, tailscale_page_loaded, LV_EVENT_SCREEN_LOADED, cfg);
	}
}
