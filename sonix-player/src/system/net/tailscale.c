#include "tailscale.h"

#include <dirent.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/core/childfds.h"
#include "src/system/core/json.h"
#include "src/system/device/cardaddon.h"
#include "src/system/net/wifi.h"

#ifndef TAILSCALE_RUN_DIR
#define TAILSCALE_RUN_DIR "/run/sonix-tailscale"
#endif
#ifndef TAILSCALE_STATE_DIR
#define TAILSCALE_STATE_DIR "/usr/data/sonix-tailscale"
#endif
#ifndef TAILSCALE_DAEMON
#define TAILSCALE_DAEMON "/usr/bin/tailscaled"
#endif
#ifndef TAILSCALE_SOCKET
#define TAILSCALE_SOCKET TAILSCALE_RUN_DIR "/control.sock"
#endif
#define STATE_NAME "tailscaled.state"
#define FORGET_NAME "forget-pending"
#define STATE_FILE TAILSCALE_STATE_DIR "/" STATE_NAME
#define FORGET_FILE TAILSCALE_STATE_DIR "/" FORGET_NAME

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t init_cond = PTHREAD_ONCE_INIT;
static pthread_cond_t changed;
static bool condition_ready, enabled, login, forget_pending, forget_requested, stop_requested;
static bool shutting_down, worker_started;
static bool install_requested, installing, migrate_on_start;
static cardaddon_result_t install_result = CARDADDON_OK;
static atomic_bool install_cancel;
static unsigned revision;
static unsigned wake_serial;
static bool watching_status;
static bool has_identity;
static bool endpoint_refresh_pending;
static int64_t reconnect_until;
static bool (*prepare_display_wake)(void);
static int64_t display_prepare_until;
static bool transfer_wanted;
// Protected by transfer_rpc_lock. Set before sending an enable that could
// succeed even if its response is lost.
static bool transfer_may_be_live;
static pthread_mutex_t transfer_rpc_lock = PTHREAD_MUTEX_INITIALIZER;
static char transfer_url[320];

// A connected daemon handles its own traffic. Poll more frequently during
// enrollment or while the Settings page is open.
#define TAILSCALE_IDLE_POLL_SECS 10
#define TAILSCALE_RECONNECT_MS 60000
#define TAILSCALE_RECONNECT_POLL_MS 200
#define TAILSCALE_ENDPOINT_REFRESH_WAIT_MS 2500
#define TAILSCALE_DISPLAY_PREPARE_MS 10000
#define TAILSCALE_STARTUP_GRACE_MS 60000
#define TAILSCALE_MISSING_SOCKET_GRACE_MS 8000
static tailscale_status_t status;

static void init_condition(void) {
	pthread_condattr_t attr;
	if (pthread_condattr_init(&attr) == 0) {
		condition_ready = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 && pthread_cond_init(&changed, &attr) == 0;
		pthread_condattr_destroy(&attr);
	}
}

static bool is_dial_upgrade(const char *headers) {
	static const char upgrade[] = "\r\nUpgrade: ts-dial\r\n";
	for (const char *line = strstr(headers, "\r\n"); line; line = strstr(line + 2, "\r\n")) {
		if (strncasecmp(line, upgrade, sizeof(upgrade) - 1) == 0) {
			return true;
		}
	}
	return false;
}

static int64_t monotonic_ms(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// LocalAPI traffic is small. A daemon that is stuck mid-reply must not
// indefinitely delay Wi-Fi changes, identity removal, or power-off.
static ssize_t local_read(int fd, void *buffer, size_t size, int64_t deadline) {
	for (;;) {
		int64_t remaining = deadline - monotonic_ms();
		if (remaining <= 0) {
			return -1;
		}
		struct pollfd socket = {.fd = fd, .events = POLLIN};
		int ready = poll(&socket, 1, (int)remaining);
		if (ready < 0 && errno == EINTR) {
			continue;
		}
		if (ready <= 0) {
			return -1;
		}
		ssize_t n = recv(fd, buffer, size, MSG_DONTWAIT);
		if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
			continue;
		}
		return n;
	}
}

static int local_request(const char *request, int timeout, int64_t deadline, int *code,
						 bool (*watch)(int, void *), void *context) {
	*code = 0;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		return -1;
	}
	const struct timeval tv = {.tv_sec = timeout};
	struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = TAILSCALE_SOCKET};
	// Connect to the local listener without waiting on a full Unix backlog.
	// Restore blocking I/O later for TLS on a successful upgrade.
	if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
		connect(fd, (struct sockaddr *)&address, sizeof(address)) ||
		fcntl(fd, F_SETFL, 0) < 0 ||
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) ||
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv))) {
		close(fd);
		return -1;
	}
	if (watch && !watch(fd, context)) {
		close(fd);
		return -1;
	}

	size_t left = strlen(request);
	while (left) {
		ssize_t n = send(fd, request, left, MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			goto failed;
		}
		request += n;
		left -= (size_t)n;
	}
	// Leave all bytes following the upgrade in the socket for OpenSSL.
	char headers[2048];
	size_t count = 0;
	while (count < sizeof(headers) - 1) {
		ssize_t n = local_read(fd, headers + count, 1, deadline);
		if (n != 1 || !headers[count]) {
			break;
		}
		count++;
		if (count >= 4 && !memcmp(headers + count - 4, "\r\n\r\n", 4)) {
			headers[count] = 0;
			const char *digits = headers + 9;
			if ((strncmp(headers, "HTTP/1.0 ", 9) == 0 || strncmp(headers, "HTTP/1.1 ", 9) == 0) &&
				strspn(digits, "0123456789") == 3 && (digits[3] == ' ' || digits[3] == '\r')) {
				int status_code = (digits[0] - '0') * 100 + (digits[1] - '0') * 10 + digits[2] - '0';
				if (status_code != 101 || is_dial_upgrade(headers)) {
					*code = status_code;
					return fd;
				}
			}
			break;
		}
	}
