#include "thumbcache.h"

#include <stdint.h>
#include <string.h>

// The table is private, but the four columns in the view are the on-wire
// contract. A negative hit carries the same epoch in h as older databases.
#define THUMBS_VIEW "CREATE VIEW thumbs AS SELECT k.key, coalesce(p.w,0) AS w,"                       \
                    " coalesce(p.h,k.empty_epoch) AS h, p.pixels"                                    \
                    " FROM thumb_keys k LEFT JOIN thumb_pixels p ON p.id=k.picture"
#define THUMBS_LEGACY_VIEW THUMBS_VIEW " UNION ALL SELECT key,w,h,pixels FROM thumb_legacy"

static bool sql(sqlite3 *db, const char *statement) {
	return sqlite3_exec(db, statement, NULL, NULL, NULL) == SQLITE_OK;
}

static bool table_exists(sqlite3 *db, const char *name) {
	sqlite3_stmt *stmt = NULL;
	bool exists = false;
	if (sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1", -1, &stmt, NULL) ==
		SQLITE_OK) {
		sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
		exists = sqlite3_step(stmt) == SQLITE_ROW;
	}
	sqlite3_finalize(stmt);
	return exists;
}

static bool end_update(sqlite3 *db, bool ok) {
	if (ok && sql(db, "RELEASE thumb_update")) {
		return true;
	}
	sql(db, "ROLLBACK TO thumb_update; RELEASE thumb_update");
	return false;
}

bool thumbcache_prepare(sqlite3 *db) {
	if (table_exists(db, "thumb_keys")) {
		return true;
	}
	bool legacy = table_exists(db, "thumbs");
	// This is effective on a fresh cache. Existing files without pointer maps
	// can reuse freed pages without a large VACUUM during startup.
	if (!legacy && !sql(db, "PRAGMA auto_vacuum=INCREMENTAL")) {
		return false;
	}
	if (!sql(db, "SAVEPOINT thumb_update")) {
		return false;
	}
	bool ok = (!legacy || sql(db, "ALTER TABLE thumbs RENAME TO thumb_legacy")) &&
			  sql(db, "CREATE TABLE thumb_pixels("
					  "id INTEGER PRIMARY KEY, hash INTEGER NOT NULL,"
					  "w INTEGER NOT NULL, h INTEGER NOT NULL, pixels BLOB NOT NULL);"
					  "CREATE INDEX thumb_pixel_hash ON thumb_pixels(hash,w,h);"
					  "CREATE TABLE thumb_keys("
					  "key TEXT PRIMARY KEY, picture INTEGER, empty_epoch INTEGER NOT NULL);"
					  "CREATE INDEX thumb_picture_links ON thumb_keys(picture);") &&
			  sql(db, legacy ? THUMBS_LEGACY_VIEW : THUMBS_VIEW);
	return end_update(db, ok);
}

static uint64_t pixel_hash(const void *pixels, size_t bytes) {
	const uint8_t *p = pixels;
	uint64_t hash = UINT64_C(14695981039346656037);
	for (size_t i = 0; i < bytes; i++) {
		hash ^= p[i];
		hash *= UINT64_C(1099511628211);
	}
	return hash;
}

static void bind_pixels(sqlite3_stmt *stmt, sqlite3_int64 hash, int w, int h, const void *pixels, int size) {
	sqlite3_bind_int64(stmt, 1, hash);
	sqlite3_bind_int(stmt, 2, w);
	sqlite3_bind_int(stmt, 3, h);
	sqlite3_bind_blob(stmt, 4, pixels, size, SQLITE_STATIC);
}

// The index locates candidates. Comparing the complete BLOB as well keeps a
// hash collision from substituting a different cover.
static sqlite3_int64 picture_id(sqlite3 *db, int w, int h, const void *pixels, int size) {
	sqlite3_stmt *stmt = NULL;
	sqlite3_int64 id = 0;
	sqlite3_int64 hash = (sqlite3_int64)pixel_hash(pixels, (size_t)size);
	if (sqlite3_prepare_v2(db, "SELECT id FROM thumb_pixels WHERE hash=?1 AND w=?2 AND h=?3 AND pixels=?4", -1,
						   &stmt, NULL) == SQLITE_OK) {
		bind_pixels(stmt, hash, w, h, pixels, size);
		if (sqlite3_step(stmt) == SQLITE_ROW) {
			id = sqlite3_column_int64(stmt, 0);
		}
	}
	sqlite3_finalize(stmt);
	if (id) {
		return id;
	}
	if (sqlite3_prepare_v2(db, "INSERT INTO thumb_pixels(hash,w,h,pixels) VALUES(?1,?2,?3,?4)", -1, &stmt, NULL) ==
		SQLITE_OK) {
		bind_pixels(stmt, hash, w, h, pixels, size);
		if (sqlite3_step(stmt) == SQLITE_DONE) {
			id = sqlite3_last_insert_rowid(db);
		}
	}
	sqlite3_finalize(stmt);
	return id;
}

static bool store_entry(sqlite3 *db, const char *key, int w, int h, const void *pixels) {
	sqlite3_int64 id = w ? picture_id(db, w, h, pixels, w * h * 2) : 0;
	if (w && !id) {
		return false;
	}
	sqlite3_stmt *stmt = NULL;
	bool ok = false;
	if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO thumb_keys(key,picture,empty_epoch) VALUES(?1,?2,?3)", -1,
						   &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
		if (id) {
			sqlite3_bind_int64(stmt, 2, id);
		} else {
			sqlite3_bind_null(stmt, 2);
		}
		sqlite3_bind_int(stmt, 3, id ? 0 : h);
		ok = sqlite3_step(stmt) == SQLITE_DONE;
	}
	sqlite3_finalize(stmt);
	return ok;
}

