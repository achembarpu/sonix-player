#include "syncthingpage.h"

#include <string.h>

#include "src/gui/shell/confirm.h"
#include "src/gui/shell/pagetimer.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/system/core/lang.h"
#include "src/system/device/sysinfo.h"
#include "src/system/net/syncthing.h"

lv_obj_t *syncthing_screen;
static lv_obj_t *enabled_switch, *tailnet_row, *tailnet_switch, *status_label;

static void refresh(lv_timer_t *timer) {
	(void)timer;
	static const char *const labels[] = {
		[SYNCTHING_OFF] = "connecting",
		[SYNCTHING_INSTALL] = "syncthing_install",
		[SYNCTHING_CARD] = "syncthing_card",
		[SYNCTHING_WIFI] = "tailscale_wait_wifi",
		[SYNCTHING_TAILNET] = "syncthing_tailnet_wait",
		[SYNCTHING_RUNNING] = "syncthing_running",
		[SYNCTHING_FAILED] = "syncthing_failed",
	};
	bool enabled = syncthing_enabled();
	syncthing_status_t status = syncthing_status();
	lv_obj_set_state(enabled_switch, LV_STATE_CHECKED, enabled);
	lv_obj_set_state(tailnet_switch, LV_STATE_CHECKED, syncthing_via_tailnet());
	lv_obj_set_hidden(tailnet_row, !enabled);
	lv_obj_set_hidden(status_label, !enabled && status != SYNCTHING_FAILED);
	const char *current = tr(labels[status]);
	if (strcmp(lv_label_get_text(status_label), current) != 0) {
		lv_label_set_text(status_label, current);
	}
}

static void toggle(lv_event_t *event) {
	lv_obj_t *control = lv_event_get_target(event);
	bool on = lv_obj_has_state(control, LV_STATE_CHECKED);
	bool saved = control == enabled_switch ? syncthing_set_enabled(on) : syncthing_set_via_tailnet(on);
	if (!saved) {
		confirm_notice("Syncthing", "syncthing_settings_failed");
	}
	refresh(NULL);
}

static void load(lv_event_t *event) {
	gui_config_t *cfg = lv_event_get_user_data(event);
	lv_obj_remove_event_cb(syncthing_screen, load);
	lv_obj_t *rows = settingsrow_page(syncthing_screen, cfg, "Syncthing");
	lv_obj_set_style_pad_row(rows, 14, 0);
	settingsrow_toggle(rows, "syncthing_use", &enabled_switch, toggle);
	tailnet_row = settingsrow_toggle(rows, "syncthing_via_tailscale", &tailnet_switch, toggle);
	status_label = settingsrow_heading(rows, "");
	lv_obj_set_style_margin_top(status_label, 8, 0);
	pagetimer_bind(lv_timer_create(refresh, 500, NULL), syncthing_screen, NULL);
	refresh(NULL);
}

void syncthingpage_init(gui_config_t *cfg) {
	if (strcmp(sysinfo_device_name(), "HiBy R1") == 0) {
		syncthing_screen = lv_obj_create(NULL);
		switcher_attach_back_gesture(syncthing_screen);
		lv_obj_add_event_cb(syncthing_screen, load, LV_EVENT_SCREEN_LOADED, cfg);
	}
}
