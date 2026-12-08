#ifndef SONIX_SYNCTHING_H
#define SONIX_SYNCTHING_H

#include <stdbool.h>

typedef enum {
	SYNCTHING_OFF, SYNCTHING_INSTALL, SYNCTHING_CARD, SYNCTHING_WIFI,
	SYNCTHING_TAILNET, SYNCTHING_RUNNING, SYNCTHING_FAILED
} syncthing_status_t;

bool syncthing_enabled(void);
bool syncthing_via_tailnet(void);
bool syncthing_set_enabled(bool on);
bool syncthing_set_via_tailnet(bool on);
syncthing_status_t syncthing_status(void);
void syncthing_poll(void);
bool syncthing_release_card(void);
void syncthing_shutdown(void);

#endif
