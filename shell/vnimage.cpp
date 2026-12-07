/* Vietnamese text as a picture on a ui::Plane (see core/vntext.h): the PNG is
 * built in memory and loaded as the plane's texture, as in
 * vitasdk-paf-component's image_to_texture sample. */
#include <string.h>

#include "paf_ui.h"

extern "C" {
#include "../core/vntext.h"
}

using namespace paf;

static VjoVnLayout s_layout; /* paf main thread only */

/* Padding (the workflow sets the size): vita-elf-create needs ~2.5 KB of free
 * room at the end of the code segment for its SCE data, and whether there is
 * enough depends on the code size. The build tries several pad sizes until
 * it links. volatile + a read below keep the linker from dropping it. */
#define VJO_PAD_BYTES 16
static const volatile unsigned char s_vjo_pad[VJO_PAD_BYTES] = {1};

/* Geometry of the pictures of the last vjo_vn_show_tiles: top (px from the
 * text's top) and height of each. */
static struct {
    float top, h;
} s_tile[VJO_VN_TILES];
static int s_n_tiles;

/* Loads png (n bytes) as the plane's texture. Returns 0 = ok, else the step
 * that failed (1: MemFile, 2: Surface::Load). */
static int load_png(ui::Widget *plane, uint8_t *png, size_t n, const VjoVnLayout *l)
{
    int rc = 1;
    int32_t err = 0;
    common::SharedPtr<MemFile> mem = MemFile::Open(png, n, &err);
    if (err >= 0) {
        intrusive_ptr<graph::Surface> tex = graph::Surface::Load(
            gutil::GetDefaultSurfacePool(), (common::SharedPtr<File> &)mem, NULL);
        rc = 2;
        if (tex.get()) {
            plane->SetSize((float)l->width, (float)l->height, 0.0f);
            plane->SetTexture(tex);
            rc = 0;
        }
        mem->Close();
    }
    return rc;
}

/* The text as a picture. The compressed PNG goes first (a tenth of the memory:
 * the paf heap often cannot give a long text's 4 bytes per pixel); if the
 * system rejects it, the plain one; each is tried twice. */
/* Draws the already laid-out text (layout l) on the plane. */
static int render_layout(ui::Widget *plane, const char *utf8, const VjoVnLayout *l, int center)
{
    uint8_t *work, *png;
    int ok = 0;
    if (!plane)
        return 0;
    work = (uint8_t *)sce_paf_malloc((size_t)l->width * (size_t)l->line_h);
    if (!work) {
        vjo_log("text image %dx%d: work buffer failed", l->width, l->height);
        return 0;
    }
    for (int attempt = 0; attempt < 4 && !ok; attempt++) {
        int compressed = attempt < 2;
        size_t size = compressed ? vjo_vn_png_z(utf8, l, center, work, NULL, 0) : vjo_vn_png_size(l);
        size_t n = 0;
        int rc;
        if (!size)
            continue;
        png = (uint8_t *)sce_paf_malloc(size);
        if (!png) {
            vjo_log("text image %dx%d: %s png of %u bytes: no memory (try %d)", l->width, l->height,
                    compressed ? "compressed" : "plain", (unsigned)size, attempt + 1);
            continue;
        }
        n = compressed ? vjo_vn_png_z(utf8, l, center, work, png, size)
                       : vjo_vn_png(utf8, l, center, work, png, size);
        rc = n ? load_png(plane, png, n, l) : 3;
        sce_paf_free(png);
        if (rc == 0) {
            ok = 1;
            if (attempt)
                vjo_log("text image %dx%d: ok on try %d (%s, %u bytes)", l->width, l->height,
                        attempt + 1, compressed ? "compressed" : "plain", (unsigned)n);
        } else {
            vjo_log("text image %dx%d: %s png of %u bytes, step %d failed (try %d)", l->width,
                    l->height, compressed ? "compressed" : "plain", (unsigned)n, rc, attempt + 1);
        }
    }
    if (!ok)
        vjo_log("text image %dx%d failed", l->width, l->height);
    sce_paf_free(work);
    return ok;
}

/* One picture (the subtitles strip). */
int vjo_vn_show(ui::Widget *plane, const char *utf8, int px, int max_w, int max_h, int center, float *w, float *h)
{
    if (!plane || vjo_vn_layout(utf8, px, max_w, max_h, &s_layout) < 0)
        return 0;
    if (!render_layout(plane, utf8, &s_layout, center))
        return 0;
    *w = (float)s_layout.width;
    *h = (float)s_layout.height;
    return 1;
}

/* A plane keeps the texture of the text it showed last, hidden or not, so the
 * old text's pictures and the new one's exist together (and the planes the
 * new text does not use keep theirs): on a long text, or going through the
 * history, that is when the system runs out of memory. A 2 x 2 transparent
 * picture replaces the big one before a new text is drawn. */
