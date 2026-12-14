#include "firmware.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/system/audio/audio.h"
#include "src/system/device/clock.h"
#include "src/system/core/config.h"
#include "src/system/streaming/qobuzcache.h"
#include "src/system/streaming/podcastcache.h"
#include "src/system/streaming/tidalcache.h"
#include "src/system/remote/dlna.h"
#include "src/system/device/restart.h"
#include "src/system/device/sysinfo.h"
#include "src/system/device/system.h"
#include "src/system/device/usb.h"
#include "src/system/playback/device_state.h"


// The card is scanned once and every name compared case-insensitively,
// rather than guessing at spellings: FAT is case-insensitive but exFAT and
// ext4 are not, and a file written by Windows can land as UPDATE.UPT while
// the stock player only ever looks for update.upt. One readdir covers them
// all -- and there is no cheaper way to be right about it.
static bool find_in_dir(const char *root, const char *stem, char *out, size_t out_size) {
	char wanted[80];
	snprintf(wanted, sizeof(wanted), "%s.upt", stem);

	DIR *dir = opendir(root);
	if (!dir) {
		return false;
	}

	bool found = false;
	struct dirent *de;
	while (!found && (de = readdir(dir)) != NULL) {
		if (strcasecmp(de->d_name, wanted) != 0) {
			continue;
		}
		snprintf(out, out_size, "%s/%s", root, de->d_name);

		struct stat st;
		if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) {
			found = true;
		}
	}

	closedir(dir);
	if (!found) {
		out[0] = '\0';
	}
	return found;
}

const char *firmware_update_stem(void) {
	// ONLY the name of THIS model -- deliberately NOT the stock binary's
	// "update.upt" fallback.
	//
	// The recovery kernel does not check what it is given: a .upt built for
	// another HiBy model, dropped on the card under the generic name, would be
	// written to the flash exactly the same way, and the device would not come
	// back. "update.upt" is a name anyone might use for anything; "r3proii.upt"
	// is a claim about which player the file is for.
	//
	// An unrecognised player therefore gets no name at all: a fallback would
	// hand an R1 the R3 Pro II's image. The config key is the way out for
	// anyone who knows what they are doing.
	const char *name = config_get("firmware", "name", "");
	if (name && *name) {
		return name;
	}
	const sysinfo_model_t *model = sysinfo_model();
	if (!model) {
		fprintf(stderr, "firmware: device-name in system-info.json names no player this build knows"
						" ('%s'); no update file will be looked for\n",
				sysinfo_device_name());
		return NULL;
	}
	return model->update_stem;
}

bool firmware_update_file_find(char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return false;
	}
	out[0] = '\0';

	const char *root = storage_sd_root();
	if (!root || !*root) {
		return false;
	}

	const char *name = firmware_update_stem();
	if (!name) {
		return false;
	}
	return find_in_dir(root, name, out, out_size);
}

#ifndef HOST_BUILD
typedef enum { BOOT_UNKNOWN, BOOT_NORMAL, BOOT_RECOVERY } boot_mode_t;

static boot_mode_t r1_boot_mode(void) {
	FILE *name = fopen("/sys/class/mtd/mtd5/name", "r");
	if (!name) {
		return BOOT_UNKNOWN;
	}
	char partition[16];
	bool ota = fgets(partition, sizeof(partition), name) && strcmp(partition, "ota\n") == 0;
	fclose(name);
	if (!ota) {
		return BOOT_UNKNOWN;
	}

	// Read the MTD character device directly after the stock writer closes
	// it. Both stock selector strings are padded with spaces.
	static const char recovery[] = "ota:kernel2 ";
	static const char normal[] = "ota:kernel ";
	char marker[sizeof(recovery) - 1];
	int fd = open("/dev/mtd5", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return BOOT_UNKNOWN;
	}
	ssize_t count = read(fd, marker, sizeof(marker));
	close(fd);
	if (count != sizeof(marker)) {
		return BOOT_UNKNOWN;
	}
	if (memcmp(marker, recovery, sizeof(recovery) - 1) == 0) {
		return BOOT_RECOVERY;
	}
	return memcmp(marker, normal, sizeof(normal) - 1) == 0 ? BOOT_NORMAL : BOOT_UNKNOWN;
}
#endif

firmware_update_result_t firmware_update_prepare(void) {
	char path[512];
	if (!firmware_update_file_find(path, sizeof(path))) {
		return FIRMWARE_UPDATE_NO_FILE;
	}
#ifdef HOST_BUILD
	printf("firmware: (host build) would prepare recovery\n");
	return FIRMWARE_UPDATE_SIMULATED;
#else
	const sysinfo_model_t *model = sysinfo_model();
	bool r1 = model && strcmp(model->update_stem, "r1") == 0;
	if (r1 && usb_vbus_present()) {
		return FIRMWARE_UPDATE_USB_CONNECTED;
	}
	boot_mode_t before = r1 ? r1_boot_mode() : BOOT_NORMAL;
	if (before == BOOT_UNKNOWN) {
		restart_trace("firmware update", "could not read current boot selector");
		return FIRMWARE_UPDATE_ARM_UNCERTAIN;
	}

	if (before != BOOT_RECOVERY) {
		// Flush the staged file before arming recovery. Leave the card mounted
		// until we know the selector took, so the player can report a failure.
		sync();
		if (r1 && usb_vbus_present()) {
			return FIRMWARE_UPDATE_USB_CONNECTED;
		}
		restart_trace("firmware update", "arming recovery");
		int rc = system("/usr/bin/bootmode.sh Recovery");
		if (rc != 0) {
			fprintf(stderr, "firmware: bootmode.sh Recovery failed (status %d)\n", rc);
		}
		// The R1 bootloader uses the bytes in NAND, so readback is authoritative
		// even when the vendor script reports an error.
		boot_mode_t after = r1 ? r1_boot_mode() : (rc == 0 ? BOOT_RECOVERY : BOOT_NORMAL);
		if (after != BOOT_RECOVERY) {
			restart_trace("firmware update",
					  after == BOOT_NORMAL ? "recovery was not armed" : "boot selector unreadable after arming");
			return after == BOOT_NORMAL ? FIRMWARE_UPDATE_ARM_FAILED : FIRMWARE_UPDATE_ARM_UNCERTAIN;
		}
	}

	restart_trace("firmware update", "recovery armed; releasing card");
	device_state_remember_flush();
	audio_stop();

	// The streaming caches (tracks and covers) survive no power cycle, the
	// update's included.
	qobuzcache_clear_on_exit();
	tidalcache_clear_on_exit();
	podcastcache_clear_on_exit();
	dlna_clear_on_exit();

	// The clock goes into the RTC on the way out, like every other exit path
	// -- recovery reboots the device a second time when it is done, and the
	// time would otherwise be whatever the RTC last knew.
	clock_shutdown();

	// The recovery kernel reads the update off the card: it finds it clean.
	storage_release_for_shutdown();
	sync();
	return FIRMWARE_UPDATE_READY;
#endif
}
