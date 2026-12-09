#define _GNU_SOURCE
#include "cardaddon.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include "src/system/core/childfds.h"
#include "src/system/core/sha256.h"
#include "system.h"

#ifndef CARDADDON_STATE
#define CARDADDON_STATE "/usr/data/sonix-addons"
#endif
#ifndef CARDADDON_KEY
#define CARDADDON_KEY "/usr/share/sonix/r1-release.pem"
#endif
#ifndef SYNCTHING_HOME
#define SYNCTHING_HOME "/usr/data/sonix-syncthing"
#endif

#define RUN_DIR "/run/sonix-addons"
#define MAX_PACKAGE (40 * 1024 * 1024)
#define USERDATA_RESERVE (4 * 1024 * 1024ULL)

static const struct addon {
	const char *kind, *folder, *filename, *image, *mountpoint, *executable;
} addons[] = {
	[CARDADDON_TAILSCALE] = {"tailscale-r1-v1", "Tailscale Setup", "tailscale.squashfs",
		CARDADDON_STATE "/tailscale.squashfs", RUN_DIR "/tailscale", RUN_DIR "/tailscale/tailscaled"},
	[CARDADDON_SYNCTHING] = {"syncthing-r1-v1", "Syncthing Setup", "syncthing.squashfs",
		CARDADDON_STATE "/syncthing.squashfs", RUN_DIR "/syncthing", RUN_DIR "/syncthing/syncthing"},
};

static bool private_directory(const char *path) {
	struct stat st;
	return (mkdir(path, 0700) == 0 || errno == EEXIST) && lstat(path, &st) == 0 &&
		   S_ISDIR(st.st_mode) && st.st_uid == geteuid() && (st.st_mode & 0777) == 0700;
}

bool cardaddon_supported(void) {
	return access(CARDADDON_KEY, R_OK) == 0;
}

