#include "packed_font.h"

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "src/system/image/miniz/miniz_tinfl.h"

// Matches pack_fonts.py. The magic also lets the packer reject older players.
static const char magic[] = "SONIXFONT1";
enum { PAGE_SIZE = 64 * 1024, CACHE_PAGES = 4, MAX_FONT_SIZE = 64 * 1024 * 1024 };

typedef struct {
	FT_StreamRec stream;
	FILE *file;
	uint32_t offsets[];
} packed_font_t;

typedef struct {
	packed_font_t *font;
	uint32_t page;
	uint64_t last_used;
	unsigned char data[PAGE_SIZE];
} font_page_t;

// Shared across faces and sizes, including the charging screen's FreeType instance.
// Only packed fonts touch these buffers. The decompressed cache is 256 KiB.
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;
static font_page_t cache[CACHE_PAGES];
static unsigned char compressed[PAGE_SIZE];
static uint64_t cache_clock;

static bool read_magic(FILE *file) {
	char header[sizeof(magic)] = {0};
	return fread(header, 1, sizeof(header) - 1, file) == sizeof(header) - 1 && strcmp(header, magic) == 0;
}

static bool read_u32(FILE *file, uint32_t *value) {
	unsigned char bytes[4];
	if (fread(bytes, 1, sizeof(bytes), file) != sizeof(bytes)) {
		return false;
	}
	*value = bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
	return true;
}

static uint32_t page_length(uint32_t size, uint32_t page) {
	uint32_t remaining = size - page * PAGE_SIZE;
	return remaining < PAGE_SIZE ? remaining : PAGE_SIZE;
}

static const unsigned char *get_page(packed_font_t *font, uint32_t page) {
	font_page_t *oldest = &cache[0];
	for (size_t i = 0; i < CACHE_PAGES; i++) {
		font_page_t *entry = &cache[i];
		if (entry->font == font && entry->page == page) {
			entry->last_used = ++cache_clock;
			return entry->data;
		}
		if (entry->last_used < oldest->last_used) {
			oldest = entry;
		}
	}

	uint32_t start = font->offsets[page];
	uint32_t stored = font->offsets[page + 1] - start;
	uint32_t length = page_length(font->stream.size, page);
	unsigned char *buffer = stored == length ? oldest->data : compressed;
	oldest->font = NULL;
	if (fseeko(font->file, start, SEEK_SET) != 0 || fread(buffer, 1, stored, font->file) != stored) {
		return NULL;
	}
	if (stored != length && tinfl_decompress_mem_to_mem(oldest->data, length, buffer, stored,
													 TINFL_FLAG_PARSE_ZLIB_HEADER) != length) {
		return NULL;
	}
	oldest->font = font;
	oldest->page = page;
	oldest->last_used = ++cache_clock;
	return oldest->data;
}

static unsigned long font_read(FT_Stream stream, unsigned long offset, unsigned char *out, unsigned long count) {
	if (offset > stream->size) {
		return count == 0 ? 1 : 0;
	}
	if (count > stream->size - offset) {
		count = stream->size - offset;
	}
	if (count == 0) {
		return 0;
	}
	packed_font_t *font = stream->descriptor.pointer;
	unsigned long done = 0;
	pthread_mutex_lock(&cache_lock);
	while (done < count) {
		const unsigned char *page = get_page(font, offset / PAGE_SIZE);
		if (!page) {
			break;
		}
		unsigned long within_page = offset % PAGE_SIZE;
		unsigned long length = PAGE_SIZE - within_page;
		if (length > count - done) {
			length = count - done;
		}
		memcpy(out + done, page + within_page, length);
		done += length;
		offset += length;
	}
	pthread_mutex_unlock(&cache_lock);
	return done;
}

static void font_close(FT_Stream stream) {
	packed_font_t *font = stream->descriptor.pointer;
	pthread_mutex_lock(&cache_lock);
	for (size_t i = 0; i < CACHE_PAGES; i++) {
		if (cache[i].font == font) {
			cache[i].font = NULL;
			cache[i].last_used = 0;
		}
	}
	pthread_mutex_unlock(&cache_lock);
	fclose(font->file);
	free(font);
}

// Consumes the file, with its cursor immediately after the magic.
static packed_font_t *font_open(FILE *file) {
	uint32_t size;
	if (!read_u32(file, &size) || size == 0 || size > MAX_FONT_SIZE) {
		fclose(file);
		return NULL;
	}
	uint32_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
	packed_font_t *font = calloc(1, sizeof(*font) + (pages + 1) * sizeof(*font->offsets));
	if (!font) {
		fclose(file);
		return NULL;
	}
	font->file = file;
	font->stream.size = size;
	font->stream.descriptor.pointer = font;
	font->stream.read = font_read;
	font->stream.close = font_close;

	uint32_t data_start = sizeof(magic) - 1 + 4 + 4 * (pages + 1);
	if (!read_u32(file, &font->offsets[0]) || font->offsets[0] != data_start) {
		goto invalid;
	}
	for (uint32_t i = 0; i < pages; i++) {
		uint32_t next;
		if (!read_u32(file, &next) || next <= font->offsets[i] || next - font->offsets[i] > page_length(size, i)) {
			goto invalid;
		}
		font->offsets[i + 1] = next;
	}
	if (fseeko(file, 0, SEEK_END) == 0 && ftello(file) == font->offsets[pages]) {
		return font;
	}
invalid:
	font_close(&font->stream);
	return NULL;
}

FT_Error sonix_font_new_face(FT_Library library, const char *path, FT_Long index, FT_Face *face) {
	FILE *file = fopen(path, "rb");
	if (!file) {
		return FT_Err_Cannot_Open_Resource;
	}
	if (!read_magic(file)) {
		fclose(file);
		return FT_New_Face(library, path, index, face);
	}
	packed_font_t *font = font_open(file);
	if (!font) {
		return FT_Err_Invalid_File_Format;
	}
	// FreeType closes the external stream on failure and when the face is freed.
	FT_Open_Args args = {.flags = FT_OPEN_STREAM, .stream = &font->stream};
	return FT_Open_Face(library, &args, index, face);
}

bool packed_font_available(const char *path) {
	FILE *file = fopen(path, "rb");
	if (!file) {
		return false;
	}
	bool available = read_magic(file);
	fclose(file);
	return available;
}

// The web page uses the original OpenType or TrueType bytes, sent in order.
// A negative result leaves the response unwritten, so the caller can try another font.
int packed_font_send_cgi(const char *path, const char *content_type) {
	FILE *file = fopen(path, "rb");
	if (!file) {
		return -1;
	}
	if (!read_magic(file)) {
		fclose(file);
		return -1;
	}
	packed_font_t *font = font_open(file);
	if (!font) {
		return -1;
	}
	unsigned long size = font->stream.size;
	printf("Content-Type: %s\r\nContent-Length: %lu\r\n\r\n", content_type, size);
	int result = 0;
	unsigned char buffer[8192];
	for (unsigned long offset = 0; offset < size;) {
		unsigned long length = font_read(&font->stream, offset, buffer, sizeof(buffer));
		if (length == 0 || fwrite(buffer, 1, length, stdout) != length) {
			result = 1;
			break;
		}
		offset += length;
	}
	font_close(&font->stream);
	return result;
}
