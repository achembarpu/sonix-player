#ifndef SUBSONICSESSION_H
#define SUBSONICSESSION_H

#include "subsonic.h"

// Sonix keeps the password only for this process. The outbox survives it.
#define SUBSONIC_OUTBOX_SUFFIX ".subsonic-listens"

void subsonic_session_init(const char *settings_path);
bool subsonic_session_set(const subsonic_profile_t *profile, bool remember);
bool subsonic_session_can_remember(void);
bool subsonic_session_remembered(void);
bool subsonic_session_reset(void);
bool subsonic_session_get(subsonic_profile_t *profile);

bool subsonic_note_listen(const char *account, const char *id, long long started_ms);
void subsonic_listen_status(int *pending, int *unconfirmed);
bool subsonic_reporting_busy(void);

#endif
