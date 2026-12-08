#include <assert.h>
#include "src/system/library/library.c"

static const library_list_t kinds[] = {LIBRARY_LIST_TRACKS, LIBRARY_LIST_ALBUMS, LIBRARY_LIST_ARTISTS};
static atomic_bool entered, cancel;
static unsigned progress_calls;
static library_index_t *canceled[3];

static bool cancel_search(void *context) {
	(void)context;
	if (++progress_calls == 8) {
		// By now SQLite has begun stepping the statement. Hold it here until
		// the test has confirmed that the main database lock is available.
		atomic_store(&entered, true);
		const struct timespec delay = {.tv_nsec = 1000000};
		while (!atomic_load(&cancel)) {
			nanosleep(&delay, NULL);
		}
	}
	return atomic_load(&cancel);
}

static void *run_search(void *context) {
	(void)context;
	assert(library_search_indexes("Studio", kinds, canceled, 3, cancel_search, NULL) == LIBRARY_SEARCH_RETRY);
	return NULL;
}

static void check_query(const char *query, int tracks, int albums, int artists) {
	int counts[] = {tracks, albums, artists};
	library_index_t *hits[3] = {0};
	assert(library_search_indexes(query, kinds, hits, 3, NULL, NULL) == LIBRARY_SEARCH_OK);
	for (size_t i = 0; i < 3; i++) {
		library_index_t *expected = library_index_open(kinds[i], LIBRARY_FILTER_SEARCH, query, LIBRARY_ORDER_DEFAULT, false);
		assert(hits[i] && expected && hits[i]->count == counts[i] && hits[i]->count == expected->count);
		assert(hits[i]->count == 0 || !memcmp(hits[i]->rows->ids, expected->rows->ids, (size_t)hits[i]->count * sizeof(hits[i]->rows->ids[0])));
		assert(!memcmp(hits[i]->buckets, expected->buckets, sizeof(hits[i]->buckets)));
		library_index_close(expected);
		library_index_t *copy = library_index_clone(hits[i]);
		assert(copy && copy->rows == hits[i]->rows && copy->count == hits[i]->count);
		int32_t first = copy->count ? copy->rows->ids[0] : -1;
		library_index_close(hits[i]);
		assert(!copy->count || copy->rows->ids[0] == first);
		library_index_close(copy);
	}
}

int main(int argc, char **argv) {
	assert(argc == 2 && sqlite3_open(argv[1], &db) == SQLITE_OK);
	assert(sqlite3_create_collation(db, "listorder", SQLITE_UTF8, NULL, library_collate_listorder) == SQLITE_OK);
	assert(sqlite3_create_function(db, "folded_contains", 2, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL, folded_contains_sql, NULL, NULL) == SQLITE_OK);
	assert(sqlite3_create_function(db, "sortkey", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL, sortkey_sql, NULL, NULL) == SQLITE_OK);
	sortkeys_ready = true;
	assert(exec("CREATE TABLE MEDIA_TABLE(name TEXT, sortkey TEXT);"
				"CREATE TABLE ALBUM_GROUP_TABLE(album TEXT, sortkey TEXT);"
				"CREATE TABLE ARTIST_TABLE(artist TEXT, sortkey TEXT);"
				"WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<160000),"
				" titles(name) AS (SELECT CASE WHEN i % 10 = 0 THEN 'Björk' WHEN i % 10 = 1 THEN '100%_Live'"
				" ELSE printf('Studio %d', 160001 - i) END FROM n)"
				" INSERT INTO MEDIA_TABLE SELECT name, sortkey(name) FROM titles;"
				"INSERT INTO ALBUM_GROUP_TABLE VALUES('Björk', sortkey('Björk'));"
				"INSERT INTO ARTIST_TABLE VALUES('Björk', sortkey('Björk'));"
				"INSERT INTO ARTIST_TABLE VALUES('Кино', sortkey('Кино'));"
				"INSERT INTO ARTIST_TABLE VALUES('音楽', sortkey('音楽'));"));
	check_query("BJoRK", 16000, 1, 1);
	check_query("%_", 16000, 0, 0);
	check_query("Studio", 128000, 0, 0);
	check_query("absent", 0, 0, 0);
	check_query("кино", 0, 0, 1);
	check_query("楽", 0, 0, 1);
	check_query("_", 16000, 0, 0);

	pthread_t worker;
	assert(pthread_create(&worker, NULL, run_search, NULL) == 0);
	struct timespec delay = {.tv_nsec = 1000000};
	for (int i = 0; i < 1000 && !atomic_load(&entered); i++) {
		nanosleep(&delay, NULL);
	}
	assert(atomic_load(&entered));
	assert(pthread_mutex_trylock(&db_lock) == 0);
	atomic_store(&cancel, true);
	drain_search_reader();
	pthread_mutex_unlock(&db_lock);
	pthread_join(worker, NULL);
	for (size_t i = 0; i < 3; i++) {
		assert(!canceled[i]);
	}
	check_query("BJoRK", 16000, 1, 1);
	assert(sqlite3_close(db) == SQLITE_OK);
}
