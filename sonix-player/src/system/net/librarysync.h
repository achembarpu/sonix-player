#ifndef SONIX_LIBRARYSYNC_H
#define SONIX_LIBRARYSYNC_H

#include <stdbool.h>
#include <stddef.h>

#define LIBRARY_SYNC_SOURCE_SUFFIX ".aurral-source"

void library_sync_start(void);
void library_sync_import_source(void);
void library_sync_forget_source(void);
bool library_sync_address(char *out, size_t size);
bool library_sync_save_source(const char *address, const char *token);
bool library_sync_enabled(void);
void library_sync_set_enabled(bool enabled);
bool library_sync_playlists_only(void);
void library_sync_set_playlists_only(bool playlists_only);
const char *library_sync_status(void);
unsigned library_sync_received_kib(void);
unsigned library_sync_files(void);
bool library_sync_active(void);
void library_sync_cancel(void);

#endif