failed:
	if (watch) {
		watch(-1, context);
	}
	close(fd);
	return -1;
}

static bool tailnet_hostname(const char *host) {
	size_t length = strlen(host);
	return length > 7 && strcasecmp(host + length - 7, ".ts.net") == 0 &&
		   strspn(host, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-") == length;
}

bool tailscale_routes_host(const char *host) { return tailnet_hostname(host) && tailscale_enabled(); }

static bool wait_for_retry(int64_t remaining, bool (*watch)(int, void *), void *context) {
	// Publish a temporary socket so existing request cancellation can wake a
	// wait before the real tunnel exists.
	int sockets[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) {
		return false;
	}
	bool retry = false;
	if (!watch || watch(sockets[0], context)) {
		struct pollfd pending = {.fd = sockets[0], .events = POLLIN};
		int delay = remaining < TAILSCALE_RECONNECT_POLL_MS ? (int)remaining : TAILSCALE_RECONNECT_POLL_MS;
		retry = poll(&pending, 1, delay) == 0;
		if (watch) {
			watch(-1, context);
		}
	}
	close(sockets[0]);
	close(sockets[1]);
	return retry;
}

int64_t tailscale_reconnect_deadline(void) {
	pthread_mutex_lock(&lock);
	int64_t deadline = enabled && has_identity && !stop_requested && !forget_pending && !shutting_down ?
		reconnect_until : 0;
	pthread_mutex_unlock(&lock);
	return deadline;
}

bool tailscale_wait_reconnect(int64_t limit, bool (*watch)(int, void *), void *context) {
	int64_t deadline = tailscale_reconnect_deadline();
	if (deadline > limit) {
		deadline = limit;
	}
	int64_t remaining = deadline - monotonic_ms();
	return remaining > 0 && wait_for_retry(remaining, watch, context);
}

static bool wait_for_endpoint_refresh(int64_t reconnect_deadline, bool (*watch)(int, void *), void *context) {
	int64_t limit = monotonic_ms() + TAILSCALE_ENDPOINT_REFRESH_WAIT_MS;
	if (reconnect_deadline < limit) {
		limit = reconnect_deadline;
	}
	for (;;) {
		pthread_mutex_lock(&lock);
		bool pending = endpoint_refresh_pending;
		pthread_mutex_unlock(&lock);
		int64_t remaining = limit - monotonic_ms();
		if (!pending || remaining <= 0) {
			return true;
		}
		if (!wait_for_retry(remaining, watch, context)) {
			return false;
		}
	}
}

static int dial(const char *host, int port, int timeout, const char **error, bool (*watch)(int, void *), void *context,
				bool recover) {
	if (!tailnet_hostname(host)) {
		*error = "tailscale_hostname";
		return -1;
	}
	pthread_mutex_lock(&lock);
	bool allowed = enabled && !forget_pending && !stop_requested && !shutting_down;
	unsigned started_at = revision;
	int64_t now = monotonic_ms();
	int64_t retry_deadline = recover && has_identity && reconnect_until > now ? reconnect_until : 0;
	pthread_mutex_unlock(&lock);
	int64_t retry_limit = now + TAILSCALE_RECONNECT_MS;
	if (!allowed) {
		*error = "tailscale_unavailable";
		return -1;
	}

	char request[512];
	int n = snprintf(request, sizeof(request),
					 "POST /localapi/v0/sonix-dial HTTP/1.1\r\nHost: local-tailscaled.sock\r\n"
					 "Connection: upgrade\r\nUpgrade: ts-dial\r\nContent-Length: 0\r\n"
					 "Dial-Host: %s\r\nDial-Port: %d\r\n\r\n",
					 host, port);
	if (n < 0 || (size_t)n >= sizeof(request)) {
		*error = "tailscale_hostname";
		return -1;
	}
	int code = 0;
	// Cold radio wake precedes IP acquisition. Send the first LocalAPI
	// request as soon as the kernel has an address instead of spending a
	// tunnel timeout on an interface that is still coming up.
	while (retry_deadline && !wifi_interface_address(NULL, 0)) {
		if (!tailscale_wait_reconnect(retry_limit, watch, context)) {
			*error = "tailscale_unavailable";
			return -1;
		}
	}
	// A retained daemon refreshes its endpoints after DHCP restores routing.
	// Give that operation a head start so it cannot interrupt the first dial.
	// Bound the wait for networks that reach the tailnet without a default route.
	if (retry_deadline && !wait_for_endpoint_refresh(retry_deadline, watch, context)) {
		*error = "tailscale_unavailable";
		return -1;
	}
	for (;;) {
		int64_t deadline = monotonic_ms() + (int64_t)timeout * 1000;
		if (retry_deadline && retry_deadline < deadline) {
			deadline = retry_deadline;
		}
		int64_t attempt_at = monotonic_ms();
		int fd = local_request(request, timeout, deadline, &code, watch, context);
		if (retry_deadline > attempt_at) {
			fprintf(stderr, "tailscale: recovery tunnel result %d in %lld ms\n",
					code, (long long)(monotonic_ms() - attempt_at));
		}
		pthread_mutex_lock(&lock);
		bool unchanged = revision == started_at && !stop_requested && !shutting_down;
		// Address acquisition can follow radio wake by several seconds.
		// Give the daemon a chance to reconnect after that notification too.
		retry_deadline = recover && has_identity ? reconnect_until : 0;
		if (retry_deadline > retry_limit) {
			retry_deadline = retry_limit;
		}
		pthread_mutex_unlock(&lock);
		if (fd >= 0 && code == 101 && unchanged) {
			return fd;
		}
		if (fd >= 0) {
			if (watch) {
				watch(-1, context);
			}
			close(fd);
		}
		if (!unchanged) {
			code = 0;
			break;
		}
		int64_t remaining = retry_deadline - monotonic_ms();
		// Only the LocalAPI request is retried. No origin TLS connection or
		// authenticated request has been sent yet.
		if ((code && code != 502 && code != 503) || remaining <= 0 ||
			!wait_for_retry(remaining, watch, context)) {
			break;
		}
	}
	*error = code ? "tailscale_service_unreachable" : "tailscale_unavailable";
	return -1;
}

int tailscale_dial(const char *host, int port, int timeout, const char **error, bool (*watch)(int, void *), void *context) {
	return dial(host, port, timeout, error, watch, context, true);
}

int tailscale_try_dial(const char *host, int port, int timeout, const char **error, bool (*watch)(int, void *),
					  void *context) {
	return dial(host, port, timeout, error, watch, context, false);
}

bool tailscale_available(void) {
#ifdef HOST_BUILD
	return false;
#else
	return cardaddon_installed(CARDADDON_TAILSCALE) || access(TAILSCALE_DAEMON, X_OK) == 0;
#endif
}

static bool private_directory(const char *path) {
	if (mkdir(path, 0700) && errno != EEXIST) {
		return false;
	}
	struct stat st;
	return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && (st.st_mode & 0777) == 0700;
}

static bool saved_identity(void) {
	int fd = open(STATE_FILE, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
		(st.st_mode & 077) || st.st_size <= 0 || st.st_size > 64 * 1024) {
		close(fd);
		return false;
	}
	FILE *file = fdopen(fd, "r");
	if (!file) {
		close(fd);
		return false;
	}
	size_t size = (size_t)st.st_size;
	char *data = malloc(size + 1);
	bool found = false;
	if (data && fread(data, 1, size, file) == size && fgetc(file) == EOF && !ferror(file)) {
		data[size] = '\0';
		json_doc_t doc;
		if (!memchr(data, 0, size) && json_parse(data, &doc)) {
			int i = json_get_unique(&doc, json_root(&doc), "_profiles");
			// Tailscale's file store encodes KnownProfilesStateKey as base64.
			// A saved profile is a nonempty JSON object, beyond the four
			// characters for the encoded empty map. An unregistered node
			// may already have a machine key and a state file.
			if (i >= 0 && doc.toks[i].type == JSON_STRING) {
				const json_tok_t *value = &doc.toks[i];
				found = value->end - value->start > 4 && data[value->start] == 'e';
			}
			json_free(&doc);
		}
	}
	fclose(file);
	if (data) {
		volatile char *secret = data;
		for (size_t i = 0; i < size; i++) {
			secret[i] = 0;
		}
		free(data);
	}
	return found;
}

static pid_t start_daemon(void) {
	const char *binary = cardaddon_installed(CARDADDON_TAILSCALE) ? cardaddon_executable(CARDADDON_TAILSCALE) : TAILSCALE_DAEMON;
	if (!binary) {
		return -1;
	}
	if (!private_directory(TAILSCALE_STATE_DIR) || !private_directory(TAILSCALE_RUN_DIR)) {
		return -1;
	}
	struct stat st;
	if (lstat(STATE_FILE, &st) == 0) {
		if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) != 0) {
			return -1;
		}
	} else if (errno != ENOENT) {
		return -1;
	}
	const char *args[] = {binary, "--tun=userspace-networking", "--statedir=" TAILSCALE_STATE_DIR,
						  "--state=" STATE_FILE, "--socket=" TAILSCALE_SOCKET, "--no-logs-no-support",
						  "--socks5-server=" TAILSCALE_LOOPBACK_SOCKS, NULL};
	// On the R1, a 12 MiB soft limit can leave Go reclaiming memory while
	// the retained daemon is bringing Wi-Fi endpoints back. Leave room for
	// that work without increasing CPU concurrency on the single core.
	const char *env[] = {"PATH=/usr/bin:/bin", "GOMAXPROCS=1", "GOMEMLIMIT=20MiB", "SSL_CERT_FILE=/etc/ssl/cert.pem", NULL};
	pid_t parent = getpid();
	pid_t pid = fork();
	if (pid == 0) {
		if (prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() != parent) {
			_exit(127);
		}
		int null = open("/dev/null", O_RDWR);
		if (null < 0) {
			_exit(127);
		}
		for (int i = 0; i <= STDERR_FILENO; i++) {
			if (dup2(null, i) < 0) {
				_exit(127);
			}
		}
		if (null > STDERR_FILENO) {
			close(null);
		}
		if (!close_inherited_fds()) {
			_exit(127);
		}
		umask(077);
		execve(binary, (char *const *)args, (char *const *)env);
		_exit(127);
	}
	return pid;
}

