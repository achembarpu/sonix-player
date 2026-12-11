#include "subsonic.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "src/system/core/json.h"
#include "src/system/core/lang.h"
#include "src/system/core/md5.h"
#include "src/system/core/sha256.h"

#define TIMEOUT_SECS 6
#define RESPONSE_LIMIT (1024 * 1024)

static bool ascii_alnum(unsigned char c) {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

void subsonic_clear(void *data, size_t size) {
	volatile unsigned char *p = data;
	while (size--) {
		*p++ = 0;
	}
}

bool subsonic_profile_create(subsonic_profile_t *out, const char *server, const char *user, const char *password) {
	memset(out, 0, sizeof(*out));
	while (*server == ' ' || *server == '\t') {
		server++;
	}
	size_t len = strlen(server);
	while (len && (server[len - 1] == ' ' || server[len - 1] == '\t')) {
		len--;
	}
	const size_t scheme_len = sizeof("https://") - 1;
	const bool has_scheme = strncasecmp(server, "https://", scheme_len) == 0;
	if (len <= (has_scheme ? scheme_len : 0) || len + (has_scheme ? 0 : scheme_len) >= sizeof(out->server) || !*user ||
		strlen(user) >= sizeof(out->user) || isspace((unsigned char)*user) ||
		isspace((unsigned char)user[strlen(user) - 1]) || strpbrk(user, "\r\n") || !*password ||
		strlen(password) >= sizeof(out->password)) {
		return false;
	}
	const char *host = server + (has_scheme ? scheme_len : 0);
	const char *end = server + len;
	const char *p = host;
	bool dns_name = false;
	while (p < end && (ascii_alnum(*p) || *p == '-' || *p == '.')) {
		dns_name |= (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z');
		p++;
	}
	if (!dns_name || p - host >= 254 || !ascii_alnum(*host) || !ascii_alnum(p[-1])) {
		return false;
	}
	const char *host_end = p;
	if (p < end && *p == ':') {
		unsigned port = 0;
		const char *digits = ++p;
		while (p < end && *p >= '0' && *p <= '9' && port <= 65535) {
			port = port * 10 + (unsigned)(*p++ - '0');
		}
		if (p == digits || port == 0 || port > 65535) {
			return false;
		}
	}
	if (p < end && *p != '/') {
		return false;
	}
	for (; p < end; p++) {
		if (!ascii_alnum(*p) && !strchr("/-._~", *p)) {
			return false;
		}
	}
	while (end > host_end && end[-1] == '/') {
		end--;
	}
	snprintf(out->server, sizeof(out->server), "https://%.*s", (int)(end - host), host);
	for (size_t i = scheme_len; i < scheme_len + (size_t)(host_end - host); i++) {
		out->server[i] = (char)tolower((unsigned char)out->server[i]);
	}
	snprintf(out->user, sizeof(out->user), "%s", user);
	snprintf(out->password, sizeof(out->password), "%s", password);

	sha256_ctx hash;
	sha256_init(&hash);
	sha256_update(&hash, out->server, strlen(out->server) + 1);
	sha256_update(&hash, out->user, strlen(out->user));
	sha256_final_hex(&hash, out->account);
	return true;
}

static void error_text(subsonic_error_t *error, const char *message) {
	snprintf(error->text, sizeof(error->text), "%s", message);
}

static bool form_auth(const subsonic_profile_t *profile, char *out, size_t size, subsonic_error_t *error) {
	unsigned char random[16];
	FILE *f = fopen("/dev/urandom", "rb");
	bool ok = f && fread(random, 1, sizeof(random), f) == sizeof(random);
	if (f) {
		fclose(f);
	}
	if (!ok) {
		error_text(error, tr("subsonic_random_failed"));
		return false;
	}
	char salt[33], token[MD5_HEX_LEN], secret[sizeof(profile->password) + sizeof(salt)];
	char user[sizeof(profile->user) * 3 + 4];
	for (size_t i = 0; i < sizeof(random); i++) {
		snprintf(salt + i * 2, 3, "%02x", (unsigned)random[i]);
	}
	snprintf(secret, sizeof(secret), "%s%s", profile->password, salt);
	md5_hex(secret, strlen(secret), token);
	subsonic_clear(secret, sizeof(secret));
	http_url_encode(profile->user, user, sizeof(user));
	int n = snprintf(out, size, "v=1.16.1&c=Sonix&f=json&u=%s&s=%s&t=%s", user, salt, token);
	subsonic_clear(token, sizeof(token));
	return n >= 0 && (size_t)n < size;
}

static void transport_error(subsonic_error_t *error) {
	const char *why = http_last_error();
	if (error->status >= 300 && error->status < 400) {
		error_text(error, tr("subsonic_redirect"));
	} else if (why) {
		error_text(error, why);
	} else if (error->status > 0) {
		snprintf(error->text, sizeof(error->text), tr("http_server_answered"), error->status);
	} else {
		error_text(error, tr("subsonic_unreachable"));
	}
}

static void api_error(subsonic_error_t *error) {
	switch (error->code) {
	case 40:
	case 41:
		error_text(error, tr("subsonic_auth_failed"));
		break;
	case 50:
		error_text(error, tr("subsonic_forbidden"));
		break;
	case 70:
		error_text(error, tr("subsonic_missing"));
		break;
	default:
		snprintf(error->text, sizeof(error->text), tr("subsonic_server_error"), error->code);
		break;
	}
}

static bool response_status_is(const json_doc_t *doc, int root, const char *status) {
	char actual[sizeof("failed")];
	return json_str_exact(doc, json_get_unique(doc, root, "status"), actual, sizeof(actual)) &&
		strcmp(actual, status) == 0;
}

static bool response_failed(const json_doc_t *doc, int root, subsonic_error_t *error) {
	if (!response_status_is(doc, root, "failed")) {
		return false;
	}
	int value = json_get_unique(doc, json_get_unique(doc, root, "error"), "code");
	if (value >= 0 && doc->toks[value].type == JSON_NUMBER) {
		const json_tok_t *token = &doc->toks[value];
		const char *digits = doc->text + token->start;
		if (strspn(digits, "0123456789") == (size_t)(token->end - token->start)) {
			long long code = json_llong(doc, value, -1);
			if (code >= 0 && code <= INT_MAX) {
				error->code = (int)code;
				api_error(error);
				return true;
			}
		}
	}
	error_text(error, tr("subsonic_bad_response"));
	return true;
}

static int request(const subsonic_profile_t *profile, const char *method, const char *params,
				   http_req_t options, json_doc_t *doc, char **body, subsonic_error_t *error) {
	*error = (subsonic_error_t){.code = -1};
	char url[sizeof(profile->server) + 48], form[2200];
	if (!form_auth(profile, form, sizeof(form), error)) {
		return -1;
	}
	size_t used = strlen(form);
	if (params && strlen(params) >= sizeof(form) - used) {
		subsonic_clear(form, sizeof(form));
		error_text(error, tr("subsonic_bad_response"));
		return -1;
	}
	if (params) {
		strcpy(form + used, params);
	}
	snprintf(url, sizeof(url), "%s/rest/%s.view", profile->server, method);
	options.method = "POST";
	options.body = form;
	options.direct_https = true;
	size_t len = 0;
	bool ok = http_request(url, &options, body, &len, RESPONSE_LIMIT, TIMEOUT_SECS, &error->status);
	subsonic_clear(form, sizeof(form));
	if (!ok) {
		if (error->status == 200) {
			error_text(error, tr("subsonic_bad_response"));
		} else {
			transport_error(error);
		}
		return -1;
	}
	if (strlen(*body) == len && json_parse(*body, doc)) {
		int root = json_get_unique(doc, json_root(doc), "subsonic-response");
		if (response_status_is(doc, root, "ok")) {
			return root;
		}
		if (response_failed(doc, root, error)) {
			return -1;
		}
	}
	error_text(error, tr("subsonic_bad_response"));
	return -1;
}

static bool simple_request(const subsonic_profile_t *profile, const char *method, const char *params,
						   http_req_t options, subsonic_error_t *error) {
	json_doc_t doc = {0};
	char *body = NULL;
	int root = request(profile, method, params, options, &doc, &body, error);
	json_free(&doc);
	free(body);
	return root >= 0;
}

bool subsonic_ping(const subsonic_profile_t *profile, subsonic_error_t *error,
				   http_watch_fd_fn watch, void *context) {
	http_req_t options = {.watch_fd = watch, .watch_context = context};
	return simple_request(profile, "ping", NULL, options, error);
}

bool subsonic_scrobble(const subsonic_profile_t *profile, const char *id, long long started_ms,
					   bool (*before_body)(void *), void *user, subsonic_error_t *error) {
	char encoded[SUBSONIC_ID_SIZE * 3 + 4], params[sizeof(encoded) + 64];
	http_url_encode(id, encoded, sizeof(encoded));
	snprintf(params, sizeof(params), "&id=%s&time=%lld&submission=true", encoded, started_ms);
	http_req_t options = {.before_body = before_body, .before_body_user = user};
	return simple_request(profile, "scrobble", params, options, error);
}

static bool parse_list(const json_doc_t *doc, int root, const char *container, const char *field, int cap, bool tracks,
					   bool album_page, subsonic_list_t *list) {
	int parent = json_get(doc, root, container);
	if (parent < 0 || doc->toks[parent].type != JSON_OBJECT) {
		return false;
	}
	int items = json_get(doc, parent, field);
	if (items < 0) {
		return true; // optional repeated field in an otherwise valid empty container
	}
	if (doc->toks[items].type != JSON_ARRAY) {
		return false;
	}
	int count = json_len(doc, items);
	list->more = album_page ? count >= cap : count > cap;
	if (count <= 0) {
		return true;
	}
	if (count > cap) {
		count = cap;
	}
	list->items = calloc((size_t)count, sizeof(*list->items));
	if (!list->items) {
		return false;
	}

	for (int obj = items + 1; obj < doc->count && doc->toks[obj].start < doc->toks[items].end && list->count < count;
		 obj++) {
		if (doc->toks[obj].parent != items || doc->toks[obj].type != JSON_OBJECT) {
			continue;
		}
		subsonic_item_t *item = &list->items[list->count];
		int id = json_get(doc, obj, "id");
		if (!json_str_exact(doc, id, item->id, sizeof(item->id)) || !item->id[0]) {
			continue;
		}
		json_obj_str(doc, obj, tracks ? "title" : "name", item->title, sizeof(item->title));
		if (!item->title[0]) {
			json_obj_str(doc, obj, "title", item->title, sizeof(item->title));
		}
		json_obj_str(doc, obj, "artist", item->artist, sizeof(item->artist));
		if (tracks) {
			json_obj_str(doc, obj, "album", item->album, sizeof(item->album));
			json_obj_str(doc, obj, "suffix", item->suffix, sizeof(item->suffix));
			item->duration = (int)json_obj_long(doc, obj, "duration", 0);
		}
		list->count++;
	}
	return count == 0 || list->count > 0;
}

bool subsonic_list(const subsonic_profile_t *profile, subsonic_list_kind_t kind, const char *id, int offset,
				   subsonic_list_t *list, subsonic_error_t *error, http_watch_fd_fn watch, void *context) {
	static const struct {
		const char *method, *container, *field;
	} endpoints[] = {
		[SUBSONIC_ALBUMS] = {"getAlbumList2", "albumList2", "album"},
		[SUBSONIC_PLAYLISTS] = {"getPlaylists", "playlists", "playlist"},
		[SUBSONIC_ALBUM_TRACKS] = {"getAlbum", "album", "song"},
		[SUBSONIC_PLAYLIST_TRACKS] = {"getPlaylist", "playlist", "entry"},
	};
	*list = (subsonic_list_t){0};
	char encoded[SUBSONIC_ID_SIZE * 3 + 4], params[sizeof(encoded) + 8] = "";
	if (kind == SUBSONIC_ALBUMS) {
		snprintf(params, sizeof(params), "&type=alphabeticalByArtist&size=%d&offset=%d", SUBSONIC_ALBUM_PAGE, offset);
	} else if (id) {
		http_url_encode(id, encoded, sizeof(encoded));
		snprintf(params, sizeof(params), "&id=%s", encoded);
	}
	json_doc_t doc = {0};
	char *body = NULL;
	http_req_t options = {.watch_fd = watch, .watch_context = context};
	int root = request(profile, endpoints[kind].method, params, options, &doc, &body, error);
	bool ok = false;
	if (root >= 0) {
		bool album_page = kind == SUBSONIC_ALBUMS;
		ok = parse_list(&doc, root, endpoints[kind].container, endpoints[kind].field,
						album_page ? SUBSONIC_ALBUM_PAGE : SUBSONIC_LIST_LIMIT, kind >= SUBSONIC_ALBUM_TRACKS,
						album_page, list);
		if (!ok) {
			free(list->items);
			*list = (subsonic_list_t){0};
			error_text(error, tr("subsonic_bad_response"));
		}
	}
	json_free(&doc);
	free(body);
	return ok;
}

const char *subsonic_extension(const subsonic_item_t *item) {
	static const char *const supported[] = {
		"flac", "mp3",	"m4a", "m4b", "aac", "mp4",	 "ogg", "opus",
		"wav",	"aiff", "aif", "ape", "wv",	 "alac", "dsf", "dff",
	};
	if (strcasecmp(item->suffix, "oga") == 0) {
		return "ogg";
	}
	for (size_t i = 0; i < sizeof(supported) / sizeof(*supported); i++) {
		if (strcasecmp(item->suffix, supported[i]) == 0) {
			return supported[i];
		}
	}
	return NULL;
}

static bool mime_is(const char *header, const char *type) {
	size_t length = strcspn(header, ";");
	while (length && (header[length - 1] == ' ' || header[length - 1] == '\t')) {
		length--;
	}
	return length == strlen(type) && strncasecmp(header, type, length) == 0;
}

static void stream_error_body(http_stream_t *stream, subsonic_error_t *error) {
	error_text(error, tr("subsonic_bad_audio"));
	char body[2048];
	if (!mime_is(stream->content_type, "application/json") ||
		stream->content_length >= (long)sizeof(body)) {
		return;
	}
	int used = 0;
	while (used < stream->content_length) {
		int n = http_stream_read(stream, body + used, (int)stream->content_length - used);
		if (n <= 0) {
			return;
		}
		used += n;
	}
	body[used] = '\0';
	json_doc_t doc = {0};
	if (strlen(body) == (size_t)used && json_parse(body, &doc)) {
		response_failed(&doc, json_get_unique(&doc, json_root(&doc), "subsonic-response"), error);
		json_free(&doc);
	}
}

static bool open_stream(const subsonic_profile_t *profile, const char *id, http_stream_t *stream,
						subsonic_error_t *error, http_watch_fd_fn watch, void *context,
						const http_file_range_t *range) {
	*error = (subsonic_error_t){.code = -1};
	char url[sizeof(profile->server) + 48], form[2200];
	char encoded[SUBSONIC_ID_SIZE * 3 + 4];
	if (!form_auth(profile, form, sizeof(form), error)) {
		return false;
	}
	http_url_encode(id, encoded, sizeof(encoded));
	size_t used = strlen(form);
	snprintf(form + used, sizeof(form) - used, "&id=%s&format=raw", encoded);
	snprintf(url, sizeof(url), "%s/rest/stream.view", profile->server);
	bool ok = http_stream_post_file(stream, url, form, range ? 2 : TIMEOUT_SECS, &error->status, watch, context, range);
	subsonic_clear(form, sizeof(form));
	if (!ok) {
		if (range) {
			return false;
		}
		if (error->status == 404) {
			error_text(error, tr("subsonic_missing"));
		} else if (error->status == 200) {
			error_text(error, tr("subsonic_bad_audio"));
		} else {
			transport_error(error);
		}
		return false;
	}
	if (strncasecmp(stream->content_type, "audio/", 6) != 0 &&
		!mime_is(stream->content_type, "application/ogg") &&
		!mime_is(stream->content_type, "application/octet-stream")) {
		stream_error_body(stream, error);
		http_stream_close(stream);
		return false;
	}
	return true;
}

bool subsonic_stream(const subsonic_profile_t *profile, const char *id, http_stream_t *stream,
					subsonic_error_t *error, http_watch_fd_fn watch, void *context) {
	return open_stream(profile, id, stream, error, watch, context, NULL);
}

bool subsonic_stream_range(const subsonic_profile_t *profile, const char *id, http_stream_t *stream,
						   http_watch_fd_fn watch, void *context, const http_file_range_t *range) {
	subsonic_error_t error;
	return open_stream(profile, id, stream, &error, watch, context, range);
}
