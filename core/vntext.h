/* Draws UTF-8 Vietnamese text with an embedded font into a PNG image: the
 * Vita's system fonts lack most Vietnamese letters. */
#ifndef VJO_VNTEXT_H
#define VJO_VNTEXT_H

#include <stddef.h>
#include <stdint.h>

#define VJO_VN_MAX_LINES 64

typedef struct {
    uint32_t start, end; /* byte range of the text on this line */
    int width;           /* pixels */
} VjoVnLine;

typedef struct {
    int px;                /* font size used (nearest to the one asked for) */
    int width, height;     /* image size, both even */
    int line_h;
    int n_lines;
    int truncated;         /* text left out: the last line ends in "…" */
    VjoVnLine lines[VJO_VN_MAX_LINES];
} VjoVnLayout;

/* The pixel format of the pictures vjo_vn_png and vjo_vn_png_z write (config.ini
 * text_image): 0 = RGBA (default), 1 = grey + alpha, 2 = palette with
 * transparency. The same picture; the smaller formats may need less memory
 * once loaded. Anything else = 0. */
void vjo_vn_set_format(int fmt);

/* on: the system font is known to have the Vietnamese letters (a font installed
 * with fontRedirect), so vjo_vn_needed says 0 and the text is drawn as text. */
void vjo_vn_set_native(int on);

/* Whether the text has anything outside ASCII (else the system font does). */
int vjo_vn_needed(const char *utf8);

/* Word-wraps the text to max_w x max_h pixels. Returns -1 if nothing fits. */
int vjo_vn_layout(const char *utf8, int px, int max_w, int max_h, VjoVnLayout *out);

/* Bytes vjo_vn_png writes for this layout. */
size_t vjo_vn_png_size(const VjoVnLayout *l);

/* White text on transparency, as an RGBA PNG (stored, not compressed), each
 * line centred if center. work needs l->width * l->line_h bytes. Returns the
 * PNG's size, or 0 if cap is too small. */
size_t vjo_vn_png(const char *utf8, const VjoVnLayout *l, int center, uint8_t *work, uint8_t *out, size_t cap);

/* The same picture as vjo_vn_png, compressed (about a tenth of the size).
 * With out == NULL it only returns the size to allocate; call it again with
 * a buffer of that size. work as for vjo_vn_png. Returns 0 on failure. */
size_t vjo_vn_png_z(const char *utf8, const VjoVnLayout *l, int center, uint8_t *work, uint8_t *out, size_t cap);

#endif