static bool post(const char *path, const char *body) {
	char request[384];
	snprintf(request, sizeof(request),
			 "POST /localapi/v0/%s HTTP/1.0\r\nHost: local-tailscaled.sock\r\n"
			 "Content-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s",
			 path, strlen(body), body);
	int code;
	int fd = local_request(request, 2, monotonic_ms() + 2000, &code, NULL, NULL);
	if (fd >= 0) {
		close(fd);
	}
	return code == 204;
}

typedef enum { TRANSFER_APPLIED, TRANSFER_REFUSED, TRANSFER_UNKNOWN } transfer_reply_t;

// Called with transfer_rpc_lock held. A rejected request is distinguishable
// from an operation whose result was lost after the daemon acted on it.
static transfer_reply_t post_transfer(bool on, char *url, size_t size) {
	const char *body = on ? "{\"On\":true}" : "{\"On\":false}";
	char request[256];
	snprintf(request, sizeof(request),
			 "POST /localapi/v0/sonix-transfer HTTP/1.0\r\nHost: local-tailscaled.sock\r\n"
			 "Content-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s", strlen(body), body);
	int code;
	int64_t deadline = monotonic_ms() + 2000;
	int fd = local_request(request, 2, deadline, &code, NULL, NULL);
	if (fd < 0) {
		return TRANSFER_UNKNOWN;
	}
	if (code >= 400) {
		close(fd);
		return TRANSFER_REFUSED;
	}
	char response[512];
	size_t used = 0;
	ssize_t n = -1;
	while (code == 200 && used < sizeof(response) - 1) {
		n = local_read(fd, response + used, sizeof(response) - 1 - used, deadline);
		if (n <= 0) {
			break;
		}
		used += (size_t)n;
	}
	close(fd);
	response[used] = '\0';
	json_doc_t doc;
	if (n != 0 || !json_parse(response, &doc)) {
		return TRANSFER_UNKNOWN;
	}
	bool ok = json_str_exact(&doc, json_get(&doc, json_root(&doc), "URL"), url, size);
	json_free(&doc);
	if (!ok || (!on && url[0] != '\0')) {
		return TRANSFER_UNKNOWN;
	}
	static const char https[] = "https://";
	return !on || (!strncmp(url, https, sizeof(https) - 1) && tailnet_hostname(url + sizeof(https) - 1))
	       ? TRANSFER_APPLIED : TRANSFER_UNKNOWN;
}

