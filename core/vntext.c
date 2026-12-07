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

static int s_native;

void vjo_vn_set_native(int on)
{
    s_native = on != 0;
}

int vjo_vn_needed(const char *utf8)
{
    if (s_native) /* the system font has the letters (fontRedirect): no pictures */
        return 0;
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

/* The picture's pixel format (set from config.ini, text_image):
 * 0 = RGBA (4 bytes a pixel), 1 = grey + alpha (2), 2 = palette with
 * transparency (1). The text is white on transparent, so the smaller ones lose
 * nothing; they only ask the system for less texture memory, if it keeps them
 * small. */
static int s_fmt;

void vjo_vn_set_format(int fmt)
{
    s_fmt = (fmt == 1 || fmt == 2) ? fmt : 0;
}

static int bpp(void)
{
    return s_fmt == 1 ? 2 : s_fmt == 2 ? 1 : 4;
}

/* Bytes of the PLTE and tRNS chunks (palette only). */
static size_t extra_len(void)
{
    return s_fmt == 2 ? (12 + 48) + (12 + 16) : 0;
}

static size_t raw_size(const VjoVnLayout *l)
{
    return (size_t)l->height * (1u + (size_t)bpp() * (size_t)l->width);
}

static size_t zlib_size(size_t raw)
{
    return 2 + raw + 5 * ((raw + BLOCK - 1) / BLOCK) + 4;
}

size_t vjo_vn_png_size(const VjoVnLayout *l)
{
    return 8 + (12 + 13) + extra_len() + (12 + zlib_size(raw_size(l))) + 12;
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

/* The signature, IHDR and (palette) PLTE and tRNS chunks; returns where IDAT goes. */
static uint8_t *put_pre(uint8_t *p, const VjoVnLayout *l)
{
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    uint8_t *type;
    memcpy(p, sig, 8);
    p += 8;
    p = be32(p, 13);
    type = p;
    memcpy(p, "IHDR", 4);
    p = be32(p + 4, (uint32_t)l->width);
    p = be32(p, (uint32_t)l->height);
    *p++ = 8;                                          /* bits per channel */
    *p++ = (uint8_t)(s_fmt == 1 ? 4 : s_fmt == 2 ? 3 : 6); /* grey+alpha, palette, RGBA */
    *p++ = 0;
    *p++ = 0;
    *p++ = 0;
    p = chunk_end(type, p);
    if (s_fmt == 2) {
        p = be32(p, 48);
        type = p;
        memcpy(p, "PLTE", 4);
        p += 4;
        for (int i = 0; i < 16; i++) { /* white */
            *p++ = 255;
            *p++ = 255;
            *p++ = 255;
        }
        p = chunk_end(type, p);
        p = be32(p, 16);
        type = p;
        memcpy(p, "tRNS", 4);
        p += 4;
        for (int i = 0; i < 16; i++) /* the glyphs' alpha is always a multiple of 17 */
            *p++ = (uint8_t)(i * 17);
        p = chunk_end(type, p);
    }
    return p;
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
    const VnFont *f = font_for(l->px);
    size_t total = vjo_vn_png_size(l);
    uint8_t *p = out, *type;
    Z z;
    if (cap < total)
        return 0;
    p = put_pre(p, l);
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
            if (s_fmt == 2) {
                z_byte(&z, (uint8_t)(a / 17));
            } else {
                z_byte(&z, 255);
                if (s_fmt == 0) {
                    z_byte(&z, 255);
                    z_byte(&z, 255);
                }
                z_byte(&z, a);
            }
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

/* ---- compressed PNG ----
 * The same picture with a real (fixed Huffman) deflate stream and the Sub
 * filter: a line of text is mostly transparent, so it shrinks about tenfold.
 * The stored version above needs 4 bytes per pixel in one block of memory,
 * which the Vita's paf heap often cannot give for a long text. */
typedef struct {
    uint8_t *p;       /* NULL: only count */
    size_t n;         /* bytes written (or that would be) */
    size_t lim;       /* with p: the room for them */
    uint32_t acc;     /* bit buffer, LSB first */
    int nacc;
    uint32_t a, b;    /* adler32 of the raw stream */
} Def;

static void d_bits(Def *d, uint32_t v, int n)
{
    d->acc |= v << d->nacc;
    d->nacc += n;
    while (d->nacc >= 8) {
        if (d->p && d->n < d->lim)
            d->p[d->n] = (uint8_t)d->acc;
        d->n++;
        d->acc >>= 8;
        d->nacc -= 8;
    }
}

/* Huffman codes go most significant bit first. */
static void d_code(Def *d, uint32_t code, int len)
{
    uint32_t r = 0;
    for (int i = 0; i < len; i++)
        r |= ((code >> i) & 1u) << (len - 1 - i);
    d_bits(d, r, len);
}

static void d_lit(Def *d, uint32_t v) /* literal/length symbol 0..285 */
{
    if (v < 144)
        d_code(d, 0x30 + v, 8);
    else if (v < 256)
        d_code(d, 0x190 + (v - 144), 9);
    else if (v < 280)
        d_code(d, v - 256, 7);
    else
        d_code(d, 0xC0 + (v - 280), 8);
}

static void d_match(Def *d, int len, int dist)
{
    static const uint16_t base[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                      31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                      2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    int c = 28;
    while (base[c] > len)
        c--;
    d_lit(d, 257u + (uint32_t)c);
    if (extra[c])
        d_bits(d, (uint32_t)(len - base[c]), extra[c]);
    d_code(d, (uint32_t)(dist == 1 ? 0 : dist == 2 ? 1 : 3), 5); /* distance codes 0 (1), 1 (2) and 3 (4) */
}

/* One filtered row r[0..n) (r[0] is the filter byte): bytes equal to the one
 * 1 or a pixel back become matches, the rest literals. */
static void d_row(Def *d, const uint8_t *r, size_t n)
{
    size_t i = 0;
    for (size_t k = 0; k < n; k++) {
        d->a += r[k];
        if (d->a >= 65521)
            d->a -= 65521;
        d->b += d->a;
        if (d->b >= 65521)
            d->b -= 65521;
    }
    while (i < n) {
        size_t best = 0;
        int best_dist = 0;
        for (int di = 0; di < 2; di++) {
            int dist = di ? (bpp() == 4 ? 4 : bpp() == 2 ? 2 : 1) : 1; /* 1 and one pixel back */
            size_t l = 0;
            if (i < (size_t)dist)
                continue;
            while (i + l < n && l < 258 && r[i + l] == r[i + l - (size_t)dist])
                l++;
            if (l > best) {
                best = l;
                best_dist = dist;
            }
        }
        if (best >= 3) {
            d_match(d, (int)best, best_dist);
            i += best;
        } else {
            d_lit(d, r[i]);
            i++;
        }
    }
}

/* Writes the picture (out NULL: only returns the size of the PNG). */
size_t vjo_vn_png_z(const char *utf8, const VjoVnLayout *l, int center, uint8_t *work, uint8_t *out, size_t cap)
{
    static uint8_t row[1 + 4 * 1024];
    const VnFont *f = font_for(l->px);
    Def d;
    uint8_t *p = out, *type = NULL, *idat = NULL;
    size_t idat_len, total, pre = 8 + 25 + extra_len(); /* before the IDAT chunk */
    if (l->width < 1 || l->width > 1024 || l->height < 1)
        return 0;
    memset(&d, 0, sizeof(d));
    d.a = 1;
    d.p = out ? out + pre + 8 + 2 : NULL; /* where the deflate data goes */
    d.lim = cap > pre + 8 + 2 ? cap - (pre + 8 + 2) : 0;
    d_bits(&d, 1, 1);                         /* final block */
    d_bits(&d, 1, 2);                         /* fixed Huffman */
    for (int y = 0; y < l->height; y++) {
        int k = y / l->line_h, rw = y % l->line_h;
        uint8_t prev = 0;
        size_t n = 0;
        if (!rw && k < l->n_lines)
            draw_line(f, utf8, l, k, center, work);
        row[n++] = s_fmt == 2 ? 0 : 1; /* Sub filter (none for a palette) */
        for (int x = 0; x < l->width; x++) {
            uint8_t a = k < l->n_lines ? work[rw * l->width + x] : 0;
            if (s_fmt == 2) {
                row[n++] = (uint8_t)(a / 17);
            } else if (!x) {
                row[n++] = 255;
                if (s_fmt == 0) {
                    row[n++] = 255;
                    row[n++] = 255;
                }
                row[n++] = a;
            } else {
                row[n++] = 0;
                if (s_fmt == 0) {
                    row[n++] = 0;
                    row[n++] = 0;
                }
                row[n++] = (uint8_t)(a - prev);
            }
            prev = a;
        }
        d_row(&d, row, n);
    }
    d_lit(&d, 256); /* end of block */
    if (d.nacc)
        d_bits(&d, 0, 8 - d.nacc);
    idat_len = 2 + d.n + 4; /* zlib header + deflate + adler32 */
    total = pre + (12 + idat_len) + 12;
    if (!out)
        return total;
    if (cap < total)
        return 0;
    p = put_pre(p, l);
    p = be32(p, (uint32_t)idat_len);
    idat = p;
    memcpy(p, "IDAT", 4);
    p[4] = 0x78;
    p[5] = 0x01;
    /* the deflate bytes were written at out + pre + 8 + 2 = p + 6 */
    p += 6 + d.n;
    p = be32(p, d.b << 16 | d.a);
    p = chunk_end(idat, p);
    p = be32(p, 0);
    type = p;
    memcpy(p, "IEND", 4);
    p = chunk_end(type, p + 4);
    return (size_t)(p - out);
}