static bool remove_legacy(sqlite3 *db, const char *key) {
	sqlite3_stmt *stmt = NULL;
	bool ok = false;
	if (sqlite3_prepare_v2(db, "DELETE FROM thumb_legacy WHERE key=?1", -1, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
		ok = sqlite3_step(stmt) == SQLITE_DONE;
	}
	sqlite3_finalize(stmt);
	return ok;
}

bool thumbcache_store(sqlite3 *db, const char *key, int w, int h, const void *pixels) {
	if ((w && (!pixels || w < 1 || h < 1 || w > 216 || h > 216)) || !sql(db, "SAVEPOINT thumb_update")) {
		return false;
	}
	bool ok = store_entry(db, key, w, h, pixels) &&
			  (!table_exists(db, "thumb_legacy") || remove_legacy(db, key));
	return end_update(db, ok);
}

bool thumbcache_alias(sqlite3 *db, const char *key, const char *picture_key) {
	if (!sql(db, "SAVEPOINT thumb_update")) {
		return false;
	}
	sqlite3_stmt *stmt = NULL;
	bool ok = false;
	if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO thumb_keys(key,picture,empty_epoch)"
							  " SELECT ?1,picture,0 FROM thumb_keys WHERE key=?2 AND picture IS NOT NULL",
						  -1, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
		sqlite3_bind_text(stmt, 2, picture_key, -1, SQLITE_STATIC);
		ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) == 1;
	}
	sqlite3_finalize(stmt);
	return end_update(db, ok && (!table_exists(db, "thumb_legacy") || remove_legacy(db, key)));
}

// A small batch on the artwork worker keeps old hits warm throughout the
// upgrade. Only one legacy BLOB is needed at a time; it stays owned by SQLite
// until the statement is finalized.
static bool migrate_row(sqlite3 *db, bool *finished) {
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(db, "SELECT rowid,key,w,h,pixels FROM thumb_legacy ORDER BY rowid LIMIT 1", -1, &stmt, NULL) !=
		SQLITE_OK) {
		return false;
	}
	int rc = sqlite3_step(stmt);
	*finished = rc == SQLITE_DONE;
	if (*finished) {
		sqlite3_finalize(stmt);
		return sql(db, "DROP VIEW thumbs; DROP TABLE thumb_legacy;" THUMBS_VIEW);
	}
	if (rc != SQLITE_ROW) {
		sqlite3_finalize(stmt);
		return false;
	}
	sqlite3_int64 rowid = sqlite3_column_int64(stmt, 0);
	const char *key = (const char *)sqlite3_column_text(stmt, 1);
	int w = sqlite3_column_int(stmt, 2), h = sqlite3_column_int(stmt, 3);
	const void *pixels = sqlite3_column_blob(stmt, 4);
	int bytes = sqlite3_column_bytes(stmt, 4);
	// Invalid pixels were already a miss to the reader. Discard them
	// instead of creating a durable cached "no artwork" response.
	bool valid = key && (w == 0 || (w > 0 && h > 0 && w <= 216 && h <= 216 && pixels && bytes == w * h * 2));
	bool ok = !valid || store_entry(db, key, w, h, pixels);
	sqlite3_finalize(stmt);
	if (!ok || sqlite3_prepare_v2(db, "DELETE FROM thumb_legacy WHERE rowid=?1", -1, &stmt, NULL) != SQLITE_OK) {
		return false;
	}
	sqlite3_bind_int64(stmt, 1, rowid);
	ok = sqlite3_step(stmt) == SQLITE_DONE;
	sqlite3_finalize(stmt);
	return ok;
}

static sqlite3_int64 pragma_value(sqlite3 *db, const char *query) {
	sqlite3_stmt *stmt = NULL;
	sqlite3_int64 value = 0;
	if (sqlite3_prepare_v2(db, query, -1, &stmt, NULL) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW) {
		value = sqlite3_column_int64(stmt, 0);
	}
	sqlite3_finalize(stmt);
	return value;
}

void thumbcache_maintain(sqlite3 *db, size_t byte_budget) {
	if (table_exists(db, "thumb_legacy")) {
		if (!sql(db, "SAVEPOINT thumb_update")) {
			return;
		}
		bool ok = true, finished = false;
		for (int i = 0; i < 8 && ok && !finished; i++) {
			ok = migrate_row(db, &finished);
		}
		if (!end_update(db, ok) || !finished) {
			// Old rows can still dominate the page count. Wait until they
			// are converted before evicting newly migrated thumbnails.
			return;
		}
	}
	sqlite3_int64 page_size = pragma_value(db, "PRAGMA page_size");
	sqlite3_int64 pages = pragma_value(db, "PRAGMA page_count");
	sqlite3_int64 free_pages = pragma_value(db, "PRAGMA freelist_count");
	if (page_size > 0 && pages - free_pages > (sqlite3_int64)(byte_budget / (size_t)page_size) &&
		sql(db, "SAVEPOINT thumb_update")) {
		// Insertion order stands in for recency so reads never write to the
		// card. Evict old generated art with its aliases and some old misses.
		bool ok = sql(db, "DELETE FROM thumb_keys WHERE picture IN (SELECT id FROM thumb_pixels ORDER BY id LIMIT 32);"
						  "DELETE FROM thumb_pixels WHERE id IN (SELECT id FROM thumb_pixels ORDER BY id LIMIT 32);"
						  "DELETE FROM thumb_keys WHERE rowid IN"
						  " (SELECT rowid FROM thumb_keys WHERE picture IS NULL ORDER BY rowid LIMIT 256)");
		end_update(db, ok);
	}
	if (free_pages >= 64) {
		sql(db, "PRAGMA incremental_vacuum(64)");
	}
}
