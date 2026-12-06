#include "vntext.h"

#include <string.h>

#include "utf.h"

typedef struct {
    uint16_t cp;
    int16_t adv, x, y, w, h;
    uint32_t off;
} VnGlyph;

typedef struct {
    int px, ascent, line_h;
    const VnGlyph *glyphs;
    int n;
    const uint8_t *bits;
} VnFont;

#include "vnfont_data.h"

#define N_FONTS ((int)(sizeof(vn_fonts) / sizeof(vn_fonts[0])))
#define ELLIPSIS 0x2026

static const VnFont *font_for(int px)
{
    const VnFont *best = &vn_fonts[0];
    for (int i = 1; i < N_FONTS; i++) {
        int d = vn_fonts[i].px - px, b = best->px - px;
        if ((d < 0 ? -d : d) < (b < 0 ? -b : b))
            best = &vn_fonts[i];
    }
    return best;
}

/* NULL for combining marks and controls; '?' for letters the font lacks. */
static const VnGlyph *glyph(const VnFont *f, uint32_t cp)
{
    int lo = 0, hi = f->n;
    if (cp < 0x20 || (cp >= 0x300 && cp <= 0x36F) || cp == 0x200B || cp == 0xFEFF)
        return NULL;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (f->glyphs[mid].cp == cp)
            return &f->glyphs[mid];
        if (f->glyphs[mid].cp < cp)
            lo = mid + 1;
        else
            hi = mid;
    }
    return glyph(f, '?');
}

static int advance(const VnFont *f, uint32_t cp)
{
    const VnGlyph *g = glyph(f, cp);
    return g ? g->adv : 0;
}

int vjo_vn_needed(const char *utf8)
{
    for (; utf8 && *utf8; utf8++)
        if ((unsigned char)*utf8 >= 0x80)
            return 1;
    return 0;
}

/* One line from *pos: breaks at '\n', at the last space that fits, or inside
 * a word longer than the line. */
static void next_line(const VnFont *f, const char *s, size_t len, size_t *pos, int max_w, VjoVnLine *line)
{
    size_t i = *pos, space = 0;
    int w = 0, space_w = 0;
    line->start = (uint32_t)i;
    while (i < len) {
        size_t at = i;
        uint32_t cp = vjo_utf8_next(s, len, &i);
        int a;
        if (cp == '\n') {
            line->end = (uint32_t)at;
            line->width = w;
            *pos = i;
            return;
        }
        if (cp == ' ') {
            space = at;
            space_w = w;
        }
        a = advance(f, cp);
        if (w + a > max_w && at > line->start) {
            if (space > line->start) {
                line->end = (uint32_t)space;
                line->width = space_w;
                i = space;
                while (i < len && s[i] == ' ')
                    i++;
            } else {
                line->end = (uint32_t)at;
                line->width = w;
                i = at;
            }
            *pos = i;
            return;
        }
        w += a;
    }
    line->end = (uint32_t)len;
    line->width = w;
    *pos = len;
}

int vjo_vn_layout(const char *utf8, int px, int max_w, int max_h, VjoVnLayout *out)
{
    const VnFont *f = font_for(px);
    size_t len = strlen(utf8), pos = 0;
    int max_lines = max_h / f->line_h, wide = 0;
    memset(out, 0, sizeof(*out));
    out->px = f->px;
    out->line_h = f->line_h;
    max_w &= ~1;
    if (max_lines > VJO_VN_MAX_LINES)
        max_lines = VJO_VN_MAX_LINES;
    if (!len || max_lines < 1 || max_w < 2 * f->px)
        return -1;
    while (pos < len && out->n_lines < max_lines)
        next_line(f, utf8, len, &pos, max_w - 4, &out->lines[out->n_lines++]);
    if (pos < len) { /* make room for the "…" on the last line */
        VjoVnLine *l = &out->lines[out->n_lines - 1];
        size_t p = l->start;
        next_line(f, utf8, len, &p, max_w - 4 - advance(f, ELLIPSIS), l);
        l->width += advance(f, ELLIPSIS);
        out->truncated = 1;
    }
    for (int i = 0; i < out->n_lines; i++)
        if (out->lines[i].width > wide)
            wide = out->lines[i].width;
    wide += 4; /* glyphs may reach a little past their advance */
    if (wide > max_w)
        wide = max_w;
    out->width = (wide + 1) & ~1;
    out->height = (out->n_lines * out->line_h + 1) & ~1;
    return 0;
}

static void draw_glyph(const VnFont *f, const VnGlyph *g, uint8_t *work, int W, int H, int pen)
{
    int stride = (g->w + 1) / 2;
    for (int y = 0; y < g->h; y++) {
        int dy = f->ascent + g->y + y;
        if (dy < 0 || dy >= H)
            continue;
        for (int x = 0; x < g->w; x++) {
            int dx = pen + g->x + x;
            uint8_t b = f->bits[g->off + (uint32_t)(y * stride + x / 2)];
            uint8_t a = (uint8_t)(((x & 1) ? (b & 15) : (b >> 4)) * 17);
            if (dx >= 0 && dx < W && a > work[dy * W + dx])
                work[dy * W + dx] = a;
        }
    }
}

