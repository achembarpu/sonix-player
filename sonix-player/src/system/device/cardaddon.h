#ifndef CARDADDON_H
#define CARDADDON_H

#include <stdatomic.h>
#include <stdbool.h>

typedef enum { CARDADDON_TAILSCALE, CARDADDON_SYNCTHING } cardaddon_t;
typedef enum { CARDADDON_ERROR, CARDADDON_OK, CARDADDON_NO_SPACE } cardaddon_result_t;
typedef bool (*cardaddon_prepare_fn)(void *context);

bool cardaddon_supported(void);
bool cardaddon_available(cardaddon_t addon);
bool cardaddon_installed(cardaddon_t addon);
const char *cardaddon_executable(cardaddon_t addon);
// Before publishing a verified image, prepare can stop a running daemon.
cardaddon_result_t cardaddon_install(cardaddon_t addon, const atomic_bool *cancel,
									 cardaddon_prepare_fn prepare, void *context);

#endif
