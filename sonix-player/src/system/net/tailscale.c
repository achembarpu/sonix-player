#include "tailscale.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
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
#include "src/system/core/json.h"
#include "src/system/net/wifi.h"

#ifndef TAILSCALE_SOCKET
#define TAILSCALE_SOCKET "/run/sonix-tailscale/control.sock"
#endif
#define STATE_DIR "/usr/data/sonix-tailscale"
#define RUN_DIR "/run/sonix-tailscale"
#define STATE_FILE STATE_DIR "/tailscaled.state"
#define DAEMON "/usr/bin/tailscaled"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static bool enabled, login, forget, shutting_down, worker_started;
static tailscale_status_t status;

static int local_request(const char *request, int timeout, int *code) {
	*code = 0;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		return -1;
	}
	const struct timeval tv = {.tv_sec = timeout};
	struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = TAILSCALE_SOCKET};
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) || setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) || connect(fd, (struct sockaddr *)&address, sizeof(address))) {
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
			close(fd);
			return -1;
		}
		request += n;
		left -= (size_t)n;
	}
	// Leave all bytes following the upgrade in the socket for OpenSSL.
	char headers[2048];
	size_t count = 0;
	while (count < sizeof(headers) - 1) {
		ssize_t n = recv(fd, headers + count, 1, 0);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n != 1) {
			break;
		}
		count++;
		if (count >= 4 && !memcmp(headers + count - 4, "\r\n\r\n", 4)) {
			headers[count] = 0;
			if (sscanf(headers, "HTTP/1.%*1[01] %d", code) == 1) {
				return fd;
			}
			break;
		}
	}
	close(fd);
	return -1;
}

int tailscale_dial(const char *host, int port, int timeout, const char **error) {
	size_t length = strlen(host);
	if (length <= 7 || strcasecmp(host + length - 7, ".ts.net") || strspn(host, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-") != length) {
		*error = "tailscale_hostname";
		return -1;
	}
	char request[512];
	int n = snprintf(request, sizeof(request),
					 "POST /localapi/v0/dial HTTP/1.1\r\nHost: local-tailscaled.sock\r\n"
					 "Connection: upgrade\r\nUpgrade: ts-dial\r\nContent-Length: 0\r\n"
					 "Dial-Host: %s\r\nDial-Port: %d\r\n\r\n",
					 host, port);
	if (n < 0 || (size_t)n >= sizeof(request)) {
		*error = "tailscale_hostname";
		return -1;
	}
	int code;
	int fd = local_request(request, timeout, &code);
	if (fd >= 0 && code == 101) {
		return fd;
	}
	if (fd >= 0) {
		close(fd);
	}
	*error = code ? "tailscale_service_unreachable" : "tailscale_unavailable";
	return -1;
}

bool tailscale_available(void) {
#ifdef HOST_BUILD
	return false;
#else
	return access(DAEMON, X_OK) == 0;
#endif
}

static bool private_directory(const char *path) {
	if (mkdir(path, 0700) && errno != EEXIST) {
		return false;
	}
	struct stat st;
	return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && (st.st_mode & 0777) == 0700;
}

static pid_t start_daemon(void) {
	if (!private_directory(STATE_DIR) || !private_directory(RUN_DIR)) {
		return -1;
	}
	struct stat st;
	if (lstat(STATE_FILE, &st) == 0 && (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) != 0)) {
		return -1;
	}
	unlink(TAILSCALE_SOCKET);
	const char *args[] = {DAEMON, "--tun=userspace-networking", "--statedir=" STATE_DIR, "--state=" STATE_FILE, "--socket=" TAILSCALE_SOCKET, "--no-logs-no-support", NULL};
	const char *env[] = {"PATH=/usr/bin:/bin", "GOMAXPROCS=1", "GOMEMLIMIT=12MiB", "SSL_CERT_FILE=/etc/ssl/cert.pem", NULL};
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
		umask(077);
		execve(DAEMON, (char *const *)args, (char *const *)env);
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
	int fd = local_request(request, 2, &code);
	if (fd >= 0) {
		close(fd);
	}
	return code == 204;
}

static bool read_status(tailscale_status_t *out) {
	int code;
	int fd = local_request("GET /localapi/v0/status?peers=false HTTP/1.0\r\n"
						   "Host: local-tailscaled.sock\r\n\r\n",
						   1, &code);
	if (fd < 0) {
		return false;
	}
	char body[8192];
	size_t used = 0;
	bool complete = false;
	while (code == 200 && used < sizeof(body) - 1) {
		ssize_t n = read(fd, body + used, sizeof(body) - 1 - used);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			complete = n == 0;
			break;
		}
		used += (size_t)n;
	}
	close(fd);
	body[used] = 0;
	json_doc_t doc;
	if (!complete || !json_parse(body, &doc)) {
		return false;
	}
	char backend[32];
	int root = json_root(&doc);
	json_obj_str(&doc, root, "BackendState", backend, sizeof(backend));
	if (!strcmp(backend, "Running")) {
		out->state = TAILSCALE_CONNECTED;
	} else if (!strcmp(backend, "NeedsMachineAuth")) {
		out->state = TAILSCALE_APPROVAL;
	} else if (!strcmp(backend, "NeedsLogin") || !strcmp(backend, "Stopped")) {
		out->state = TAILSCALE_SIGN_IN;
		json_obj_str(&doc, root, "AuthURL", out->auth_url, sizeof(out->auth_url));
		if (strncmp(out->auth_url, "https://login.tailscale.com/", sizeof("https://login.tailscale.com/") - 1) != 0) {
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
		if (result > 0 || (result < 0 && errno == ECHILD)) {
			return;
		}
		nanosleep(&delay, NULL);
	}
	kill(pid, SIGKILL);
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
	}
}

