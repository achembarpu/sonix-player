#ifndef SUBSONIC_H
#define SUBSONIC_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/net/http.h"

#define SUBSONIC_ID_SIZE 501
#define SUBSONIC_ALBUM_PAGE 30
#define SUBSONIC_LIST_LIMIT 512

typedef struct {
	char server[128];
	char user[128];
	char password[256];
	char account[65];
} subsonic_profile_t;

typedef struct {
	char id[SUBSONIC_ID_SIZE];
	char title[160];
	char artist[128];
	char album[128];
	char suffix[8];
	int duration;
} subsonic_item_t;

typedef enum {
	SUBSONIC_ALBUMS,
	SUBSONIC_PLAYLISTS,
	SUBSONIC_ALBUM_TRACKS,
	SUBSONIC_PLAYLIST_TRACKS,
} subsonic_list_kind_t;

typedef struct {
	subsonic_item_t *items;
	int count;
	bool more;
} subsonic_list_t;

typedef struct {
	int status;
	int code;
	char text[192];
} subsonic_error_t;

bool subsonic_profile_create(subsonic_profile_t *out, const char *server, const char *user, const char *password);
void subsonic_clear(void *data, size_t size);
bool subsonic_ping(const subsonic_profile_t *profile, subsonic_error_t *error,
				   http_watch_fd_fn watch, void *context);
bool subsonic_list(const subsonic_profile_t *profile, subsonic_list_kind_t kind, const char *id, int offset,
				   subsonic_list_t *list, subsonic_error_t *error, http_watch_fd_fn watch, void *context);
bool subsonic_stream(const subsonic_profile_t *profile, const char *id, http_stream_t *stream,
					 subsonic_error_t *error, http_watch_fd_fn watch, void *context);
bool subsonic_stream_range(const subsonic_profile_t *profile, const char *id, http_stream_t *stream,
						   http_watch_fd_fn watch, void *context, const http_file_range_t *range);
bool subsonic_scrobble(const subsonic_profile_t *profile, const char *id, long long started_ms,
					   bool (*before_body)(void *), void *user, subsonic_error_t *error);
const char *subsonic_extension(const subsonic_item_t *item);

#endif
