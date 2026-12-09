#include "src/system/db/thumbcache.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define ALBUMS 160
#define TRACKS 12

static void exec(sqlite3 *db, const char *sql) {
	char *error = NULL;
	int rc = sqlite3_exec(db, sql, NULL, NULL, &error);
	if (rc != SQLITE_OK) {
		fprintf(stderr, "%s: %s\n", sql, error ? error : sqlite3_errmsg(db));
	}
	sqlite3_free(error);
	assert(rc == SQLITE_OK);
}

static long long value(sqlite3 *db, const char *sql) {
	sqlite3_stmt *stmt = NULL;
	assert(sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK);
	assert(sqlite3_step(stmt) == SQLITE_ROW);
	long long result = sqlite3_column_int64(stmt, 0);
	sqlite3_finalize(stmt);
	return result;
}

static sqlite3 *open_db(const char *path) {
	sqlite3 *db = NULL;
	assert(sqlite3_open(path, &db) == SQLITE_OK);
	return db;
}

static void picture(unsigned album, uint8_t *pixels, size_t count) {
	unsigned state = album + 1;
	for (size_t i = 0; i < count; i++) {
		state = state * 1664525u + 1013904223u;
		pixels[i] = (uint8_t)(state >> 24);
	}
}

static void fixture_key(char key[32], unsigned album, unsigned track) {
	snprintf(key, 32, "%08x%08x", album, track);
}

static void insert(sqlite3_stmt *stmt, const char *key, int dim, const void *pixels) {
	sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int(stmt, 2, dim);
	sqlite3_bind_int(stmt, 3, dim ? dim : 3);
	sqlite3_bind_blob(stmt, 4, pixels, dim * dim * 2, SQLITE_TRANSIENT);
	assert(sqlite3_step(stmt) == SQLITE_DONE);
	sqlite3_reset(stmt);
}

static void make_fixture(sqlite3 *db, bool legacy) {
	uint8_t pixels[216 * 216 * 2];
	sqlite3_stmt *stmt = NULL;
	if (legacy) {
		exec(db, "CREATE TABLE thumbs(key TEXT PRIMARY KEY,w INTEGER NOT NULL,h INTEGER NOT NULL,pixels BLOB)");
		assert(sqlite3_prepare_v2(db, "INSERT INTO thumbs VALUES(?1,?2,?3,?4)", -1, &stmt, NULL) == SQLITE_OK);
	} else {
		assert(thumbcache_prepare(db));
	}
	exec(db, "BEGIN");
	for (unsigned album = 0; album < ALBUMS; album++) {
		picture(album, pixels, sizeof(pixels));
		char key[32];
		char shared[32];
		snprintf(shared, sizeof(shared), "p%016x|44", album);
		if (legacy) {
			insert(stmt, shared, 44, pixels);
		} else {
			assert(thumbcache_store(db, shared, 44, 44, pixels));
		}
		for (unsigned track = 0; track < TRACKS + 1; track++) {
			int dim = track == TRACKS ? 216 : 44;
			fixture_key(key, album, track);
			if (legacy) {
				insert(stmt, key, dim, pixels);
			} else if (dim == 44) {
				assert(thumbcache_alias(db, key, shared));
			} else {
				assert(thumbcache_store(db, key, dim, dim, pixels));
			}
		}
	}
	sqlite3_finalize(stmt);
	exec(db, "COMMIT");
}

static double lookup_ms(sqlite3 *db, bool prepare_each) {
	struct timespec start, end;
	clock_gettime(CLOCK_MONOTONIC, &start);
	sqlite3_stmt *stmt = NULL;
	const char *query = "SELECT w,h,pixels FROM thumbs WHERE key=?1";
	for (unsigned i = 0; i < 8192; i++) {
		if (!stmt) {
			assert(sqlite3_prepare_v2(db, query, -1, &stmt, NULL) == SQLITE_OK);
		}
		char key[32];
		fixture_key(key, i * 31 % ALBUMS, i / 3 % TRACKS);
		sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
		assert(sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) == 44);
		assert(sqlite3_column_bytes(stmt, 2) == 44 * 44 * 2);
		assert(sqlite3_column_blob(stmt, 2));
		if (prepare_each) {
			sqlite3_finalize(stmt);
			stmt = NULL;
		} else {
			sqlite3_reset(stmt);
			sqlite3_clear_bindings(stmt);
		}
	}
	sqlite3_finalize(stmt);
	clock_gettime(CLOCK_MONOTONIC, &end);
	return (end.tv_sec - start.tv_sec) * 1000.0 + (end.tv_nsec - start.tv_nsec) / 1000000.0;
}

static long long bytes(const char *path) {
	struct stat st;
	assert(stat(path, &st) == 0);
	return (long long)st.st_size;
}

