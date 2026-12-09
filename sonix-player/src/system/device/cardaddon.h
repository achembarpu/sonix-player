#ifndef CARDADDON_H
#define CARDADDON_H

#include <stdatomic.h>
#include <stdbool.h>

typedef enum { CARDADDON_TAILSCALE, CARDADDON_SYNCTHING } cardaddon_t;

bool cardaddon_supported(void);
bool cardaddon_available(cardaddon_t addon);
bool cardaddon_installed(cardaddon_t addon);
const char *cardaddon_executable(cardaddon_t addon);
bool cardaddon_install(cardaddon_t addon, const atomic_bool *cancel);

#endif
