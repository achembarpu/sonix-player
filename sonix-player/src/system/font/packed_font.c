#define _POSIX_C_SOURCE 200809L
#include "packed_font.h"

#include FT_OUTLINE_H

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/system/image/miniz/miniz_tinfl.h"

// Matches pack_fonts.py. The magic also lets the packer reject older players.
static const char magic[] = "SONIXFONT1";
static const char brotli_magic[] = "SONIXFONT2";

typedef enum { FONT_PLAIN, FONT_ZLIB, FONT_BROTLI } font_format_t;

// The decoder is only mapped on builds that pack Brotli assets. The other
// images and existing Zopfli/DEFLATE assets keep their own decoding path.
typedef int (*brotli_decode_t)(size_t, const uint8_t *, size_t *, uint8_t *);
static brotli_decode_t brotli_decode;
static pthread_once_t brotli_once = PTHREAD_ONCE_INIT;

static void open_brotli(void) {
	void *library = dlopen("libsonix-brotlidec.so", RTLD_NOW | RTLD_LOCAL);
	if (library) {
		brotli_decode = (brotli_decode_t)dlsym(library, "BrotliDecoderDecompress");
		if (!brotli_decode) {
			dlclose(library);
		}
	}
}

enum { PAGE_SIZE = 64 * 1024, CACHE_PAGES = 4, MAX_FONT_SIZE = 64 * 1024 * 1024 };

typedef struct {
	FT_StreamRec stream;
	FILE *file;
	font_format_t format;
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

static font_format_t read_magic(FILE *file) {
	char header[sizeof(magic)] = {0};
	if (fread(header, 1, sizeof(header) - 1, file) == sizeof(header) - 1) {
		if (strcmp(header, magic) == 0) {
			return FONT_ZLIB;
		}
		if (strcmp(header, brotli_magic) == 0) {
			return FONT_BROTLI;
		}
	}
	return FONT_PLAIN;
}

static bool decode_page(font_format_t format, unsigned char *out, size_t length, const unsigned char *in, size_t stored) {
	if (format == FONT_BROTLI) {
		// The packer requests a 64 KiB window. Brotli's small-window header
		// is one zero bit for 16, or 0001 plus a 3-bit code for windows 10–15.
		if ((in[0] & 1) && ((in[0] & 15) != 1 || ((in[0] >> 4) & 7) < 2)) {
			return false;
		}
		size_t decoded = length;
		return brotli_decode(stored, in, &decoded, out) == 1 && decoded == length; // BROTLI_DECODER_RESULT_SUCCESS
	}
	return tinfl_decompress_mem_to_mem(out, length, in, stored, TINFL_FLAG_PARSE_ZLIB_HEADER) == length;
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
	if (stored != length && !decode_page(font->format, oldest->data, length, buffer, stored)) {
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
static packed_font_t *font_open(FILE *file, font_format_t format) {
	if (format == FONT_BROTLI) {
		pthread_once(&brotli_once, open_brotli);
		if (!brotli_decode) {
			fclose(file);
			return NULL;
		}
	}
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
	font->format = format;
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

// Keep no card descriptor between FreeType reads. The same face can be
// reused when USB gives back the card, and a different card cannot supply
// bytes to a face parsed from the original one.
typedef struct {
	FT_StreamRec stream;
	dev_t device;
	ino_t inode;
	char path[];
} card_font_t;

static unsigned long card_font_read(FT_Stream stream, unsigned long offset, unsigned char *data,
									unsigned long count) {
	if (offset > stream->size || count > stream->size - offset) {
		return count == 0 ? 1 : 0;
	}
	if (count == 0) {
		return 0;
	}
	card_font_t *font = stream->descriptor.pointer;
	int fd = open(font->path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0) {
		return 0;
	}
	struct stat st;
	ssize_t got = 0;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_dev == font->device &&
		st.st_ino == font->inode && st.st_size == (off_t)stream->size) {
		do {
			got = pread(fd, data, count, (off_t)offset);
		} while (got < 0 && errno == EINTR);
	}
	close(fd);
	return got > 0 ? (unsigned long)got : 0;
}

static void card_font_close(FT_Stream stream) {
	free(stream->descriptor.pointer);
}

static FT_Error card_font_new_face(FT_Library library, const char *path, FT_Long index, FT_Face *face) {
	struct stat st;
	if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > MAX_FONT_SIZE) {
		return FT_Err_Cannot_Open_Resource;
	}
	card_font_t *font = calloc(1, sizeof(*font) + strlen(path) + 1);
	if (!font) {
		return FT_Err_Out_Of_Memory;
	}
	font->device = st.st_dev;
	font->inode = st.st_ino;
	strcpy(font->path, path);
	font->stream = (FT_StreamRec){
		.size = (unsigned long)st.st_size, .descriptor.pointer = font, .read = card_font_read, .close = card_font_close,
	};
	FT_Open_Args args = {.flags = FT_OPEN_STREAM, .stream = &font->stream};
	return FT_Open_Face(library, &args, index, face);
}

static FT_Error new_face(FT_Library library, const char *path, FT_Long index, FT_Face *face) {
	if (strstr(path, "/.local/fonts/sonix/")) {
		return card_font_new_face(library, path, index, face);
	}
	FILE *file = fopen(path, "rb");
	if (!file) {
		return FT_Err_Cannot_Open_Resource;
	}
	font_format_t format = read_magic(file);
	if (format == FONT_PLAIN) {
		fclose(file);
		return FT_New_Face(library, path, index, face);
	}
	packed_font_t *font = font_open(file, format);
	if (!font) {
		return FT_Err_Invalid_File_Format;
	}
	// FreeType closes the external stream on failure and when the face is freed.
	FT_Open_Args args = {.flags = FT_OPEN_STREAM, .stream = &font->stream};
	return FT_Open_Face(library, &args, index, face);
}

static char synthetic_bold;

FT_Error sonix_font_new_face(FT_Library library, const char *path, FT_Long index, FT_Face *face) {
	const size_t prefix_size = sizeof(SONIX_BOLD_FACE_PREFIX) - 1;
	bool embolden = strncmp(path, SONIX_BOLD_FACE_PREFIX, prefix_size) == 0;
	FT_Error error = new_face(library, embolden ? path + prefix_size : path, index, face);
	if (!error && embolden) {
		(*face)->generic.data = &synthetic_bold;
	}
	return error;
}

FT_Error sonix_font_load_glyph(FT_Face face, FT_UInt glyph, FT_Int32 flags) {
	if (face->generic.data != &synthetic_bold) {
		return FT_Load_Glyph(face, glyph, flags);
	}

	// The separate face ID keeps regular and synthetic glyphs in distinct LVGL
	// caches. Measure and render the same heavier outline without changing its
	// advances, which keeps the character spacing set by the regular font.
	FT_Error error = FT_Load_Glyph(face, glyph, flags & ~FT_LOAD_RENDER);
	if (error || face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) {
		return error;
	}
	FT_Pos strength = (FT_Pos)face->size->metrics.y_ppem * 2;
	error = FT_Outline_Embolden(&face->glyph->outline, strength);
	return error ? error : FT_Render_Glyph(face->glyph, FT_LOAD_TARGET_MODE(flags));
}

bool packed_font_available(const char *path) {
	FILE *file = fopen(path, "rb");
	if (!file) {
		return false;
	}
	bool available = read_magic(file) != FONT_PLAIN;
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
	font_format_t format = read_magic(file);
	if (format == FONT_PLAIN) {
		fclose(file);
		return -1;
	}
	packed_font_t *font = font_open(file, format);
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
