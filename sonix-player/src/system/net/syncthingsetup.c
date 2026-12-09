#define _GNU_SOURCE

#include "syncthingsetup.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/childfds.h"
#include "src/system/core/sha256.h"
#include "src/system/device/system.h"

#define INTERNAL_RESERVE (8 * 1024 * 1024ULL)
#define PACKAGE_LIMIT (64 * 1024 * 1024)
#define CONFIG_LIMIT (32 * 1024)
#define CLI_SLEEP_MS 25
#define CLI_TIMEOUT_MS 20000

static bool private_path(const char *path, mode_t mode, bool directory) {
	struct stat st;
	return lstat(path, &st) == 0 && (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode)) &&
		   st.st_uid == geteuid() && (st.st_mode & 07777) == mode;
}

bool syncthing_package_installed(void) {
	return private_path(SYNCTHING_HOME, 0700, true) && private_path(SYNCTHING_BIN, 0700, false);
}

static int open_card_package(void) {
	if (!storage_sd_ready()) {
		return -1;
	}
	int root = open(storage_sd_root(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (root < 0) {
		return -1;
	}
	int package = openat(root, SYNCTHING_PACKAGE_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	close(root);
	return package;
}

static int open_regular_at(int dir, const char *name, off_t limit) {
	int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
	struct stat st;
	if (fd >= 0 && (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > limit || st.st_size <= 0)) {
		close(fd);
		return -1;
	}
	return fd;
}

static bool write_all(int fd, const void *buf, size_t count) {
	const char *p = buf;
	while (count) {
		ssize_t written = write(fd, p, count);
		if (written < 0 && errno == EINTR) {
			continue;
		}
		if (written <= 0) {
			return false;
		}
		count -= (size_t)written;
		p += written;
	}
	return true;
}

static bool internal_space(int fd) {
	struct statvfs space;
	return fstatvfs(fd, &space) == 0 && (unsigned long long)space.f_bavail * space.f_frsize >= INTERNAL_RESERVE;
}

static bool sync_directory(void) {
	int dir = open(SYNCTHING_HOME, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (dir < 0) {
		return false;
	}
	bool ok = fsync(dir) == 0;
	close(dir);
	return ok;
}

static bool copy_package(int source, int output, const char *checksum, const atomic_bool *cancel) {
	unsigned char buffer[16384];
	sha256_ctx hash;
	sha256_init(&hash);
	size_t total = 0, pending = 0;
	for (;;) {
		if (atomic_load(cancel)) {
			return false;
		}
		ssize_t n = read(source, buffer, sizeof(buffer));
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n < 0 || total + (size_t)n > PACKAGE_LIMIT) {
			return false;
		}
		if (n == 0) {
			break;
		}
		if (!total && (n < EI_NIDENT + 4 || memcmp(buffer, ELFMAG, SELFMAG) ||
					   buffer[EI_CLASS] != ELFCLASS32 || buffer[EI_DATA] != ELFDATA2LSB ||
					   buffer[18] != EM_MIPS || buffer[19] != 0)) {
			return false;
		}
		sha256_update(&hash, buffer, (size_t)n);
		if (!write_all(output, buffer, (size_t)n)) {
			return false;
		}
		total += (size_t)n;
		pending += (size_t)n;
		if (pending >= 2 * 1024 * 1024) {
			if (fdatasync(output) != 0 || !internal_space(output)) {
				return false;
			}
			pending = 0;
		}
	}
	char actual[SHA256_HEX_LEN];
	sha256_final_hex(&hash, actual);
	return total > 0 && !strcmp(checksum, actual) && fchmod(output, 0700) == 0 && fsync(output) == 0 &&
		   internal_space(output) && !atomic_load(cancel);
}

bool syncthing_package_install(const atomic_bool *cancel) {
	if (syncthing_package_installed()) {
		return true;
	}
	if ((mkdir(SYNCTHING_HOME, 0700) != 0 && errno != EEXIST) ||
		!private_path(SYNCTHING_HOME, 0700, true)) {
		return false;
	}
	int package = open_card_package();
	if (package < 0) {
		return false;
	}
	int source = open_regular_at(package, "syncthing", PACKAGE_LIMIT);
	int sums = open_regular_at(package, "syncthing.sha256", SHA256_HEX_LEN);
	close(package);
	char checksum[SHA256_HEX_LEN + 1];
	ssize_t length = sums < 0 ? -1 : read(sums, checksum, sizeof(checksum));
	if (sums >= 0) {
		close(sums);
	}
	bool ok = length == SHA256_HEX_LEN - 1 || (length == SHA256_HEX_LEN && checksum[length - 1] == '\n');
	char temp[] = SYNCTHING_HOME "/.install.XXXXXX";
	int output = source >= 0 && ok ? mkostemp(temp, O_CLOEXEC) : -1;
	if (output >= 0) {
		checksum[SHA256_HEX_LEN - 1] = '\0';
		ok = internal_space(output) && copy_package(source, output, checksum, cancel);
		if (close(output) != 0) {
			ok = false;
		}
		ok = ok && rename(temp, SYNCTHING_BIN) == 0 && sync_directory();
		unlink(temp);
	} else {
		ok = false;
	}
	if (source >= 0) {
		close(source);
	}
	return ok;
}

static bool valid_id(const char *id) {
	if (strlen(id) != SYNCTHING_ID_SIZE - 1) {
		return false;
	}
	for (size_t i = 0; id[i]; i++) {
		if (i % 8 == 7 ? id[i] != '-' : !strchr("ABCDEFGHIJKLMNOPQRSTUVWXYZ234567", id[i])) {
			return false;
		}
	}
	// The four check digits let the player catch touchscreen typos before pairing.
	for (size_t block = 0; block < 4; block++) {
		const char *alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
		unsigned sum = 0;
		for (int i = 0; i < 13; i++) {
			unsigned v = (unsigned)(strchr(alphabet, id[16 * block + i + (i >= 7)]) - alphabet);
			unsigned x = (i % 2 == 0 ? 1 : 2) * v;
			sum += x / 32 + x % 32;
		}
		if (id[16 * block + 14] != alphabet[(32 - sum % 32) % 32]) {
			return false;
		}
	}
	return true;
}

static bool cli(const char *const *args, char *out, size_t size, const atomic_bool *cancel) {
	int channel[2];
	if (pipe2(channel, O_CLOEXEC | O_NONBLOCK) != 0) {
		return false;
	}
	pid_t parent = getpid();
	pid_t child = fork();
	if (child == 0) {
		int null = open("/dev/null", O_RDWR);
		if (null < 0 || prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent ||
			dup2(null, 0) < 0 || dup2(out ? channel[1] : null, 1) < 0 ||
			dup2(null, 2) < 0 || !close_inherited_fds()) {
			_exit(127);
		}
		// Pairing waits for this short foreground command. Under card I/O,
		// the service's background limits can starve it before it exits.
		const char *env[] = {"PATH=/usr/bin:/bin", "HOME=" SYNCTHING_HOME, "STNODEFAULTFOLDER=1",
							 "GOMAXPROCS=1", "GOMEMLIMIT=20MiB", NULL};
		umask(077);
		execve(SYNCTHING_BIN, (char *const *)args, (char *const *)env);
		_exit(127);
	}
	close(channel[1]);
	if (child < 0) {
		close(channel[0]);
		return false;
	}
	int result = 0;
	pid_t ended = 0;
	const struct timespec delay = {.tv_nsec = CLI_SLEEP_MS * 1000000};
	for (int i = 0; i < CLI_TIMEOUT_MS / CLI_SLEEP_MS && !atomic_load(cancel); i++) {
		ended = waitpid(child, &result, WNOHANG);
		if (ended != 0 && (ended > 0 || errno != EINTR)) {
			break;
		}
		nanosleep(&delay, NULL);
	}
	if (ended <= 0) {
		kill(child, SIGKILL);
		while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {
		}
	}
	bool ok = ended == child && WIFEXITED(result) && WEXITSTATUS(result) == 0 && !atomic_load(cancel);
	if (ok && out) {
		ssize_t n = read(channel[0], out, size);
		ok = n > 0 && (size_t)n < size && out[n - 1] == '\n';
		if (ok) {
			out[n - 1] = '\0';
		}
	}
	close(channel[0]);
	return ok;
}

bool syncthing_identity(char id[SYNCTHING_ID_SIZE], const atomic_bool *cancel) {
	if (!syncthing_package_installed()) {
		return false;
	}
	const char *cert = SYNCTHING_HOME "/cert.pem", *key = SYNCTHING_HOME "/key.pem";
	if (!private_path(cert, 0600, false) || !private_path(key, 0600, false)) {
		// Generate only a new identity. A broken or inaccessible existing identity
		// needs attention instead of silently turning into a different device.
		struct stat st;
		if (lstat(cert, &st) == 0 || errno != ENOENT || lstat(key, &st) == 0 || errno != ENOENT) {
			return false;
		}
		const char *args[] = {SYNCTHING_BIN, "generate", "--home=" SYNCTHING_HOME, "--no-port-probing", NULL};
		if (!cli(args, NULL, 0, cancel) || !private_path(cert, 0600, false) || !private_path(key, 0600, false)) {
			unlink(cert);
			unlink(key);
			return false;
		}
	}
	const char *args[] = {SYNCTHING_BIN, "device-id", "--home=" SYNCTHING_HOME, NULL};
	char result[SYNCTHING_ID_SIZE + 1];
	if (!cli(args, result, sizeof(result), cancel) || !valid_id(result)) {
		return false;
	}
	memcpy(id, result, SYNCTHING_ID_SIZE);
	return true;
}

static bool dns_name(const char *host) {
	size_t label = 0;
	char last = '\0';
	for (const char *p = host; ; p++) {
		char c = *p;
		if (c == '.' || c == '\0') {
			if (label == 0 || last == '-') {
				return false;
			}
			if (!c || !p[1]) {
				return true;
			}
			label = 0;
		} else if ((!isalnum((unsigned char)c) && c != '-') || (label == 0 && c == '-') || ++label > 63) {
			return false;
		}
		last = c;
	}
}

bool syncthing_peer_validate(syncthing_peer_t *peer, bool *tailnet) {
	for (char *p = peer->id; *p; p++) {
		*p = (char)toupper((unsigned char)*p);
	}
	if (!valid_id(peer->id) || !peer->folder[0] || strspn(peer->folder,
			"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != strlen(peer->folder)) {
		return false;
	}

	const char *start = peer->address;
	if (!strncmp(start, "tcp://", 6)) {
		start += 6;
	}
	const char *end = strchr(start, '\0'), *port = NULL;
	char host[254];
	bool ipv6 = *start == '[';
	if (ipv6) {
		end = strchr(++start, ']');
		if (!end || (end[1] && end[1] != ':')) {
			return false;
		}
		port = end[1] ? end + 2 : NULL;
	} else {
		const char *colon = strchr(start, ':');
		if (colon) {
			end = colon;
			port = end + 1;
		}
	}
	size_t length = (size_t)(end - start);
	if (!length || length >= sizeof(host) || (port && (!*port || strlen(port) > 5 ||
		strspn(port, "0123456789") != strlen(port)))) {
		return false;
	}
	unsigned long port_value = port ? strtoul(port, NULL, 10) : 22000;
	if (port_value < 1 || port_value > 65535) {
		return false;
	}
	memcpy(host, start, length);
	host[length] = '\0';
	struct in_addr ip4;
	struct in6_addr ip6;
	if (ipv6) {
		if (inet_pton(AF_INET6, host, &ip6) != 1) {
			return false;
		}
		const unsigned char tailnet_prefix[] = {0xfd, 0x7a, 0x11, 0x5c, 0xa1, 0xe0};
		*tailnet = memcmp(ip6.s6_addr, tailnet_prefix, sizeof(tailnet_prefix)) == 0;
	} else if (inet_pton(AF_INET, host, &ip4) == 1) {
		*tailnet = (ntohl(ip4.s_addr) & 0xffc00000) == 0x64400000;
	} else {
		if (!dns_name(host)) {
			return false;
		}
		if (host[length - 1] == '.') {
			host[--length] = '\0';
		}
		*tailnet = length > 7 && strcasecmp(host + length - 7, ".ts.net") == 0;
	}
	snprintf(peer->address, sizeof(peer->address), ipv6 ? "tcp://[%s]:%lu" : "tcp://%s:%lu", host, port_value);
	return true;
}

static bool span_copy(char *out, size_t size, const char *start, const char *end) {
	if (!start || !end || end <= start || (size_t)(end - start) >= size) {
		return false;
	}
	memcpy(out, start, (size_t)(end - start));
	out[end - start] = '\0';
	return true;
}

// The one-peer receiver config (including the older offline installer and
// Syncthing's canonical rewrite) has exactly one explicit TCP peer address.
// A fresh generated config has none and must never be used to start a daemon.
static char *read_config(void) {
	if (!syncthing_package_installed() || !private_path(SYNCTHING_XML, 0600, false)) {
		return NULL;
	}
	int fd = open_regular_at(AT_FDCWD, SYNCTHING_XML, CONFIG_LIMIT);
	if (fd < 0) {
		return NULL;
	}
	FILE *file = fdopen(fd, "r");
	if (!file) {
		close(fd);
		return NULL;
	}
	char *xml = malloc(CONFIG_LIMIT + 1);
	size_t n = xml ? fread(xml, 1, CONFIG_LIMIT, file) : 0;
	bool ok = n && !ferror(file);
	fclose(file);
	if (!ok) {
		free(xml);
		return NULL;
	}
	xml[n] = '\0';
	return xml;
}

bool syncthing_api_key(char key[49]) {
	char *xml = read_config();
	const char *tag = xml ? strstr(xml, "<apikey>") : NULL;
	bool ok = tag && span_copy(key, 49, tag + 8, strstr(tag + 8, "</apikey>")) &&
			  strlen(key) == 48 && strspn(key, "0123456789abcdefABCDEF") == 48;
	free(xml);
	return ok;
}

bool syncthing_peer_read(syncthing_peer_t *peer) {
	char *xml = read_config();
	bool ok = xml != NULL;
	if (ok) {
		char *address = strstr(xml, "<address>tcp://");
		char *folder = strstr(xml, "<folder id=\"");
		char *device = NULL;
		for (char *p = strstr(xml, "<device id=\""); p && address && p < address;
			 p = strstr(p + 1, "<device id=\"")) {
			device = p;
		}
		ok = device && folder && !strstr(address + 1, "<address>tcp://") &&
			span_copy(peer->id, sizeof(peer->id), device + 12, strchr(device + 12, '"')) &&
			span_copy(peer->folder, sizeof(peer->folder), folder + 12, strchr(folder + 12, '"')) &&
			span_copy(peer->address, sizeof(peer->address), address + 9, strstr(address, "</address>"));
	}
	free(xml);
	bool tailnet;
	return ok && syncthing_peer_validate(peer, &tailnet);
}

bool syncthing_peer_import(syncthing_peer_t *peer) {
	int package = open_card_package();
	if (package < 0) {
		return false;
	}
	int fd = open_regular_at(package, "pairing.txt", 512);
	close(package);
	if (fd < 0) {
		return false;
	}
	char file[513];
	ssize_t len = read(fd, file, sizeof(file) - 1);
	close(fd);
	if (len < 1 || memchr(file, '\0', (size_t)len)) {
		return false;
	}
	file[len] = '\0';
	char *line = file;
	char *const fields[] = {peer->id, peer->address, peer->folder};
	const size_t sizes[] = {sizeof(peer->id), sizeof(peer->address), sizeof(peer->folder)};
	for (size_t i = 0; i < 3; i++) {
		char *end = strchr(line, '\n'), *next = end ? end + 1 : NULL;
		if (!end) {
			end = line + strlen(line);
		}
		if (end > line && end[-1] == '\r') {
			end--;
		}
		if (!span_copy(fields[i], sizes[i], line, end) || (i < 2 && !next) || (i == 2 && next && *next)) {
			return false;
		}
		line = next;
	}
	bool tailnet;
	return syncthing_peer_validate(peer, &tailnet);
}

static bool make_api_key(char key[49]) {
	unsigned char random[24];
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	ssize_t n = read(fd, random, sizeof(random));
	close(fd);
	if (n != (ssize_t)sizeof(random)) {
		return false;
	}
	for (size_t i = 0; i < sizeof(random); i++) {
		snprintf(key + 2 * i, 3, "%02x", random[i]);
	}
	return true;
}

static unsigned config_version(void) {
	if (!private_path(SYNCTHING_XML, 0600, false)) {
		return 0;
	}
	int fd = open_regular_at(AT_FDCWD, SYNCTHING_XML, CONFIG_LIMIT);
	if (fd < 0) {
		return 0;
	}
	char header[256];
	ssize_t n = read(fd, header, sizeof(header) - 1);
	close(fd);
	if (n < 1) {
		return 0;
	}
	header[n] = '\0';
	unsigned version = 0;
	char *tag = strstr(header, "<configuration version=\"");
	if (tag) {
		sscanf(tag, "<configuration version=\"%u\"", &version);
	}
	return version;
}

bool syncthing_peer_write(const syncthing_peer_t *peer) {
	char key[49];
	unsigned version = config_version();
	if (!version || !make_api_key(key)) {
		return false;
	}
	const char *root = storage_sd_root();
	// The path is provided by Sonix's storage subsystem. The profile strings
	// can only contain characters that are literal in XML.
	if (!root || root[0] != '/' || strpbrk(root, "&<>\"'")) {
		return false;
	}
	char temp[] = SYNCTHING_HOME "/.config.XXXXXX";
	int fd = mkostemp(temp, O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	bool ok = dprintf(fd,
		"<configuration version=\"%u\">\n"
		"<folder id=\"%s\" label=\"Music\" path=\"%s/" SYNCTHING_MUSIC_DIR "\" type=\"receiveonly\" "
		"ignorePerms=\"true\" fsWatcherEnabled=\"false\" rescanIntervalS=\"3600\">"
		"<device id=\"%s\"/><copiers>1</copiers><hashers>1</hashers><pullerMaxPendingKiB>2048</pullerMaxPendingKiB>"
		"</folder>\n<device id=\"%s\" name=\"Sync source\"><address>%s</address></device>\n"
		"<gui enabled=\"true\" tls=\"false\"><address>127.0.0.1:8384</address><apikey>%s</apikey></gui>\n"
		"<options><listenAddress>tcp://127.0.0.1:0</listenAddress>"
		"<globalAnnounceEnabled>false</globalAnnounceEnabled><localAnnounceEnabled>false</localAnnounceEnabled>"
		"<relaysEnabled>false</relaysEnabled><natEnabled>false</natEnabled>"
		"<crashReportingEnabled>false</crashReportingEnabled><urAccepted>-1</urAccepted>"
		"<startBrowser>false</startBrowser><autoUpgradeIntervalH>0</autoUpgradeIntervalH>"
		"<maxFolderConcurrency>1</maxFolderConcurrency>"
		"<maxConcurrentIncomingRequestKiB>1024</maxConcurrentIncomingRequestKiB>"
		"<connectionLimitMax>1</connectionLimitMax></options>\n</configuration>\n",
		version, peer->folder, root, peer->id, peer->id, peer->address, key) > 0 && fsync(fd) == 0;
	if (close(fd) != 0) {
		ok = false;
	}
	ok = ok && rename(temp, SYNCTHING_XML) == 0 && sync_directory();
	unlink(temp);
	return ok;
}
