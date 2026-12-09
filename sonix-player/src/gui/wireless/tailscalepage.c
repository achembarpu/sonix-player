#include "tailscalepage.h"

#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/pagetimer.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/spinner.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/lang.h"
#include "src/system/net/tailscale.h"

lv_obj_t *tailscale_screen;
static lv_obj_t *tailscale_label, *tailscale_switch, *tailscale_qr, *qr_panel, *tailscale_login;
static lv_obj_t *tailscale_forget_row, *pending_spinner, *identity, *install_row, *toggle_row;
typedef struct {
	lv_obj_t *row;
	lv_obj_t *value;
} detail_t;
static detail_t node_name, node_ipv4, node_ipv6;
static char displayed_url[sizeof(((tailscale_status_t *)0)->auth_url)];

static void clear_login_data(void *data, size_t size) {
	volatile unsigned char *p = data;
	while (size--) {
		*p++ = 0;
	}
}

static void set_line(detail_t detail, const char *value) {
	lv_obj_set_hidden(detail.row, !*value);
	if (*value && strcmp(lv_label_get_text(detail.value), value)) {
		lv_label_set_text(detail.value, value);
	}
}

static void tailscale_tick(lv_timer_t *timer) {
	(void)timer;
	static const char *const labels[] = {
		[TAILSCALE_WAIT_WIFI] = "tailscale_wait_wifi",
		[TAILSCALE_STARTING] = "tailscale_starting",
		[TAILSCALE_SIGNING_IN] = "tailscale_signing_in",
		[TAILSCALE_SIGN_IN_FAILED] = "tailscale_sign_in_failed",
		[TAILSCALE_APPROVAL] = "tailscale_wait_approval",
		[TAILSCALE_FAILED] = "tailscale_failed",
		[TAILSCALE_FORGETTING] = "tailscale_forgetting",
		[TAILSCALE_FORGET_FAILED] = "tailscale_forget_failed",
		[TAILSCALE_INSTALLING] = "tailscale_installing",
		[TAILSCALE_INSTALL_FAILED] = "tailscale_install_failed",
		[TAILSCALE_INSTALL_NO_SPACE] = "addon_no_space",
	};
	tailscale_status_t current;
	tailscale_get_status(&current);
	bool busy = current.state == TAILSCALE_INSTALLING;
	bool available = tailscale_available();
	bool package = tailscale_package_available();
	const char *action = available ? "addon_update_from_card" : "syncthing_install_from_card";
	lv_obj_set_hidden(toggle_row, !available || busy);
	lv_obj_set_hidden(install_row, busy || (available && !package));
	lv_obj_set_state(install_row, LV_STATE_DISABLED, !package);
	lv_obj_t *name = settingsrow_name_label(install_row);
	if (strcmp(lv_label_get_text(name), tr(action))) {
		lv_label_set_text(name, tr(action));
	}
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
	bool have_qr = displayed_url[0] != 0;
	bool signing_in = current.state == TAILSCALE_SIGNING_IN;
	const char *status_key = labels[current.state];
	lv_obj_set_hidden(qr_panel, !have_qr);
	lv_obj_set_hidden(tailscale_label, have_qr || !status_key);
	lv_obj_set_hidden(pending_spinner, !signing_in && !busy);
	lv_obj_set_hidden(tailscale_forget_row, (!current.has_identity && current.state != TAILSCALE_FORGET_FAILED) ||
					  can_sign_in || signing_in || busy || have_qr || current.state == TAILSCALE_FORGETTING);
	set_line(node_name, current.dns_name);
	set_line(node_ipv4, current.ipv4);
	set_line(node_ipv6, current.ipv6);
	lv_obj_set_hidden(identity, current.state != TAILSCALE_CONNECTED ||
								   !(current.dns_name[0] || current.ipv4[0] || current.ipv6[0]));
	if (status_key && strcmp(lv_label_get_text(tailscale_label), tr(status_key)) != 0) {
		lv_label_set_text(tailscale_label, tr(status_key));
	}
	clear_login_data(&current, sizeof(current));
}

