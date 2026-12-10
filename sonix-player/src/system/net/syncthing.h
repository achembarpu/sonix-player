#ifndef SONIX_SYNCTHING_H
#define SONIX_SYNCTHING_H

#include "syncthingsetup.h"
#include <time.h>

typedef enum {
	SYNCTHING_OFF, SYNCTHING_INSTALL, SYNCTHING_PAIR, SYNCTHING_CARD, SYNCTHING_WIFI,
	SYNCTHING_TAILNET, SYNCTHING_RUNNING, SYNCTHING_CONNECTED, SYNCTHING_SYNCING,
	SYNCTHING_INDEXING, SYNCTHING_CURRENT, SYNCTHING_SYNC_ERROR, SYNCTHING_FAILED
} syncthing_status_t;

typedef enum {
	SYNCTHING_SETUP_IDLE, SYNCTHING_SETUP_BUSY, SYNCTHING_SETUP_DONE, SYNCTHING_SETUP_ERROR, SYNCTHING_SETUP_NO_SPACE
} syncthing_setup_t;

typedef enum {
	SYNCTHING_INSTALL_PACKAGE, SYNCTHING_READ_IDENTITY, SYNCTHING_SAVE_PEER
} syncthing_action_t;

bool syncthing_enabled(void);
bool syncthing_set_enabled(bool on);
syncthing_status_t syncthing_status(void);
void syncthing_sync_now(void);
time_t syncthing_last_sync(void);
bool syncthing_setup_request(syncthing_action_t action, const syncthing_peer_t *peer);
syncthing_setup_t syncthing_setup_result(char id[SYNCTHING_ID_SIZE]);
void syncthing_poll(void);
void syncthing_screen_changed(bool on);
void syncthing_set_foreground_busy(bool busy);
bool syncthing_transfer_active(void);
bool syncthing_yield_for_tailscale(void);
bool syncthing_release_card(void);
void syncthing_shutdown(void);

#endif
