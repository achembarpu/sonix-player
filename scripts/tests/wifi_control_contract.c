#include "src/system/net/wifi.c"

#include <assert.h>

void logging_child_stdio(void) {}
void clock_network_sync(void) {}
void thread_be_background(const char *name) { (void)name; }
bool power_screen_is_on(void) { return true; }
bool sysserver_available(void) { return false; }
int sysserver_request(const char *command, char *reply, size_t size) {
	(void)command;
	(void)reply;
	(void)size;
	assert(false);
	return -1;
}

static _Atomic unsigned changes;
void tailscale_network_changed(void) { changes++; }

static void wait_state(wifi_state_t state, uint32_t limit_ms) {
	uint32_t start = now_ms();
	do {
		wifi_status_t status;
		wifi_get_status(&status);
		if (status.state == state) {
			return;
		}
		sleep_ms(5);
	} while (now_ms() - start < limit_ms);
	assert(false);
}

int main(int argc, char **argv) {
	assert(argc == 3);
	if (!strcmp(argv[1], "benchmark")) {
		uint32_t start = now_ms();
		char status[256], signal[32];
		for (int i = 0; i < 50; i++) {
			assert(wpa1("status", status, sizeof(status)) == 0 && strstr(status, "wpa_state="));
			assert(wpa1("signal_poll", signal, sizeof(signal)) == 0 && strstr(signal, "RSSI="));
		}
		printf("100 status/signal reads: %u ms\n", now_ms() - start);
		return 0;
	}
	if (!strcmp(argv[1], "mutation")) {
		char reply[64];
		assert(wpa1("add_network", reply, sizeof(reply)) == -2 && !reply[0]);
		assert(wpa1("status", reply, sizeof(reply)) == 0 && strstr(reply, "wpa_state="));
		return 0;
	}

	if (!strcmp(argv[1], "configure")) {
		assert(connect_direct("Fixture", "sample #\\\" secret") == DIRECT_OK);
		return 0;
	}
	if (!strcmp(argv[1], "restart")) {
		char reply[64];
		assert(wpa1("status", reply, sizeof(reply)) == 0 && strstr(reply, "DISCONNECTED"));
		assert(close(creat(argv[2], 0600)) == 0);
		uint32_t start = now_ms();
		while (access(argv[2], F_OK) == 0 && now_ms() - start < 1000) {
			sleep_ms(5);
		}
		assert(wpa1("status", reply, sizeof(reply)) == 0 && strstr(reply, "COMPLETED"));
		return 0;
	}

	assert(!strcmp(argv[1], "events"));
	g_enabled = true;
	wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	assert(wake_fd >= 0);
	assert(pthread_create(&worker, NULL, wifi_worker, NULL) == 0);
	wait_state(WIFI_STATE_ON, 4000);

	uint32_t started = now_ms();
	assert(close(creat(argv[2], 0600)) == 0);
	wait_state(WIFI_STATE_CONNECTED, 1500);
	printf("link event to published status: %u ms\n", now_ms() - started);
	assert(changes > 0);

	started = now_ms();
	wifi_scan_start();
	while (wifi_scan_running() && now_ms() - started < 1500) {
		sleep_ms(5);
	}
	assert(!wifi_scan_running());
	wifi_network_t network;
	assert(wifi_get_networks(&network, 1) == 1 && network.current && network.saved);
	printf("scan completion to results: %u ms\n", now_ms() - started);
	return 0;
}
