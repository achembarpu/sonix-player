#ifndef TAILSCALE_H
#define TAILSCALE_H

#ifndef TAILSCALE_LOOPBACK_SOCKS_PORT
#define TAILSCALE_LOOPBACK_SOCKS_PORT "1055"
#endif
#define TAILSCALE_LOOPBACK_SOCKS "127.0.0.1:" TAILSCALE_LOOPBACK_SOCKS_PORT

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
	TAILSCALE_OFF,
	TAILSCALE_WAIT_WIFI,
	TAILSCALE_STARTING,
	TAILSCALE_SIGN_IN,
	TAILSCALE_SIGNING_IN,
	TAILSCALE_SIGN_IN_FAILED,
	TAILSCALE_APPROVAL,
	TAILSCALE_CONNECTED,
	TAILSCALE_FAILED,
	TAILSCALE_FORGETTING,
	TAILSCALE_FORGET_FAILED,
	TAILSCALE_INSTALL,
	TAILSCALE_INSTALLING,
	TAILSCALE_INSTALL_FAILED,
	TAILSCALE_INSTALL_NO_SPACE,
} tailscale_state_t;

typedef struct {
	tailscale_state_t state;
	bool has_identity;
	char dns_name[254];
	char ipv4[16], ipv6[46];
	char auth_url[512];
} tailscale_status_t;

void tailscale_init(void);
bool tailscale_available(void);
bool tailscale_package_available(void);
bool tailscale_install_package(void);
bool tailscale_settings_visible(void);
bool tailscale_enabled(void);
bool tailscale_set_enabled(bool enabled);
void tailscale_sign_in(void);
bool tailscale_forget(void);
void tailscale_network_changed(void);
// Request wake preparation on the supervisor, away from the display thread.
void tailscale_display_woke(bool (*prepare)(void));
void tailscale_watch_status(bool watching);
void tailscale_transfer_set_active(bool active);
bool tailscale_transfer_release_card(void);
void tailscale_transfer_url(char *out, size_t size);
void tailscale_get_status(tailscale_status_t *out);
void tailscale_shutdown(void);

// Selects the device network for an origin using a full tailnet hostname.
bool tailscale_routes_host(const char *host);

// Returns a private, tailnet-only tunnel to the host. The caller still owns
// origin TLS, including SNI and hostname verification.
int tailscale_dial(const char *host, int port, int timeout, const char **error, bool (*watch)(int, void *), void *context);
// Try the existing tunnel route once, within the supplied dial timeout.
int tailscale_try_dial(const char *host, int port, int timeout, const char **error, bool (*watch)(int, void *),
					  void *context);

// Zero outside enrolled Wi-Fi recovery. A retry in one request uses the
// same CLOCK_MONOTONIC deadline even if later network events extend recovery.
int64_t tailscale_reconnect_deadline(void);
bool tailscale_wait_reconnect(int64_t limit, bool (*watch)(int, void *), void *context);

#endif