static uint8_t s_has_tex[VJO_VN_TILES];

void vjo_vn_release(ui::Widget **planes, int n_planes)
{
    static VjoVnLayout blank;
    uint8_t png[512], work[4];
    size_t len = 0;
    for (int i = 0; planes && i < n_planes && i < VJO_VN_TILES; i++) {
        if (!s_has_tex[i] || !planes[i])
            continue;
        if (!len) {
            ::memset(&blank, 0, sizeof(blank));
            blank.px = 18;
            blank.width = 2;
            blank.height = 2;
            blank.line_h = 2;
            len = vjo_vn_png("", &blank, 0, work, png, sizeof(png));
            if (!len)
                return;
        }
        if (load_png(planes[i], png, len, &blank) == 0)
            s_has_tex[i] = 0;
    }
}

/* The system refuses to load a picture over about 65,000 pixels (a long text
 * at full width is far more), and then the caller shows the text unaccented.
 * So a long text is cut into several pictures of at most `budget` pixels each,
 * stacked one under another on the planes. If the system still refuses, the
 * budget is halved and the text redrawn. The text that does not fit on the
 * planes is cut with "...". *w x *h is the size of the whole stack. */
#define TILE_BUDGET_PX 60000
int vjo_vn_show_tiles(ui::Widget **planes, int n_planes, const char *utf8, int px, int max_w, int max_h, int center,
                      float *w, float *h)
{
    static VjoVnLayout all, t; /* big: kept off the stack; paf main thread only */
    static int announced;
    static int s_budget = TILE_BUDGET_PX; /* the largest picture that loaded last time: no repeated failures */
    int budget = s_budget;
    if (!announced) { /* in the log: tells which build is running */
        announced = 1;
        vjo_log("text image: long texts drawn as stacked pictures (build tiles-3)");
    }
    if (n_planes > VJO_VN_TILES)
        n_planes = VJO_VN_TILES;
    const int n_all = n_planes; /* n_planes may shrink below; all planes get released */
    s_n_tiles = 0;
    if (!planes || n_planes < 1 || vjo_vn_layout(utf8, px, max_w, max_h, &all) < 0)
        return (int)s_vjo_pad[1]; /* 0 (the read only keeps the pad linked) */
    for (int attempt = 0; attempt < 10; attempt++) {
        int lpt = budget / (all.width * all.line_h), nt = 0, ok = 1;
        vjo_vn_release(planes, n_all); /* the old text's pictures first */
        if (lpt < 1)
            lpt = 1;
        if (all.n_lines > lpt * n_planes) { /* too tall for the planes: cut the text */
            if (vjo_vn_layout(utf8, px, max_w, lpt * n_planes * all.line_h, &all) < 0)
                return 0;
            lpt = budget / (all.width * all.line_h);
            if (lpt < 1)
                lpt = 1;
        }
        for (int k = 0; k < all.n_lines && ok; k += lpt) {
            int n = all.n_lines - k < lpt ? all.n_lines - k : lpt;
            if (nt >= n_planes) {
                ok = 0;
                break;
            }
            t = all;
            ::memmove(t.lines, all.lines + k, (size_t)n * sizeof(VjoVnLine));
            t.n_lines = n;
            t.height = (n * t.line_h + 1) & ~1;
            t.truncated = all.truncated && k + n == all.n_lines;
            if (render_layout(planes[nt], utf8, &t, center)) {
                s_has_tex[nt] = 1;
                s_tile[nt].top = (float)(k * all.line_h);
                s_tile[nt].h = (float)t.height;
                nt++;
            } else {
                ok = 0;
            }
        }
        if (ok && nt) {
            s_n_tiles = nt;
            s_budget = budget;
            *w = (float)all.width;
            *h = (float)((all.n_lines * all.line_h + 1) & ~1);
            if (attempt)
                vjo_log("text image: %d pictures of %d lines ok after %d tries", nt, lpt, attempt + 1);
            return 1;
        }
        vjo_log("text image: %d lines in pictures of %d lines failed, trying smaller", all.n_lines, lpt);
        /* Halving the budget stops helping at one line per picture; then use
         * fewer pictures (a shorter text, cut with "...") so that the total
         * memory keeps shrinking and the text stays accented. */
        if (lpt <= 1 && n_planes > 1)
            n_planes = (n_planes + 1) / 2;
        else
            budget /= 2;
    }
    return 0;
}

int vjo_vn_tile_count(void)
{
    return s_n_tiles;
}

void vjo_vn_tile_geom(int i, float *top, float *h)
{
    *top = i >= 0 && i < s_n_tiles ? s_tile[i].top : 0.0f;
    *h = i >= 0 && i < s_n_tiles ? s_tile[i].h : 0.0f;
}