static void draw_line(const VnFont *f, const char *s, const VjoVnLayout *l, int k, int center, uint8_t *work)
{
    const VjoVnLine *ln = &l->lines[k];
    size_t i = ln->start;
    int pen = center ? (l->width - ln->width) / 2 : 2;
    memset(work, 0, (size_t)l->width * (size_t)l->line_h);
    while (i < ln->end) {
        const VnGlyph *g = glyph(f, vjo_utf8_next(s, ln->end, &i));
        if (!g)
            continue;
        draw_glyph(f, g, work, l->width, l->line_h, pen);
        pen += g->adv;
    }
    if (l->truncated && k == l->n_lines - 1) {
        const VnGlyph *g = glyph(f, ELLIPSIS);
        draw_glyph(f, g, work, l->width, l->line_h, pen);
    }
}

/* ---- PNG with stored deflate blocks ---- */

#define BLOCK 65535u

static size_t raw_size(const VjoVnLayout *l)
{
    return (size_t)l->height * (1u + 4u * (size_t)l->width);
}

static size_t zlib_size(size_t raw)
{
    return 2 + raw + 5 * ((raw + BLOCK - 1) / BLOCK) + 4;
}

size_t vjo_vn_png_size(const VjoVnLayout *l)
{
    return 8 + (12 + 13) + (12 + zlib_size(raw_size(l))) + 12;
}

static uint8_t *be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
    return p + 4;
}

/* CRC of a chunk's type and data, appended after them. */
static uint8_t *chunk_end(uint8_t *type, uint8_t *end)
{
    uint32_t table[16], c = 0xFFFFFFFFu;
    for (uint32_t n = 0; n < 16; n++) {
        uint32_t v = n;
        for (int k = 0; k < 4; k++)
            v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1;
        table[n] = v;
    }
    for (uint8_t *p = type; p < end; p++) {
        c ^= *p;
        c = table[c & 15] ^ (c >> 4);
        c = table[c & 15] ^ (c >> 4);
    }
    return be32(end, c ^ 0xFFFFFFFFu);
}

typedef struct {
    uint8_t *p;
    size_t left, in_block;
    uint32_t a, b;
} Z;

static void z_byte(Z *z, uint8_t v)
{
    if (!z->in_block) {
        size_t n = z->left < BLOCK ? z->left : BLOCK;
        *z->p++ = n == z->left; /* final block */
        *z->p++ = (uint8_t)n;
        *z->p++ = (uint8_t)(n >> 8);
        *z->p++ = (uint8_t)~n;
        *z->p++ = (uint8_t)(~n >> 8);
        z->in_block = n;
    }
    *z->p++ = v;
    z->in_block--;
    z->left--;
    z->a += v;
    if (z->a >= 65521)
        z->a -= 65521;
    z->b += z->a;
    if (z->b >= 65521)
        z->b -= 65521;
}

size_t vjo_vn_png(const char *utf8, const VjoVnLayout *l, int center, uint8_t *work, uint8_t *out, size_t cap)
{
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    const VnFont *f = font_for(l->px);
    size_t total = vjo_vn_png_size(l);
    uint8_t *p = out, *type;
    Z z;
    if (cap < total)
        return 0;
    memcpy(p, sig, 8);
    p += 8;
    p = be32(p, 13);
    type = p;
    memcpy(p, "IHDR", 4);
    p = be32(p + 4, (uint32_t)l->width);
    p = be32(p, (uint32_t)l->height);
    *p++ = 8; /* bits per channel */
    *p++ = 6; /* RGBA */
    *p++ = 0;
    *p++ = 0;
    *p++ = 0;
    p = chunk_end(type, p);
    p = be32(p, (uint32_t)zlib_size(raw_size(l)));
    type = p;
    memcpy(p, "IDAT", 4);
    p += 4;
    *p++ = 0x78;
    *p++ = 0x01;
    z.p = p;
    z.left = raw_size(l);
    z.in_block = 0;
    z.a = 1;
    z.b = 0;
    for (int y = 0; y < l->height; y++) {
        int k = y / l->line_h, row = y % l->line_h;
        if (!row && k < l->n_lines)
            draw_line(f, utf8, l, k, center, work);
        z_byte(&z, 0); /* no filter */
        for (int x = 0; x < l->width; x++) {
            uint8_t a = k < l->n_lines ? work[row * l->width + x] : 0;
            z_byte(&z, 255);
            z_byte(&z, 255);
            z_byte(&z, 255);
            z_byte(&z, a);
        }
    }
    p = be32(z.p, z.b << 16 | z.a);
    p = chunk_end(type, p);
    p = be32(p, 0);
    type = p;
    memcpy(p, "IEND", 4);
    p = chunk_end(type, p + 4);
    return (size_t)(p - out);
}