static void *daemon_worker(void *unused) {
	(void)unused;
	pid_t pid = -1;
	unsigned retry = 0, starting = 0, enrollment_wait = 0;
	bool enrollment_failed = false, forget_failed = false;
	pthread_mutex_lock(&lock);
	for (;;) {
		bool run = enabled && !shutting_down;
		bool remove_identity = forget;
		bool sign_in = login;
		login = false;
		forget = false;
		pthread_mutex_unlock(&lock);

		wifi_status_t wifi;
		wifi_get_status(&wifi);
		bool wanted = run && wifi.state == WIFI_STATE_CONNECTED && wifi.ip[0] && !remove_identity;
		tailscale_status_t next = {.state = run ? TAILSCALE_WAIT_WIFI : TAILSCALE_OFF};
		if (pid > 0 && !wanted) {
			stop_daemon(pid);
			unlink(TAILSCALE_SOCKET);
			pid = -1;
		}
		if (remove_identity) {
			forget_failed = !private_directory(STATE_DIR) || (unlink(STATE_FILE) && errno != ENOENT);
		}
		if (!wanted) {
			retry = 0;
			enrollment_wait = 0;
			enrollment_failed = false;
			if (forget_failed) {
				next.state = TAILSCALE_FAILED;
			}
		} else if (pid > 0 && waitpid(pid, NULL, WNOHANG) != 0) {
			pid = -1;
			retry = 5;
		}
		if (wanted) {
			next.state = TAILSCALE_STARTING;
			forget_failed = false;
			if (pid < 0 && retry == 0) {
				pid = start_daemon();
				starting = 0;
				if (pid < 0) {
					retry = 5;
				}
			}
			if (retry > 0) {
				retry--;
				next.state = TAILSCALE_FAILED;
			} else if (pid > 0 && read_status(&next)) {
				starting = 0;
				if (sign_in) {
					bool started = post("start", "{\"UpdatePrefs\":{\"WantRunning\":true,\"ShieldsUp\":true}}") && post("login-interactive", "");
					enrollment_wait = started ? 30 : 0;
					enrollment_failed = !started;
				}
				if (next.state == TAILSCALE_CONNECTED || next.state == TAILSCALE_APPROVAL || next.auth_url[0]) {
					enrollment_wait = 0;
					enrollment_failed = false;
				} else if (enrollment_wait > 0) {
					enrollment_failed = --enrollment_wait == 0;
					if (!enrollment_failed) {
						next.state = TAILSCALE_STARTING;
					}
				}
				if (enrollment_failed) {
					next.state = TAILSCALE_SIGN_IN_FAILED;
				}
			} else if (++starting >= 8) {
				stop_daemon(pid);
				pid = -1;
				retry = 5;
				next.state = TAILSCALE_FAILED;
			}
		}
		pthread_mutex_lock(&lock);
		if (run == enabled && !shutting_down) {
			status = next;
		}
		if (shutting_down && pid < 0) {
			break;
		}
		if (run == enabled && !login && !forget && !shutting_down) {
			struct timespec deadline;
			clock_gettime(CLOCK_REALTIME, &deadline);
			deadline.tv_sec++;
			pthread_cond_timedwait(&changed, &lock, &deadline);
		}
	}
	pthread_mutex_unlock(&lock);
	return NULL;
}

static bool start_worker(void) {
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
	pthread_mutex_lock(&lock);
	enabled = config_get_bool("subsonic", "tailscale", false);
	if (enabled && (!tailscale_available() || !start_worker())) {
		status.state = TAILSCALE_FAILED;
	}
	pthread_mutex_unlock(&lock);
}

bool tailscale_enabled(void) {
	pthread_mutex_lock(&lock);
	bool value = enabled;
	pthread_mutex_unlock(&lock);
	return value;
}

bool tailscale_set_enabled(bool value) {
	pthread_mutex_lock(&lock);
	bool old = enabled;
	config_set_bool("subsonic", "tailscale", value);
	bool ok = (!value || (tailscale_available() && start_worker())) && config_save();
	if (ok) {
		enabled = value;
		login = false;
		status = (tailscale_status_t){.state = value ? TAILSCALE_STARTING : TAILSCALE_OFF};
		pthread_cond_signal(&changed);
	} else {
		config_set_bool("subsonic", "tailscale", old);
	}
	pthread_mutex_unlock(&lock);
	return ok;
}

void tailscale_sign_in(void) {
	pthread_mutex_lock(&lock);
	login = enabled && (status.state == TAILSCALE_SIGN_IN || status.state == TAILSCALE_SIGN_IN_FAILED);
	pthread_cond_signal(&changed);
	pthread_mutex_unlock(&lock);
}

bool tailscale_forget(void) {
	if (!tailscale_set_enabled(false)) {
		return false;
	}
	pthread_mutex_lock(&lock);
	bool queued = start_worker();
	forget = queued;
	pthread_cond_signal(&changed);
	pthread_mutex_unlock(&lock);
	return queued;
}

void tailscale_get_status(tailscale_status_t *out) {
	pthread_mutex_lock(&lock);
	*out = status;
	pthread_mutex_unlock(&lock);
}

void tailscale_shutdown(void) {
	pthread_mutex_lock(&lock);
	shutting_down = true;
	pthread_cond_signal(&changed);
	pthread_mutex_unlock(&lock);
}