static void tailscale_page_unloaded(lv_event_t *event) {
	(void)event;
	tailscale_watch_status(false);
	clear_login_data(displayed_url, sizeof(displayed_url));
	lv_qrcode_update(tailscale_qr, " ", 1);
	lv_obj_set_hidden(qr_panel, true);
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

static void install_confirmed(void *unused) {
	(void)unused;
	if (!tailscale_install_package()) {
		confirm_notice("Tailscale", "tailscale_install_failed");
	}
	tailscale_tick(NULL);
}

static void install_clicked(lv_event_t *event) {
	(void)event;
	const char *action = tailscale_available() ? "addon_update_from_card" : "syncthing_install_from_card";
	confirm_show(action, "tailscale_install_confirm", NULL, install_confirmed, NULL);
}

static void tailscale_login_clicked(lv_event_t *event) {
	(void)event;
	tailscale_sign_in();
	tailscale_tick(NULL);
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

static detail_t detail_line(lv_obj_t *rows, const char *name) {
	lv_obj_t *row = lv_obj_create(rows);
	lv_obj_remove_style_all(row);
	lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_hor(row, 6, 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_t *label = lv_label_create(row);
	lv_obj_add_style(label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(label, &font_ui_18, 0);
	lv_label_set_text(label, name);
	lv_obj_t *value = lv_label_create(row);
	lv_obj_set_width(value, lv_pct(100));
	lv_label_set_long_mode(value, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(value, &theme_style_text, 0);
	lv_obj_set_style_text_font(value, &font_ui_22, 0);
	return (detail_t){.row = row, .value = value};
}

static void tailscale_page_loaded(lv_event_t *event) {
	gui_config_t *cfg = lv_event_get_user_data(event);
	lv_obj_remove_event_cb(tailscale_screen, tailscale_page_loaded);
	lv_obj_t *rows = settingsrow_page(tailscale_screen, cfg, "Tailscale");
	lv_obj_set_style_pad_row(rows, 14, 0);
	toggle_row = settingsrow_toggle(rows, "tailscale_use", &tailscale_switch, tailscale_toggle);
	install_row = settingsrow_action(rows, "syncthing_install_from_card", install_clicked, NULL);
	tailscale_label = settingsrow_heading(rows, "");
	tailscale_login = settingsrow_action(rows, "sign_in", tailscale_login_clicked, NULL);
	pending_spinner = spinner_create(rows, &icon_loader_big);
	qr_panel = lv_obj_create(rows);
	lv_obj_remove_style_all(qr_panel);
	lv_obj_set_size(qr_panel, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(qr_panel, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(qr_panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_margin_top(qr_panel, 28, 0);
	lv_obj_set_style_pad_row(qr_panel, 18, 0);
	lv_obj_set_scrollable(qr_panel, false);
	lv_obj_t *qr_frame = lv_obj_create(qr_panel);
	lv_obj_remove_style_all(qr_frame);
	lv_obj_set_size(qr_frame, 268, 268);
	lv_obj_set_style_bg_opa(qr_frame, LV_OPA_COVER, 0);
	lv_obj_set_style_bg_color(qr_frame, lv_color_white(), 0);
	lv_obj_set_scrollable(qr_frame, false);
	tailscale_qr = lv_qrcode_create(qr_frame);
	lv_qrcode_set_size(tailscale_qr, 220);
	lv_qrcode_set_dark_color(tailscale_qr, lv_color_black());
	lv_qrcode_set_light_color(tailscale_qr, lv_color_white());
	lv_obj_center(tailscale_qr);
	lv_obj_t *scan = lv_label_create(qr_panel);
	lv_label_set_text(scan, tr("tailscale_scan"));
	lv_obj_set_width(scan, lv_pct(100));
	lv_label_set_long_mode(scan, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(scan, &theme_style_text, 0);
	lv_obj_set_style_text_font(scan, &font_ui_22, 0);
	lv_obj_set_style_text_align(scan, LV_TEXT_ALIGN_CENTER, 0);
	identity = lv_obj_create(rows);
	lv_obj_remove_style_all(identity);
	lv_obj_set_size(identity, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(identity, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(identity, 16, 0);
	lv_obj_set_style_margin_top(identity, 12, 0);
	lv_obj_set_scrollable(identity, false);
	node_name = detail_line(identity, tr("tailscale_device_name"));
	node_ipv4 = detail_line(identity, "IPv4");
	node_ipv6 = detail_line(identity, "IPv6");
	tailscale_forget_row = settingsrow_action(rows, "tailscale_forget", tailscale_forget_clicked, NULL);
	lv_obj_set_style_margin_top(tailscale_forget_row, 22, 0);
	pagetimer_bind(lv_timer_create(tailscale_tick, 200, NULL), tailscale_screen, NULL);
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
