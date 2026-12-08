#include "morepage.h"

#include "lvgl/lvgl.h"

#include "src/gui/audio/dacpage.h"
#include "src/gui/audio/metronomepage.h"
#include "src/gui/ebook/ebookpage.h"
#include "src/gui/ebook/ebookreader.h"
#include "src/gui/ebook/ebookmarkspage.h"
#include "src/gui/ebook/ebooksettings.h"
#include "src/gui/flappybird/flappybird.h"
#include "src/gui/library/filespage.h"
#include "src/gui/library/imageview.h"
#include "src/gui/library/textview.h"
#include "src/gui/gearboy/gearboypage.h"
#include "src/gui/gearboy/gearboyplay.h"
#include "src/gui/gearboy/gearboysettings.h"
#include "src/gui/shell/gridpage.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"

lv_obj_t *morepage_screen;

// Keep each optional feature out of the boot path until its tile is used.
static gui_config_t *more_cfg;

#if GB_CORE
static void open_gearboy(void) {
	static bool built;
	if (!built) {
		gearboyplay_init(more_cfg);
		gearboysettings_init(more_cfg);
		gearboypage_init(more_cfg);
		built = true;
	}
	switch_screen(gearboypage_screen);
}
#endif

static void open_books(void) {
	static bool built;
	if (!built) {
		ebookreader_init(more_cfg);
		ebookmarkspage_init(more_cfg);
		ebooksettings_init(more_cfg);
		ebookpage_init(more_cfg);
		built = true;
	}
	ebookpage_open();
}

static void open_files(void) {
	static bool built;
	if (!built) {
		textview_init(more_cfg);
		imageview_init(more_cfg);
		filespage_init(more_cfg);
		built = true;
	}
	filespage_open();
}

static void open_flappybird(void) {
	static bool built;
	if (!built) {
		flappybird_init(more_cfg);
		built = true;
	}
	flappybird_open();
}

static void open_metronome(void) {
	static bool built;
	if (!built) {
		metronomepage_init(more_cfg);
		built = true;
	}
	switch_screen(metronomepage_screen);
}

void morepage_init(gui_config_t *cfg) {
	more_cfg = cfg;
	const grid_entry_t entries[] = {
		{"dac", &icon_menu_dac, &dacpage_screen, NULL},
#if GB_CORE
		// The Game Boy emulator. Present only when the binary was built with
		// GB=1 (see the Makefile).
		{"gearboy", &icon_menu_gearboy, NULL, open_gearboy},
#endif
		// An action rather than a screen: the shelf reads the Ebook folder again
		// every time it is opened, so a book copied onto the card turns up
		// without a restart.
		{"books", &icon_menu_books, NULL, open_books},
		// An action for the same reason the shelf is one: the listing is read
		// when the page is entered, so a card that changed under the player
		// shows what is on it now.
		{"file_explorer", &icon_menu_file_explorer, NULL, open_files},
		// An action: the artwork is read from the resource tree on the way in.
		{"flappy_bird", &icon_menu_flappy_bird, NULL, open_flappybird},
		{"metronome", &icon_menu_metronome, NULL, open_metronome},
	};

	// Two columns by three rows, like the Music and Wireless pages, so a tile
	// here is exactly the size of a tile there. The grid is laid out as full
	// even with fewer entries, so the only tile sits where it would with six --
	// top left -- instead of floating in the middle of a page of its own.
	gridpage_build(morepage_screen, cfg, entries, (int)(sizeof(entries) / sizeof(entries[0])), 2, 3, true);

	settingsrow_title(morepage_screen, cfg, "more");
}
