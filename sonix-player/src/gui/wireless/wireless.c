#include "wireless.h"

#include "lvgl/lvgl.h"

#include "src/gui/wireless/airplay.h"
#include "src/gui/bluetooth/btsettings.h"
#include "src/gui/wireless/dlna.h"
#include "src/gui/shell/gridpage.h"
#include "src/gui/wireless/sonixlink.h"
#include "src/gui/wireless/syncthingpage.h"
#include "src/gui/wireless/tailscalepage.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/wireless/wifisettings.h"
#include "src/gui/wireless/wifitransfer.h"

lv_obj_t *wireless_screen;

void wireless_init(gui_config_t *cfg) {
	tailscalepage_init(cfg);
	syncthingpage_init(cfg);
	grid_entry_t entries[] = {
		{"wi_fi", &icon_menu_wifi_settings, &wifisettings_screen, NULL},
		{"bluetooth", &icon_menu_bluetooth, &btsettings_screen, NULL},
		{"Tailscale", &icon_menu_tailscale, &tailscale_screen, NULL},
		{"Syncthing", &icon_menu_sonixlink, &syncthing_screen, NULL},
		{"airplay", &icon_menu_airplay, &airplay_screen, NULL},
		{"transfer", &icon_menu_wifi_transfer, &wifitransfer_screen, NULL},
		{"sonixlink", &icon_menu_sonixlink, &sonixlink_screen, NULL},
		{"dlna", &icon_menu_dlna, &dlna_screen, NULL},
	};

	int count = 0;
	for (size_t i = 0; i < sizeof(entries) / sizeof(*entries); i++) {
		if (*entries[i].target) {
			entries[count++] = entries[i];
		}
	}
	lv_obj_t *grid = gridpage_build(wireless_screen, cfg, entries, count, 2, 3, true);
	if (count > 6) {
		gridpage_set_scrolling(grid);
	}

	settingsrow_title(wireless_screen, cfg, "wireless");
}
