#include "streaming.h"

#include "lvgl/lvgl.h"

#include "src/gui/shell/gridpage.h"
#include "src/gui/shell/icons.h"
#include "src/gui/streaming/podcastpage.h"
#include "src/gui/streaming/qobuzpage.h"
#include "src/gui/streaming/radiopage.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/streaming/tidalpage.h"
#include "src/gui/streaming/subsonicpage.h"

lv_obj_t *streaming_screen;
static gui_config_t *streaming_cfg;

static void open_subsonic(void) {
	if (!subsonic_screen) {
		subsonicpage_init(streaming_cfg);
	}
	switch_screen(subsonic_screen);
}

static void build_streaming(lv_event_t *event) {
	lv_obj_remove_event_cb(streaming_screen, build_streaming);
	gui_config_t *cfg = lv_event_get_user_data(event);
	const grid_entry_t entries[] = {
		{"tidal", &icon_menu_tidal, &tidal_screen, NULL},
		{"qobuz", &icon_menu_qobuz, &qobuz_screen, NULL},
		{"radio", &icon_menu_radio, &radiopage_screen, NULL},
		{"podcasts", &icon_menu_podcast, &podcast_screen, NULL},
		{"Subsonic", &icon_menu_subsonic, NULL, open_subsonic},
	};

	// Two columns and three rows of tile, exactly like Music and Wireless, so a
	// tile here is the same size as a tile there.
	gridpage_build(streaming_screen, cfg, entries, (int)(sizeof(entries) / sizeof(entries[0])), 2, 3, true);

	settingsrow_title(streaming_screen, cfg, "streaming");
}

void streaming_init(gui_config_t *cfg) {
	streaming_cfg = cfg;
	qobuzpage_init(cfg);
	tidalpage_init(cfg);
	podcastpage_init(cfg);
	lv_obj_add_event_cb(streaming_screen, build_streaming, LV_EVENT_SCREEN_LOAD_START, cfg);
}