static bool read_status(tailscale_status_t *out) {
	int code;
	int64_t deadline = monotonic_ms() + 1000;
	int fd = local_request("GET /localapi/v0/sonix-status-v2 HTTP/1.0\r\n"
						   "Host: local-tailscaled.sock\r\n\r\n",
						   1, deadline, &code, NULL, NULL);
	if (fd < 0) {
		return false;
	}
	char body[1024];
	size_t used = 0;
	bool complete = false;
	while (code == 200 && used < sizeof(body) - 1) {
		ssize_t n = local_read(fd, body + used, sizeof(body) - 1 - used, deadline);
		if (n <= 0) {
			complete = n == 0;
			break;
		}
		used += (size_t)n;
	}
	close(fd);
	body[used] = 0;
	json_doc_t doc;
	if (!complete || strlen(body) != used || !json_parse(body, &doc)) {
		return false;
	}
	char backend[32];
	int root = json_root(&doc);
	if (!json_str_exact(&doc, json_get(&doc, root, "BackendState"), backend, sizeof(backend))) {
		json_free(&doc);
		return false;
	}
	out->has_identity = json_bool(&doc, json_get(&doc, root, "HasIdentity"), false);
	if (!strcmp(backend, "Running")) {
		out->state = TAILSCALE_CONNECTED;
		out->has_identity = true;
		if (json_str_exact(&doc, json_get(&doc, root, "DNSName"), out->dns_name, sizeof(out->dns_name))) {
			size_t len = strlen(out->dns_name);
			if (len && out->dns_name[len - 1] == '.') {
				out->dns_name[len - 1] = '\0';
			}
			if (!tailnet_hostname(out->dns_name)) {
				out->dns_name[0] = '\0';
			}
		}
		unsigned char ip[16];
		if (json_str_exact(&doc, json_get(&doc, root, "IPv4"), out->ipv4, sizeof(out->ipv4)) &&
			inet_pton(AF_INET, out->ipv4, ip) != 1) {
			out->ipv4[0] = '\0';
		}
		if (json_str_exact(&doc, json_get(&doc, root, "IPv6"), out->ipv6, sizeof(out->ipv6)) &&
			inet_pton(AF_INET6, out->ipv6, ip) != 1) {
			out->ipv6[0] = '\0';
		}
	} else if (!strcmp(backend, "NeedsMachineAuth")) {
		out->state = TAILSCALE_APPROVAL;
	} else if (!strcmp(backend, "NeedsLogin") || !strcmp(backend, "Stopped")) {
		out->state = TAILSCALE_SIGN_IN;
	}
	if (out->state == TAILSCALE_SIGN_IN || out->state == TAILSCALE_STARTING) {
		int auth = json_get(&doc, root, "AuthURL");
		static const char login_prefix[] = "https://login.tailscale.com/";
		if (json_str_exact(&doc, auth, out->auth_url, sizeof(out->auth_url)) &&
			strncmp(out->auth_url, login_prefix, sizeof(login_prefix) - 1) == 0) {
			out->state = TAILSCALE_SIGN_IN;
		} else {
			out->auth_url[0] = 0;
		}
	}
	json_free(&doc);
	return true;
}