int main(int argc, char **argv) {
	assert(argc == 3);
	sqlite3 *legacy = open_db(argv[1]);
	sqlite3 *compact = open_db(argv[2]);
	make_fixture(legacy, true);
	make_fixture(compact, false);
	long long before = bytes(argv[1]), after = bytes(argv[2]);
	assert(after < before * 4 / 5);
	assert(value(compact, "SELECT count(*) FROM thumb_pixels") == ALBUMS * 2);
	assert(value(compact, "SELECT count(*) FROM thumbs") == ALBUMS * (TRACKS + 2));
	printf("fixture bytes: original=%lld deduplicated=%lld saved=%lld (%.1f%%)\n", before, after, before - after,
		   (before - after) * 100.0 / before);

	// The existing UI prepares per hit. The compact cache retains a
	// statement, as the SonixLink batch route does for both formats.
	for (int warm = 0; warm < 4; warm++) {
		double old_ui = lookup_ms(legacy, true), old_batch = lookup_ms(legacy, false);
		double new_batch = lookup_ms(compact, false);
		printf("8192 warm reads (ms): original UI=%.2f original batch=%.2f compact prepared=%.2f\n",
			   old_ui, old_batch, new_batch);
	}

	// Preserve the SQL contract of the entire downloadable database through
	// both a partially migrated view and a completed, reopened migration.
	exec(legacy, "INSERT INTO thumbs VALUES('negative',0,3,NULL);"
				 "INSERT INTO thumbs VALUES('garbled',44,44,x'0000');"
				 "CREATE TABLE books(title);INSERT INTO books VALUES('fixture book')");
	assert(thumbcache_prepare(legacy));
	assert(value(legacy, "SELECT count(*) FROM thumbs WHERE length(pixels)>0") == ALBUMS * (TRACKS + 2) + 1);
	thumbcache_maintain(legacy, 64u * 1024 * 1024);
	assert(value(legacy, "SELECT count(*) FROM thumb_legacy") > 0);
	assert(value(legacy, "SELECT count(*) FROM thumbs WHERE h=3 AND w=0 AND pixels IS NULL") == 1);
	// A regenerated entry takes precedence over its old copy throughout
	// migration and still answers through the original "thumbs" query.
	uint8_t replacement[44 * 44 * 2];
	memset(replacement, 0x7f, sizeof(replacement));
	assert(!thumbcache_alias(legacy, "0000009f00000001", "missing"));
	assert(value(legacy, "SELECT count(*) FROM thumbs WHERE key='0000009f00000001'") == 1);
	assert(thumbcache_store(legacy, "0000009f00000001", 44, 44, replacement));
	assert(value(legacy, "SELECT count(*) FROM thumbs WHERE key='0000009f00000001'") == 1);
	assert(value(legacy, "SELECT substr(hex(pixels),1,2)='7F' FROM thumbs WHERE key='0000009f00000001'") == 1);
	for (int i = 0; i < 400 && value(legacy, "SELECT count(*) FROM sqlite_master WHERE name='thumb_legacy'"); i++) {
		thumbcache_maintain(legacy, 64u * 1024 * 1024);
	}
	assert(value(legacy, "SELECT count(*) FROM sqlite_master WHERE name='thumb_legacy'") == 0);
	assert(value(legacy, "SELECT count(*) FROM thumbs WHERE key='garbled'") == 0);
	assert(value(legacy, "SELECT count(*) FROM books WHERE title='fixture book'") == 1);
	assert(value(legacy, "SELECT count(*) FROM thumbs WHERE key='negative' AND h=3 AND w=0 AND pixels IS NULL") == 1);
	assert(value(legacy, "PRAGMA freelist_count") > 0);
	printf("legacy migration: %lld reusable 4 KiB pages\n", value(legacy, "PRAGMA freelist_count"));
	sqlite3_close(legacy);

	assert(sqlite3_open_v2(argv[1], &legacy, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
	assert(value(legacy, "SELECT count(*) FROM thumbs") == ALBUMS * (TRACKS + 2) + 1);
	sqlite3_close(legacy);

	// The production threshold is larger. A small fixture budget exercises
	// eviction and proves it never leaves links to deleted BLOB rows.
	long long count = value(compact, "SELECT count(*) FROM thumbs");
	thumbcache_maintain(compact, 256 * 1024);
	assert(value(compact, "SELECT count(*) FROM thumbs") < count);
	assert(value(compact, "SELECT count(*) FROM thumb_keys WHERE picture IS NOT NULL AND "
						  "NOT EXISTS(SELECT 1 FROM thumb_pixels WHERE id=picture)") == 0);
	sqlite3_close(compact);
	puts("PASS thumbnail deduplication, legacy migration, SonixLink query compatibility and eviction");
	return 0;
}
