#ifndef SONIX_PACKED_FONT_H
#define SONIX_PACKED_FONT_H

#define SONIX_BOLD_FACE_PREFIX "sonix-bold:"

#include <stdbool.h>
#include <stdio.h>

#include <ft2build.h>
#include FT_FREETYPE_H

bool packed_font_available(const char *path);
int packed_font_send_cgi(const char *path, const char *content_type);
FT_Error sonix_font_new_face(FT_Library library, const char *path, FT_Long index, FT_Face *face);

FT_Error sonix_font_load_glyph(FT_Face face, FT_UInt glyph, FT_Int32 flags);

#endif
