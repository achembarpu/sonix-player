#include "src/system/device/firmware.h"
#include "src/system/device/restart.h"
#include "src/system/device/sysinfo.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *card;
static const char *armed_marker;
static unsigned arm_calls, release_calls, restart_calls;
static bool cable, attach_during_sync, fail_arm, fail_restart;

const char *storage_sd_root(void) { return card; }
const char *config_get(const char *section, const char *key, const char *fallback) {
	(void)section;
	(void)key;
	return fallback;
}
const sysinfo_model_t *sysinfo_model(void) {
	static const sysinfo_model_t r1 = {.update_stem = "r1"};
	return &r1;
}
const char *sysinfo_device_name(void) { return "HiBy R1"; }
bool usb_vbus_present(void) { return cable; }
void device_state_remember_flush(void) {}
void audio_stop(void) {}
void qobuzcache_clear_on_exit(void) {}
void tidalcache_clear_on_exit(void) {}
void podcastcache_clear_on_exit(void) {}
void dlna_clear_on_exit(void) {}
void clock_shutdown(void) {}
void storage_release_for_shutdown(void) { release_calls++; }

static void put(const char *name, const char *value) {
	FILE *f = fopen(name, "w");
	assert(f && fputs(value, f) >= 0 && fclose(f) == 0);
}

FILE *__real_fopen(const char *name, const char *mode);
FILE *__wrap_fopen(const char *name, const char *mode) {
	return __real_fopen(strcmp(name, "/sys/class/mtd/mtd5/name") == 0 ? "partition" : name, mode);
}

int __real_open(const char *name, int flags, ...);
int __wrap_open(const char *name, int flags, ...) {
	if (strcmp(name, "/dev/kmsg") == 0) {
		return -1;
	}
	if (strcmp(name, "/usr/data/.sonix-last-restart") == 0) {
		return __real_open("restart.log", flags, 0600);
	}
	assert(strcmp(name, "/dev/mtd5") == 0 && (flags & O_ACCMODE) == O_RDONLY);
	return __real_open("selector", flags);
}

int __wrap_system(const char *command) {
	if (strcmp(command, "/usr/bin/bootmode.sh Recovery") == 0) {
		assert(!cable && !release_calls && !restart_calls);
		arm_calls++;
		put("selector", armed_marker);
		return fail_arm ? 1 : 0;
	}
	assert(strcmp(command, "/sbin/reboot") == 0 && release_calls == 1);
	restart_calls++;
	return fail_restart ? 1 : 0;
}

void __wrap_sync(void) {
	if (attach_during_sync) {
		cable = true;
	}
}

static void reset(void) {
	arm_calls = release_calls = restart_calls = 0;
	cable = attach_during_sync = fail_arm = fail_restart = false;
	armed_marker = "ota:kernel2 ";
	put("partition", "ota\n");
	put("selector", "ota:kernel  ");
}

static void expect(firmware_update_result_t result, unsigned arms) {
	assert(firmware_update_prepare() == result);
	assert(arm_calls == arms && release_calls == (result == FIRMWARE_UPDATE_READY));
	assert(restart_calls == 0);
	if (result == FIRMWARE_UPDATE_READY) {
		assert(restart_request("firmware update") != fail_restart && restart_calls == 1);
	}
}

int main(int argc, char **argv) {
	assert(argc == 2 && chdir(argv[1]) == 0);
	card = argv[1];
	reset();
	expect(FIRMWARE_UPDATE_NO_FILE, 0);
	put("R1.UPT", "disposable fixture");

	cable = true;
	expect(FIRMWARE_UPDATE_USB_CONNECTED, 0);
	reset();
	attach_during_sync = true;
	expect(FIRMWARE_UPDATE_USB_CONNECTED, 0);

	reset();
	put("partition", "userdata\n");
	expect(FIRMWARE_UPDATE_ARM_UNCERTAIN, 0);
	reset();
	armed_marker = "ota:kernel  ";
	expect(FIRMWARE_UPDATE_ARM_FAILED, 1);
	reset();
	fail_arm = true;
	armed_marker = "ota:kernel  ";
	expect(FIRMWARE_UPDATE_ARM_FAILED, 1);
	reset();
	armed_marker = "ota:kernel2"; // Short read after the vendor command succeeds.
	expect(FIRMWARE_UPDATE_ARM_UNCERTAIN, 1);

	reset();
	expect(FIRMWARE_UPDATE_READY, 1);
	reset();
	fail_arm = true;
	expect(FIRMWARE_UPDATE_READY, 1); // The marker was written despite the exit status.
	reset();
	put("selector", "ota:kernel2 ");
	expect(FIRMWARE_UPDATE_READY, 0);
	reset();
	fail_restart = true;
	expect(FIRMWARE_UPDATE_READY, 1);
	FILE *log = fopen("restart.log", "r");
	char stage[128];
	struct stat mode;
	assert(log && fgets(stage, sizeof(stage), log) && fclose(log) == 0);
	assert(strstr(stage, "init restart request failed"));
	assert(stat("restart.log", &mode) == 0 && (mode.st_mode & 0777) == 0600);
	puts("R1 reboot handoff: ok");
}