static void stop_daemon(pid_t pid) {
	kill(pid, SIGTERM);
	const struct timespec delay = {.tv_nsec = 100000000};
	for (int i = 0; i < 10; i++) {
		pid_t result = waitpid(pid, NULL, WNOHANG);
		if (result == pid || (result < 0 && errno == ECHILD)) {
			unlink(TAILSCALE_SOCKET);
			return;
		}
		nanosleep(&delay, NULL);
	}
	kill(pid, SIGKILL);
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
	}
	unlink(TAILSCALE_SOCKET);
}

// Keep the request on internal storage until the identity and any interrupted
// atomic writes are gone. A power cut after confirmation must not resurrect it.
static bool mark_forget(void) {
	if (!private_directory(TAILSCALE_STATE_DIR)) {
		return false;
	}
	int dir = open(TAILSCALE_STATE_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (dir < 0) {
		return false;
	}
	int marker = openat(dir, FORGET_NAME, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	bool ok = marker >= 0 && fsync(marker) == 0 && fsync(dir) == 0;
	if (marker >= 0) {
		close(marker);
	}
	close(dir);
	return ok;
}

// Remove a private daemon directory without following directory symlinks.
static bool remove_profile_dir(int parent, const char *name) {
	int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		return errno == ENOENT;
	}
	DIR *dir = fdopendir(fd);
	if (!dir) {
		close(fd);
		return false;
	}
	bool ok = true;
	for (;;) {
		errno = 0;
		const struct dirent *entry = readdir(dir);
		if (!entry) {
			ok = errno == 0;
			break;
		}
		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) {
			continue;
		}
		if (unlinkat(fd, entry->d_name, 0) != 0 && !remove_profile_dir(fd, entry->d_name)) {
			ok = false;
			break;
		}
	}
	closedir(dir);
	return ok && unlinkat(parent, name, AT_REMOVEDIR) == 0;
}

static bool forget_identity(void) {
	if (!private_directory(TAILSCALE_STATE_DIR)) {
		return false;
	}
	int fd = open(TAILSCALE_STATE_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		return false;
	}
	DIR *dir = fdopendir(fd);
	if (!dir) {
		close(fd);
		return false;
	}
	bool ok = remove_profile_dir(fd, "tka-profiles") && remove_profile_dir(fd, "certs");
	while (ok) {
		errno = 0;
		const struct dirent *entry = readdir(dir);
		if (!entry) {
			ok = errno == 0;
			break;
		}
		if (!strcmp(entry->d_name, STATE_NAME) || !strncmp(entry->d_name, STATE_NAME ".tmp", sizeof(STATE_NAME ".tmp") - 1)) {
			ok = unlinkat(fd, entry->d_name, 0) == 0;
		}
	}
	ok = ok && fsync(fd) == 0 && unlinkat(fd, FORGET_NAME, 0) == 0 && fsync(fd) == 0;
	closedir(dir);
	return ok;
}

static bool current_revision(unsigned started_at) {
	pthread_mutex_lock(&lock);
	bool current = revision == started_at && !shutting_down;
	pthread_mutex_unlock(&lock);
	return current;
}

static bool stop_for_install(void *context) {
	pid_t *pid = context;
	if (*pid > 0) {
		stop_daemon(*pid);
		*pid = -1;
	}
	return true;
}

