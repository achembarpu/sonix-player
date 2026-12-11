#ifndef SUBSONICPLAY_H
#define SUBSONICPLAY_H

#include "subsonic.h"
#include "src/system/library/metadata.h"

void subsonic_play_init(void);
bool subsonic_play_list(const subsonic_list_t *list, int selected);
bool subsonic_play_owns(const char *path);
void subsonic_play_metadata(const char *path, song_metadata_t *metadata);
bool subsonic_play_identity(const char *path, char id[SUBSONIC_ID_SIZE], char account[65], int *duration);

// Called at the normal playback entry points. A different request or Stop
// invalidates the worker result before it can start a superseded track.
bool subsonic_play_prepare(const char *path, double position);
void subsonic_play_cancel_except(const char *path);
bool subsonic_play_waiting(void);
bool subsonic_play_failed(const char *path);
void subsonic_play_decode_failed(const char *path);
bool subsonic_play_network_wanted(void);
void subsonic_play_card_ready(const char *root);

#endif
