#include "r1i2c.h"

#ifndef HOST_BUILD
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

// The X1600 soc_gpio module's userspace interface.
#define GPIO_SET_FUNCTION _IO('G', 0x78)
#define GPIO_DUMP_FUNCTION _IO('G', 0x79)
#define GPIO_READ_PIN _IO('G', 0x7a)

static const char scl[] = "PA28";
static const char sda[] = "PA29";
static volatile sig_atomic_t interrupted;

static void interrupt_recovery(int signal_number) {
	(void)signal_number;
	interrupted = 1;
}

static int pin_function(int gpio, const char *pin, const char *function) {
	struct {
		const char *pin;
		int count;
		const char *funcs[1];
	} args = {pin, 1, {function}};
	return ioctl(gpio, GPIO_SET_FUNCTION, &args);
}

static bool uses_i2c_function(int gpio, const char *pin) {
	char text[32] = {0};
	struct {
		const char *pin;
		char *text;
		unsigned int length;
	} args = {pin, text, sizeof(text)};
	return ioctl(gpio, GPIO_DUMP_FUNCTION, &args) == 0 && !strcmp(text, "func2 no pull_hiz");
}

static void clock_delay(void) {
	const struct timespec period = {0, 10000};
	nanosleep(&period, NULL);
}

static bool wait_for_clock(int gpio) {
	for (int i = 0; i < 16 && !interrupted; i++) {
		if (ioctl(gpio, GPIO_READ_PIN, scl) == 1) {
			return true;
		}
		clock_delay();
	}
	return false;
}

int r1_i2c0_recover(const char *gpio_device) {
	if (access("/sys/bus/i2c/devices/0-0034/driver", F_OK) == 0 ||
		access("/sys/bus/i2c/devices/0-0062/driver", F_OK) == 0) {
		return 0;
	}
	int gpio = open(gpio_device, O_RDONLY | O_CLOEXEC);
	if (gpio < 0) {
		return 1;
	}
	int clock = ioctl(gpio, GPIO_READ_PIN, scl);
	int data = ioctl(gpio, GPIO_READ_PIN, sda);
	if (clock == 1 && data == 1) {
		close(gpio);
		return 0;
	}
	if (clock != 1 || data != 0 || !uses_i2c_function(gpio, scl) || !uses_i2c_function(gpio, sda)) {
		close(gpio);
		return 1;
	}

	struct sigaction action = {.sa_handler = interrupt_recovery};
	sigemptyset(&action.sa_mask);
	sigaction(SIGINT, &action, NULL);
	sigaction(SIGTERM, &action, NULL);
	sigaction(SIGHUP, &action, NULL);
	unsigned int pulses = 0;
	bool cleared = false;
	if (pin_function(gpio, sda, "input") < 0 || pin_function(gpio, scl, "input") < 0 || !wait_for_clock(gpio)) {
		goto restore;
	}
	// An interrupted transfer can leave a peripheral holding SDA. Supply at
	// most nine clock pulses. Both pins are open drain, using input for high.
	while (pulses < 9 && !interrupted && ioctl(gpio, GPIO_READ_PIN, sda) == 0) {
		if (pin_function(gpio, scl, "output0") < 0) {
			goto restore;
		}
		clock_delay();
		if (pin_function(gpio, scl, "input") < 0 || !wait_for_clock(gpio)) {
			goto restore;
		}
		clock_delay();
		pulses++;
	}
	if (interrupted || ioctl(gpio, GPIO_READ_PIN, sda) != 1 ||
		pin_function(gpio, scl, "output0") < 0 || pin_function(gpio, sda, "output0") < 0) {
		goto restore;
	}
	// STOP releases SDA while SCL is high.
	clock_delay();
	if (pin_function(gpio, scl, "input") < 0 || !wait_for_clock(gpio)) {
		goto restore;
	}
	clock_delay();
	if (pin_function(gpio, sda, "input") == 0) {
		clock_delay();
		cleared = ioctl(gpio, GPIO_READ_PIN, scl) == 1 && ioctl(gpio, GPIO_READ_PIN, sda) == 1;
	}

restore:
	pin_function(gpio, sda, "input");
	pin_function(gpio, scl, "input");
	pin_function(gpio, scl, "func2");
	pin_function(gpio, sda, "func2");
	bool restored = uses_i2c_function(gpio, scl) && uses_i2c_function(gpio, sda);
	close(gpio);
	if (cleared && restored && !interrupted) {
		printf("i2c0: recovered after %u clock pulses\n", pulses);
		return 0;
	}
	fprintf(stderr, "i2c0: bus clear failed after %u clock pulses (pin functions %s)\n",
			pulses, restored ? "restored" : "could not be restored");
	return 1;
}
#endif
