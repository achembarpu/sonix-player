#include "src/system/library/library.h"
#include "src/system/library/metadata.h"
#include "src/system/library/playlists.h"
#include "src/system/playback/playlist.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

bool library_track_names(const char *path, char *title, size_t title_size, char *artist, size_t artist_size) {
	(void)path;
	(void)title;
	(void)title_size;
	(void)artist;
	(void)artist_size;
	return false;
}

void metadata_read(const char *path, song_metadata_t *meta) {
	(void)path;
	*meta = (song_metadata_t){0};
}

bool playlist_is_playable_file(const char *path) {
	const char *extension = strrchr(path, '.');
	return extension && strcmp(extension, ".flac") == 0;
}

static bool check_filename(const char *name, void *count) {
	assert(strcmp(name, "Queue.m3u") == 0);
	(*(int *)count)++;
	return true;
}

int main(int argc, char **argv) {
	assert(argc == 2);
	playlists_init(argv[1]);
	int files = 0;
	assert(playlists_synced_for_each(check_filename, &files) == 1 && files == 1);
	char root[512];
	assert(playlists_synced_music_root(root, sizeof(root)));

	playlists_synced_tracks_t tracks;
	playlists_synced_load(root, "Queue.m3u", &tracks);
	assert(tracks.count == 3);
	assert(strcmp(strrchr(tracks.paths[0], '/'), "/Two.flac") == 0);
	assert(strcmp(tracks.titles[0], "Track two") == 0);
	assert(strcmp(strrchr(tracks.paths[1], '/'), "/One.flac") == 0);
	assert(strcmp(tracks.paths[0], tracks.paths[2]) == 0);
	assert(strcmp(tracks.titles[2], "Two again") == 0);
	playlists_synced_clear(&tracks);

	playlists_synced_load(root, "Linked.m3u", &tracks);
	assert(tracks.count == 0);
	playlists_synced_clear(&tracks);
	return 0;
}