static int open_package(const struct addon *addon) {
	if (!storage_sd_ready() || !cardaddon_supported()) {
		return -1;
	}
	int root = open(storage_sd_root(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (root < 0) {
		return -1;
	}
	int dir = openat(root, addon->folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	close(root);
	return dir;
}

static int open_regular(int dir, const char *path, off_t limit) {
	int fd = openat(dir, path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > limit) {
			close(fd);
			return -1;
		}
	}
	return fd;
}

bool cardaddon_available(cardaddon_t id) {
	const struct addon *addon = &addons[id];
	int dir = open_package(addon);
	if (dir < 0) {
		return false;
	}
	int source = open_regular(dir, addon->filename, MAX_PACKAGE);
	close(dir);
	if (source < 0) {
		return false;
	}
	close(source);
	return true;
}

bool cardaddon_installed(cardaddon_t id) {
	struct stat st;
	return lstat(addons[id].image, &st) == 0 && S_ISREG(st.st_mode) &&
		   st.st_uid == geteuid() && (st.st_mode & 0777) == 0600;
}

// OpenSSL 1.1.1 on the R1 and OpenSSL 3 on Linux expose the same Ed25519
// verification ABI. The public key comes from the read-only firmware.
static bool signed_manifest(const char *data, size_t size, const unsigned char signature[64]) {
	void *lib = dlopen("libcrypto.so.1.1", RTLD_LOCAL | RTLD_NOW);
	if (!lib) {
		lib = dlopen("libcrypto.so.3", RTLD_LOCAL | RTLD_NOW);
	}
	if (!lib) {
		return false;
	}
	typedef struct evp_md_ctx_st digest_t;
	typedef struct evp_pkey_st public_key_t;
	typedef int password_callback(char *, int, int, void *);
	public_key_t *(*load_key)(FILE *, public_key_t **, password_callback *, void *) = dlsym(lib, "PEM_read_PUBKEY");
	void (*free_key)(public_key_t *) = dlsym(lib, "EVP_PKEY_free");
	digest_t *(*new_digest)(void) = dlsym(lib, "EVP_MD_CTX_new");
	void (*free_digest)(digest_t *) = dlsym(lib, "EVP_MD_CTX_free");
	int (*initialize)(digest_t *, void *, const void *, void *, public_key_t *) = dlsym(lib, "EVP_DigestVerifyInit");
	int (*verify)(digest_t *, const unsigned char *, size_t, const unsigned char *, size_t) =
		dlsym(lib, "EVP_DigestVerify");
	FILE *file = fopen(CARDADDON_KEY, "r");
	bool ok = false;
	if (file && load_key && free_key && new_digest && free_digest && initialize && verify) {
		public_key_t *key = load_key(file, NULL, NULL, NULL);
		digest_t *ctx = new_digest();
		ok = key && ctx && initialize(ctx, NULL, NULL, NULL, key) == 1 &&
			 verify(ctx, signature, 64, (const unsigned char *)data, size) == 1;
		free_digest(ctx);
		free_key(key);
	}
	if (file) {
		fclose(file);
	}
	dlclose(lib);
	return ok;
}

static ssize_t read_metadata(int dir, const char *name, const char *suffix, void *out, size_t capacity) {
	char filename[64];
	snprintf(filename, sizeof(filename), "%s%s", name, suffix);
	int fd = open_regular(dir, filename, (off_t)capacity);
	if (fd < 0) {
		return -1;
	}
	ssize_t count = read(fd, out, capacity);
	close(fd);
	return count;
}

static bool load_checksum(int dir, const struct addon *addon, char checksum[SHA256_HEX_LEN]) {
	char data[96];
	unsigned char signature[64];
	size_t prefix = strlen(addon->kind);
	ssize_t count = read_metadata(dir, addon->filename, ".sha256", data, sizeof(data));
	if (count != (ssize_t)(prefix + 65 + 1) || memcmp(data, addon->kind, prefix) ||
		data[prefix] != ' ' || data[count - 1] != '\n' ||
		read_metadata(dir, addon->filename, ".sig", signature, sizeof(signature)) != sizeof(signature) ||
		!signed_manifest(data, (size_t)count, signature)) {
		return false;
	}
	memcpy(checksum, data + prefix + 1, 64);
	checksum[64] = '\0';
	return strspn(checksum, "0123456789abcdef") == 64;
}

static bool write_all(int fd, const unsigned char *data, size_t remaining) {
	while (remaining) {
		ssize_t count = write(fd, data, remaining);
		if (count < 0 && errno == EINTR) {
			continue;
		}
		if (count <= 0) {
			return false;
		}
		data += count;
		remaining -= (size_t)count;
	}
	return true;
}

static bool transfer(int source, int dest, const char *checksum, const atomic_bool *cancel) {
	unsigned char buffer[32768];
	sha256_ctx hash;
	sha256_init(&hash);
	size_t total = 0;
	for (;;) {
		if (cancel && atomic_load(cancel)) {
			return false;
		}
		ssize_t count = read(source, buffer, sizeof(buffer));
		if (count < 0 && errno == EINTR) {
			continue;
		}
		if (count < 0 || total + (size_t)count > MAX_PACKAGE) {
			return false;
		}
		if (count == 0) {
			break;
		}
		if ((!total && (count < 4 || memcmp(buffer, "hsqs", 4))) ||
			(dest >= 0 && !write_all(dest, buffer, (size_t)count))) {
			return false;
		}
		sha256_update(&hash, buffer, (size_t)count);
		total += (size_t)count;
	}
	char actual[SHA256_HEX_LEN];
	sha256_final_hex(&hash, actual);
	return total > 0 && !strcmp(checksum, actual);
}

static bool room_for(int dir, off_t bytes) {
	struct statvfs space;
	return fstatvfs(dir, &space) == 0 &&
		   (unsigned long long)space.f_bavail * space.f_frsize >= USERDATA_RESERVE + (unsigned long long)bytes;
}

static cardaddon_result_t install_verified(cardaddon_t id, int source, const char *checksum,
											 const atomic_bool *cancel, cardaddon_prepare_fn prepare, void *context) {
	const struct addon *addon = &addons[id];
	int dir = open(CARDADDON_STATE, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (dir < 0) {
		return CARDADDON_ERROR;
	}
	cardaddon_result_t result = CARDADDON_ERROR;
	struct stat st;
	char temp[64];
	snprintf(temp, sizeof(temp), ".%s.new", addon->filename);
	if ((unlinkat(dir, temp, 0) != 0 && errno != ENOENT) || fstat(source, &st) != 0 ||
		(cancel && atomic_load(cancel))) {
		goto done;
	}

	// UBIFS reports logical file blocks even for compressed files. Counting
	// the old executable as free could therefore overstate available space.
	if (!room_for(dir, st.st_size)) {
		result = CARDADDON_NO_SPACE;
		goto done;
	}

	int output = openat(dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (output < 0) {
		result = errno == ENOSPC ? CARDADDON_NO_SPACE : CARDADDON_ERROR;
		goto done;
	}
	errno = 0;
	bool copied = transfer(source, output, checksum, cancel) && fsync(output) == 0;
	int copy_error = copied ? 0 : errno;
	if (close(output) != 0 && copied) {
		copied = false;
		copy_error = errno;
	}
	if (!copied) {
		result = copy_error == ENOSPC ? CARDADDON_NO_SPACE : CARDADDON_ERROR;
		goto remove_temp;
	}
	if (!room_for(dir, 0)) {
		result = CARDADDON_NO_SPACE;
		goto remove_temp;
	}
	if ((cancel && atomic_load(cancel)) || (prepare && !prepare(context))) {
		goto remove_temp;
	}

	bool unmounted = (lstat(addon->mountpoint, &st) < 0 && errno == ENOENT) ||
					 umount2(addon->mountpoint, 0) == 0 || errno == EINVAL;
	if (!unmounted || renameat(dir, temp, AT_FDCWD, addon->image) != 0 || fsync(dir) != 0) {
		goto remove_temp;
	}
	if (id == CARDADDON_SYNCTHING && unlink(SYNCTHING_HOME "/syncthing") != 0 && errno != ENOENT) {
		fprintf(stderr, "syncthing: could not reclaim the superseded executable\n");
	}
	result = CARDADDON_OK;

remove_temp:
	unlinkat(dir, temp, 0);
done:
	close(dir);
	return result;
}

cardaddon_result_t cardaddon_install(cardaddon_t id, const atomic_bool *cancel,
									 cardaddon_prepare_fn prepare, void *context) {
	const struct addon *addon = &addons[id];
	int package = open_package(addon);
	if (package < 0) {
		return CARDADDON_ERROR;
	}
	char checksum[SHA256_HEX_LEN];
	int source = load_checksum(package, addon, checksum) ? open_regular(package, addon->filename, MAX_PACKAGE) : -1;
	close(package);
	if (source < 0) {
		return CARDADDON_ERROR;
	}
	cardaddon_result_t result = CARDADDON_ERROR;
	if (private_directory(CARDADDON_STATE)) {
		// Copy and verify the signed digest in one pass into a private
		// temporary file. Only a verified, synced file can replace the binary.
		result = install_verified(id, source, checksum, cancel, prepare, context);
	}
	close(source);
	return result;
}

const char *cardaddon_executable(cardaddon_t id) {
	const struct addon *addon = &addons[id];
	if (!cardaddon_installed(id)) {
		return NULL;
	}
	if (access(addon->executable, X_OK) == 0) {
		return addon->executable;
	}
	if (!private_directory(RUN_DIR) || !private_directory(addon->mountpoint)) {
		return NULL;
	}
	pid_t child = fork();
	if (child == 0) {
		if (close_inherited_fds()) {
			execl("/bin/mount", "mount", "-t", "squashfs", "-o", "loop,ro,nosuid,nodev",
				  addon->image, addon->mountpoint, (char *)NULL);
		}
		_exit(127);
	}
	if (child < 0) {
		return NULL;
	}
	int status;
	pid_t waited;
	do {
		waited = waitpid(child, &status, 0);
	} while (waited < 0 && errno == EINTR);
	return waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0 && access(addon->executable, X_OK) == 0
		? addon->executable : NULL;
}