static void *daemon_worker(void *unused) {
	(void)unused;
	pid_t pid = -1;
	unsigned retry = 0, share_retry = 0;
	int64_t status_unavailable_since = 0;
	bool shared = false, served = false, rebind = false;
	time_t login_deadline = 0;
	bool login_failed = false;
	pthread_mutex_lock(&lock);
	for (;;) {
		bool run = enabled && !forget_pending && !shutting_down;
		bool stopping = stop_requested;
		bool remove_identity = forget_requested;
		bool share_requested = transfer_wanted;
		bool sign_in = login;
		bool enrolled = has_identity;
		bool requested = install_requested && !shutting_down && !forget_pending;
		bool migrate = migrate_on_start && run;
		install_requested = false;
		unsigned started_at = revision;
		unsigned woke_at = wake_serial;
		int64_t preparing_until = display_prepare_until;
		bool (*prepare)(void) = monotonic_ms() < preparing_until ? prepare_display_wake : NULL;
		login = forget_requested = false;
		pthread_mutex_unlock(&lock);

		if (prepare && run && !stopping && enrolled && pid > 0 && prepare()) {
			pthread_mutex_lock(&lock);
			if (preparing_until == display_prepare_until) {
				display_prepare_until = 0;
			}
			pthread_mutex_unlock(&lock);
		}

		if (migrate && !tailscale_available() && tailscale_package_available()) {
			pthread_mutex_lock(&lock);
			if (revision == started_at && !shutting_down) {
				requested = installing = true;
			}
			pthread_mutex_unlock(&lock);
		}
		if (requested) {
			cardaddon_result_t result = cardaddon_install(CARDADDON_TAILSCALE, &install_cancel, stop_for_install, &pid);
			pthread_mutex_lock(&lock);
			installing = false;
			migrate_on_start = false;
			install_result = result;
			pthread_mutex_unlock(&lock);
			retry = 0;
		}

		// Hold an enrolled daemon through standby so it can reuse its map
		// and sessions when the radio returns. A manual Wi-Fi disable
		// still stops it, and standby never starts a new process.
		bool available = tailscale_available();
		bool wifi_wanted = run && available && !stopping && wifi_get_enabled_or_parked();
		bool radio_on = wifi_wanted && wifi_get_enabled();
		bool wanted = radio_on || (wifi_wanted && enrolled && pid > 0);
		bool wifi_ready = radio_on && wifi_interface_address(NULL, 0);
		tailscale_status_t next = {.state = run ? TAILSCALE_WAIT_WIFI : TAILSCALE_OFF};
		if (stopping && run) {
			next.state = TAILSCALE_STARTING;
		}
		// The driver can remove and recreate wlan0 with the same address.
		// An enrolled daemon kept through that interval needs fresh sockets
		// and endpoints after the kernel installs the route again.
		if (pid > 0 && wanted && served && !wifi_ready) {
			rebind = true;
		}
		if (pid > 0 && !wanted) {
			stop_daemon(pid);
			pid = -1;
		}
		bool removed = remove_identity && forget_identity();
		if (!wanted) {
			retry = 0;
			login_deadline = 0;
			login_failed = false;
		} else if (pid > 0) {
			int exit_status;
			pid_t child = waitpid(pid, &exit_status, WNOHANG);
			if (child == pid || (child < 0 && errno == ECHILD)) {
				if (child == pid) {
					fprintf(stderr, "tailscale: daemon exited (status %d)\n", exit_status);
				}
				pid = -1;
				retry = 5;
				login_deadline = 0;
				login_failed = false;
			}
		}

		if (wanted) {
			next.state = wifi_ready ? TAILSCALE_STARTING : TAILSCALE_WAIT_WIFI;
			if (radio_on && pid < 0 && retry == 0 && current_revision(started_at)) {
				pid = start_daemon();
				status_unavailable_since = 0;
				served = false;
				rebind = false;
				if (pid < 0) {
					retry = 5;
				}
			}
			if (rebind && pid > 0 && wifi_ready && wifi_has_default_route() && current_revision(started_at)) {
				int64_t began = monotonic_ms();
				bool rebound = post("sonix-network-changed", "");
				fprintf(stderr, "tailscale: wake endpoint refresh %s in %lld ms\n",
						rebound ? "acknowledged" : "unavailable", (long long)(monotonic_ms() - began));
				rebind = false;
				pthread_mutex_lock(&lock);
				endpoint_refresh_pending = false;
				pthread_mutex_unlock(&lock);
			}

			if (retry > 0) {
				retry--;
				next.state = wifi_ready ? TAILSCALE_FAILED : TAILSCALE_WAIT_WIFI;
			} else if (!wifi_ready) {
				status_unavailable_since = 0;
			} else if (pid > 0 && read_status(&next)) {
				status_unavailable_since = 0;
				served |= next.state == TAILSCALE_CONNECTED;
				struct timespec now;
				clock_gettime(CLOCK_MONOTONIC, &now);
				if (sign_in && next.state == TAILSCALE_SIGN_IN && !next.auth_url[0] &&
					current_revision(started_at)) {
					sign_in = false;
					bool started = post("start", "{\"UpdatePrefs\":{\"WantRunning\":true,\"ShieldsUp\":true}}") && current_revision(started_at) && post("login-interactive", "");
					login_deadline = started ? now.tv_sec + 30 : 0;
					login_failed = !started;
				}
				if (next.state == TAILSCALE_CONNECTED || next.state == TAILSCALE_APPROVAL || next.auth_url[0]) {
					sign_in = false;
					login_deadline = 0;
					login_failed = false;
				} else if (login_deadline) {
					login_failed = now.tv_sec >= login_deadline;
					if (login_failed) {
						login_deadline = 0;
					} else {
						next.state = TAILSCALE_SIGNING_IN;
					}
				}
				if (login_failed) {
					next.state = TAILSCALE_SIGN_IN_FAILED;
				}
			} else if (pid > 0 && (!served || access(TAILSCALE_SOCKET, F_OK) != 0)) {
				// The cold daemon can take more than eight polls to load
				// its state on the R1. Wi-Fi events can also advance those
				// polls early. Use elapsed time to avoid a restart loop.
				int64_t now = monotonic_ms();
				if (!status_unavailable_since) {
					status_unavailable_since = now;
				}
				int grace = served ? TAILSCALE_MISSING_SOCKET_GRACE_MS : TAILSCALE_STARTUP_GRACE_MS;
				if (now - status_unavailable_since >= grace) {
					fprintf(stderr, "tailscale: restarting after local status stayed unavailable\n");
					stop_daemon(pid);
					pid = -1;
					retry = 5;
					next.state = TAILSCALE_FAILED;
				}
			} else {
				// A connected daemon can still serve tunnels when an
				// individual status call fails and the socket remains.
				status_unavailable_since = 0;
			}
		}

		char share_url[sizeof(transfer_url)] = "";
		bool publish = false;
		if (pid < 0) {
			pthread_mutex_lock(&transfer_rpc_lock);
			transfer_may_be_live = false;
			pthread_mutex_unlock(&transfer_rpc_lock);
			shared = false;
			share_retry = 0;
			publish = true;
		} else if (shared || (share_requested && next.state == TAILSCALE_CONNECTED)) {
			pthread_mutex_lock(&transfer_rpc_lock);
			pthread_mutex_lock(&lock);
			bool share_now = enabled && transfer_wanted && next.state == TAILSCALE_CONNECTED;
			pthread_mutex_unlock(&lock);
			if (!share_now || !share_retry || shared) {
				transfer_may_be_live |= share_now;
				transfer_reply_t reply = post_transfer(share_now, share_url, sizeof(share_url));
				if (reply != TRANSFER_APPLIED && (shared || reply == TRANSFER_UNKNOWN)) {
					if (post_transfer(false, share_url, sizeof(share_url)) != TRANSFER_APPLIED) {
						// An ambiguous enable must not leave a listener behind.
						stop_daemon(pid);
						pid = -1;
						next.state = TAILSCALE_STARTING;
					}
				}
				shared = share_now && reply == TRANSFER_APPLIED;
				transfer_may_be_live = shared;
				share_retry = share_now && !shared ? 5 : 0;
				publish = true;
			} else {
				share_retry--;
			}
			pthread_mutex_unlock(&transfer_rpc_lock);
		}

		pthread_mutex_lock(&lock);
		endpoint_refresh_pending = pid > 0 && rebind;
		if (publish) {
			snprintf(transfer_url, sizeof(transfer_url), "%s", shared && transfer_wanted ? share_url : "");
		}
		if (stopping && revision == started_at) {
			stop_requested = false;
		}
		if (remove_identity && !forget_requested) {
			forget_pending = !removed;
			has_identity = !removed && has_identity;
			status = (tailscale_status_t){.state = removed ? TAILSCALE_OFF : TAILSCALE_FORGET_FAILED};
		} else if (revision == started_at && !forget_pending && !shutting_down) {
			has_identity |= next.has_identity;
			status = next;
		}
		if (shutting_down && pid < 0 && !forget_requested) {
			break;
		}
		bool new_request = login;
		// If Wi-Fi or the status socket was briefly unavailable, a single
		// sign-in press still belongs to this enabled session. Give LocalAPI
		// time to recover before trying again.
		if (sign_in && run && revision == started_at && !shutting_down) {
			login = true;
		}
		if (!stopping && revision == started_at && wake_serial == woke_at && !new_request &&
			!forget_requested && !shutting_down) {
			if ((!enabled && pid < 0) || (wifi_wanted && !radio_on)) {
				pthread_cond_wait(&changed, &lock);
			} else {
				struct timespec deadline;
				clock_gettime(CLOCK_MONOTONIC, &deadline);
				bool preparing = monotonic_ms() < display_prepare_until;
				bool steady = status.state == TAILSCALE_CONNECTED && !watching_status && !rebind && !preparing;
				if (login_deadline) {
					deadline.tv_nsec += 200000000;
					deadline.tv_sec += deadline.tv_nsec / 1000000000;
					deadline.tv_nsec %= 1000000000;
				} else {
					deadline.tv_sec += steady ? TAILSCALE_IDLE_POLL_SECS : 1;
				}
				pthread_cond_timedwait(&changed, &lock, &deadline);
			}
		}
	}
	worker_started = false;
	pthread_cond_broadcast(&changed);
	pthread_mutex_unlock(&lock);
	return NULL;
}

