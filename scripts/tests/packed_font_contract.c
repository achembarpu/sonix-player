#include "src/system/font/packed_font.h"
#include "src/system/net/webcgi.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

static void check_glyph(FT_Face a, FT_Face b, FT_UInt glyph) {
	assert(FT_Load_Glyph(a, glyph, FT_LOAD_RENDER) == 0);
	assert(FT_Load_Glyph(b, glyph, FT_LOAD_RENDER) == 0);
	const FT_GlyphSlot x = a->glyph, y = b->glyph;
	assert(x->bitmap_left == y->bitmap_left && x->bitmap_top == y->bitmap_top);
	assert(x->advance.x == y->advance.x && x->advance.y == y->advance.y);
	assert(x->bitmap.width == y->bitmap.width && x->bitmap.rows == y->bitmap.rows);
	assert(x->bitmap.pitch == y->bitmap.pitch && x->bitmap.pixel_mode == y->bitmap.pixel_mode);
	size_t bytes = x->bitmap.rows * (size_t)abs(x->bitmap.pitch);
	assert(bytes == 0 || memcmp(x->bitmap.buffer, y->bitmap.buffer, bytes) == 0);
}

int main(int argc, char **argv) {
	int cgi = webcgi_dispatch(argv[0]);
	if (cgi >= 0) {
		return cgi;
	}
	assert(argc >= 3);
	if (strcmp(argv[1], "dump") == 0) {
		return packed_font_send_cgi(argv[2], "font/otf");
	}

	FT_Library library;
	assert(FT_Init_FreeType(&library) == 0);
	if (strcmp(argv[1], "reject") == 0) {
		for (int i = 2; i < argc; i++) {
			FT_Face face;
			assert(sonix_font_new_face(library, argv[i], 0, &face) != 0);
		}
	} else {
		assert(argc == 4);
		FT_Face plain, packed;
		assert(sonix_font_new_face(library, argv[2], 0, &plain) == 0);
		assert(sonix_font_new_face(library, argv[3], 0, &packed) == 0);
		assert(plain->num_glyphs == packed->num_glyphs && plain->num_glyphs > 0);
		assert(FT_Set_Pixel_Sizes(plain, 0, 24) == 0 && FT_Set_Pixel_Sizes(packed, 0, 24) == 0);
		for (FT_Long i = 0; i < 128; i++) {
			FT_UInt glyph = (FT_UInt)((i * 193) % plain->num_glyphs);
			check_glyph(plain, packed, glyph);
		}
		assert(FT_Done_Face(packed) == 0);
		assert(FT_Done_Face(plain) == 0);
	}
	assert(FT_Done_FreeType(library) == 0);
	return 0;
}
