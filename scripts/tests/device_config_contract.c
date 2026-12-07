#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "src/system/core/config.h"

static void write_file(const char *path, const char *text) {
	FILE *file = fopen(path, "w");
	assert(file);
	assert(fputs(text, file) >= 0);
	assert(fclose(file) == 0);
}

int main(int argc, char **argv) {
	assert(argc == 2);
	char persistent[512], profile[512];
	assert(snprintf(persistent, sizeof(persistent), "%s/device.ini", argv[1]) < (int)sizeof(persistent));
	assert(snprintf(profile, sizeof(profile), "%s/profile.ini", argv[1]) < (int)sizeof(profile));

	assert(config_init_device(persistent, NULL));
	assert(!config_init_device(persistent, profile));
	assert(!config_get_bool("system", "adb", false));
	assert(access(profile, F_OK) != 0);

	write_file(persistent, "[ui]\nlanguage = English\ntheme = dark\n"
						   "[clock]\nconfigured = 1\nzone = Etc/UTC\n"
						   "[system]\ndevoptions_unlocked = 1\nadb = 1\n[subsonic]\nserver = fixture.invalid\n");
	assert(!config_init_device(persistent, ""));
	assert(config_get_bool("system", "adb", false));
	assert(config_get_bool("system", "devoptions_unlocked", false));
	assert(config_get("subsonic", "server", NULL));

	assert(!config_init_device(persistent, profile));
	assert(strcmp(config_path(), profile) == 0);
	assert(strcmp(config_get("ui", "language", ""), "English") == 0);
	assert(config_get_bool("clock", "configured", false));
	assert(strcmp(config_get("clock", "zone", ""), "Etc/UTC") == 0);
	assert(config_get_bool("system", "adb", false));
	assert(config_get_bool("system", "devoptions_unlocked", false));
	assert(!config_get("ui", "theme", NULL));
	assert(!config_get("subsonic", "server", NULL));
	assert(config_init(profile) && config_get_bool("system", "adb", false));

	write_file(profile, "[system]\nadb = 0\n");
	assert(!config_init_device(persistent, profile));
	assert(!config_get_bool("system", "adb", true));
	assert(!config_get("ui", "language", NULL));
	assert(!config_init_device(persistent, persistent));
	assert(config_get_bool("system", "adb", false));
	assert(config_get("subsonic", "server", NULL));

	assert(unlink(persistent) == 0);
	assert(symlink("missing.ini", persistent) == 0);
	assert(!config_init_device(persistent, NULL));
	assert(!config_get_bool("system", "adb", false));
	puts("PASS persistent settings, seeded test profiles, and first-install cleanup gating");
}