static bool start_worker(void) {
	pthread_once(&init_cond, init_condition);
	if (!condition_ready || shutting_down) {
		return false;
	}
	if (!worker_started) {
		pthread_t thread;
		worker_started = pthread_create(&thread, NULL, daemon_worker, NULL) == 0;
		if (worker_started) {
			pthread_detach(thread);
		}
	}
	return worker_started;
}

void tailscale_init(void) {
	bool wifi_on = wifi_get_enabled();
	pthread_mutex_lock(&lock);
	enabled = config_get_bool("tailscale", "enabled", config_get_bool("subsonic", "tailscale", false));
	has_identity = saved_identity();
	if (access(FORGET_FILE, F_OK) == 0) {
		config_set_bool("tailscale", "enabled", false);
		config_save();
		enabled = false;
		forget_pending = forget_requested = true;
		status.state = start_worker() ? TAILSCALE_FORGETTING : TAILSCALE_FORGET_FAILED;
	} else if (enabled) {
		migrate_on_start = cardaddon_supported() && !tailscale_available();
		reconnect_until = wifi_on ? monotonic_ms() + TAILSCALE_RECONNECT_MS : 0;
		status.state = (tailscale_available() || migrate_on_start) && start_worker()
			? TAILSCALE_STARTING : TAILSCALE_FAILED;
	}
	pthread_mutex_unlock(&lock);
}

bool tailscale_enabled(void) {
	pthread_mutex_lock(&lock);
	bool value = enabled;
	pthread_mutex_unlock(&lock);
	return value;
}

bool tailscale_settings_visible(void) {
#ifdef HOST_BUILD
	return false;
#else
	return cardaddon_supported() || tailscale_available() || tailscale_enabled() || access(TAILSCALE_STATE_DIR, F_OK) == 0;
#endif
}

bool tailscale_package_available(void) {
	return cardaddon_available(CARDADDON_TAILSCALE);
}

bool tailscale_install_package(void) {
	pthread_mutex_lock(&lock);
	bool queued = !installing && !forget_pending && tailscale_package_available() && start_worker();
	if (queued) {
		install_requested = installing = true;
		install_result = CARDADDON_OK;
		atomic_store(&install_cancel, false);
		login = false;
		revision++;
		pthread_cond_signal(&changed);
	}
	pthread_mutex_unlock(&lock);
	return queued;
}

