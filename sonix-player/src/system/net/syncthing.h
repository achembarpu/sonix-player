#ifndef SONIX_SYNCTHING_H
#define SONIX_SYNCTHING_H

#include "syncthingsetup.h"

typedef enum {
	SYNCTHING_OFF, SYNCTHING_INSTALL, SYNCTHING_PAIR, SYNCTHING_CARD, SYNCTHING_WIFI,
	SYNCTHING_TAILNET, SYNCTHING_RUNNING, SYNCTHING_FAILED
} syncthing_status_t;

typedef enum {
	SYNCTHING_SETUP_IDLE, SYNCTHING_SETUP_BUSY, SYNCTHING_SETUP_DONE, SYNCTHING_SETUP_ERROR
} syncthing_setup_t;

typedef enum {
	SYNCTHING_INSTALL_PACKAGE, SYNCTHING_READ_IDENTITY, SYNCTHING_SAVE_PEER
} syncthing_action_t;

bool syncthing_enabled(void);
bool syncthing_set_enabled(bool on);
syncthing_status_t syncthing_status(void);
bool syncthing_setup_request(syncthing_action_t action, const syncthing_peer_t *peer);
syncthing_setup_t syncthing_setup_result(char id[SYNCTHING_ID_SIZE]);
void syncthing_poll(void);
bool syncthing_release_card(void);
void syncthing_shutdown(void);

#endif
