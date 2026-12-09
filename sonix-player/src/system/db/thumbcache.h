#ifndef SONIX_THUMBCACHE_H
#define SONIX_THUMBCACHE_H

#include <stdbool.h>
#include <stddef.h>

#include "sqlite3.h"

// Keep the public thumbs(key,w,h,pixels) query readable by SonixLink and old
// clients downloading the SQLite file. Only generated thumbnails live here.
bool thumbcache_prepare(sqlite3 *db);
bool thumbcache_store(sqlite3 *db, const char *key, int width, int height, const void *pixels);
bool thumbcache_alias(sqlite3 *db, const char *key, const char *picture_key);
void thumbcache_maintain(sqlite3 *db, size_t byte_budget);

#endif