bool tailscale_set_enabled(bool value) {
	bool wifi_on = wifi_get_enabled();
	pthread_mutex_lock(&lock);
	bool ok = !shutting_down && (!value || (!forget_pending && tailscale_available() && start_worker()));
	if (ok && value != enabled) {
		config_set_bool("tailscale", "enabled", value);
		ok = config_save();
		if (ok) {
			enabled = value;
			reconnect_until = value && wifi_on ? monotonic_ms() + TAILSCALE_RECONNECT_MS : 0;
			if (!value && worker_started) {
				stop_requested = true;
			}
			login = false;
			revision++;
			status = (tailscale_status_t){.state = value ? TAILSCALE_STARTING : TAILSCALE_OFF};
			if (worker_started) {
				pthread_cond_signal(&changed);
			}
		} else {
			config_set_bool("tailscale", "enabled", enabled);
		}
	}
	pthread_mutex_unlock(&lock);
	return ok;
}

void tailscale_sign_in(void) {
	pthread_mutex_lock(&lock);
	if (worker_started && enabled && (status.state == TAILSCALE_SIGN_IN || status.state == TAILSCALE_SIGN_IN_FAILED)) {
		login = true;
		status.state = TAILSCALE_SIGNING_IN;
		pthread_cond_signal(&changed);
	}
	pthread_mutex_unlock(&lock);
}

bool tailscale_forget(void) {
	pthread_mutex_lock(&lock);
	if (!shutting_down && status.state == TAILSCALE_FORGETTING) {
		pthread_mutex_unlock(&lock);
		return true;
	}
	bool queued = !installing && start_worker() && mark_forget();
	if (queued) {
		// Record removal before changing the setting. The marker wins over
		// an older enabled setting if power fails during either write.
		config_set_bool("tailscale", "enabled", false);
		config_save();
		enabled = login = false;
		forget_pending = forget_requested = true;
		revision++;
		status = (tailscale_status_t){.state = TAILSCALE_FORGETTING};
		pthread_cond_signal(&changed);
	}
	pthread_mutex_unlock(&lock);
	return queued;
}

// A revision cancels a dial. A Wi-Fi or page hint only wakes the supervisor
// so it can check its current state, including the kernel Wi-Fi address.
static void wake_worker(void) {
	wake_serial++;
	if (worker_started) {
		pthread_cond_signal(&changed);
	}
}

void tailscale_network_changed(void) {
	bool wifi_on = wifi_get_enabled();
	pthread_mutex_lock(&lock);
	reconnect_until = enabled && wifi_on ? monotonic_ms() + TAILSCALE_RECONNECT_MS : 0;
	wake_worker();
	pthread_mutex_unlock(&lock);
}

void tailscale_display_woke(bool (*prepare)(void)) {
	pthread_mutex_lock(&lock);
	if (enabled && has_identity) {
		int64_t now = monotonic_ms();
		reconnect_until = now + TAILSCALE_RECONNECT_MS;
		display_prepare_until = now + TAILSCALE_DISPLAY_PREPARE_MS;
		prepare_display_wake = prepare;
		wake_worker();
	}
	pthread_mutex_unlock(&lock);
}

void tailscale_watch_status(bool watching) {
	pthread_mutex_lock(&lock);
	watching_status = watching;
	wake_worker();
	pthread_mutex_unlock(&lock);
}

void tailscale_transfer_set_active(bool active) {
	pthread_mutex_lock(&lock);
	if (transfer_wanted != active) {
		transfer_wanted = active;
		if (!active) {
			transfer_url[0] = '\0';
		}
		wake_worker();
	}
	pthread_mutex_unlock(&lock);
}

bool tailscale_transfer_release_card(void) {
	tailscale_transfer_set_active(false);
	pthread_mutex_lock(&transfer_rpc_lock);
	char url[320];
	bool released = !transfer_may_be_live || post_transfer(false, url, sizeof(url)) == TRANSFER_APPLIED;
	transfer_may_be_live = !released;
	pthread_mutex_unlock(&transfer_rpc_lock);
	if (!released) {
		pthread_mutex_lock(&lock);
		stop_requested = true;
		wake_worker();
		pthread_mutex_unlock(&lock);
	}
	return released;
}

void tailscale_transfer_url(char *out, size_t size) {
	pthread_mutex_lock(&lock);
	snprintf(out, size, "%s", enabled ? transfer_url : "");
	pthread_mutex_unlock(&lock);
}

void tailscale_get_status(tailscale_status_t *out) {
	pthread_mutex_lock(&lock);
	*out = status;
	if (installing) {
		out->state = TAILSCALE_INSTALLING;
	} else if (install_result == CARDADDON_NO_SPACE) {
		out->state = TAILSCALE_INSTALL_NO_SPACE;
	} else if (install_result == CARDADDON_ERROR) {
		out->state = TAILSCALE_INSTALL_FAILED;
	} else if (cardaddon_supported() && !tailscale_available() && !forget_pending) {
		out->state = TAILSCALE_INSTALL;
	}
	out->has_identity = has_identity;
	pthread_mutex_unlock(&lock);
}

void tailscale_shutdown(void) {
	pthread_mutex_lock(&lock);
	shutting_down = true;
	atomic_store(&install_cancel, true);
	if (worker_started) {
		pthread_cond_signal(&changed);
		struct timespec deadline;
		clock_gettime(CLOCK_MONOTONIC, &deadline);
		deadline.tv_sec += 4;
		while (worker_started && pthread_cond_timedwait(&changed, &lock, &deadline) == 0) {
		}
	}
	pthread_mutex_unlock(&lock);
}
