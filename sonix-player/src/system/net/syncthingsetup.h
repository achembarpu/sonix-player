#ifndef SYNCTHINGSETUP_H
#define SYNCTHINGSETUP_H

#include <stdbool.h>
#include <stdatomic.h>

#include "src/system/device/cardaddon.h"

#ifndef SYNCTHING_HOME
#define SYNCTHING_HOME "/usr/data/sonix-syncthing"
#endif
#define SYNCTHING_BIN SYNCTHING_HOME "/syncthing"
#define SYNCTHING_XML SYNCTHING_HOME "/config.xml"
#define SYNCTHING_PACKAGE_DIR "Syncthing Setup"
#define SYNCTHING_MUSIC_DIR "Syncthing Music"
#define SYNCTHING_ID_SIZE 64

typedef struct {
	char id[SYNCTHING_ID_SIZE];
	char address[272];
	char folder[65];
} syncthing_peer_t;

bool syncthing_package_installed(void);
bool syncthing_package_available(void);
const char *syncthing_executable(void);
cardaddon_result_t syncthing_package_install(const atomic_bool *cancel, cardaddon_prepare_fn prepare);
bool syncthing_identity(char id[SYNCTHING_ID_SIZE], const atomic_bool *cancel);
bool syncthing_peer_validate(syncthing_peer_t *peer, bool *tailnet);
bool syncthing_peer_route_ready(const syncthing_peer_t *peer, bool tailnet);
bool syncthing_peer_read(syncthing_peer_t *peer);
bool syncthing_api_key(char key[49]);
bool syncthing_peer_import(syncthing_peer_t *peer);
bool syncthing_peer_write(const syncthing_peer_t *peer);

#endif
