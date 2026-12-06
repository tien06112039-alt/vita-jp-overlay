/* Vietnamese text as a picture on a ui::Plane (see core/vntext.h): the PNG is
 * built in memory and loaded as the plane's texture, as in
 * vitasdk-paf-component's image_to_texture sample. */
#include "paf_ui.h"

extern "C" {
#include "../core/vntext.h"
}

using namespace paf;

static VjoVnLayout s_layout; /* paf main thread only */

/* Padding: vita-elf-create needs about 2.5 KB of free room at the end of the
 * code segment for its SCE data. The retry code below moved the segment end
 * into that room ("Cannot allocate 2548 bytes ... segment 1 overlaps"), so this
 * read-only array pushes the end past the page boundary. volatile + a read in
 * vjo_vn_show keep the linker from dropping it. */
static const volatile unsigned char s_vjo_pad[2600] = {1};

/* Loads png (n bytes) as the plane's texture. Returns 0 = ok, else the step
 * that failed (1: MemFile, 2: Surface::Load). */
static int load_png(ui::Widget *plane, uint8_t *png, size_t n)
{
    int rc = 1;
    int32_t err = 0;
    common::SharedPtr<MemFile> mem = MemFile::Open(png, n, &err);
    if (err >= 0) {
        intrusive_ptr<graph::Surface> tex = graph::Surface::Load(
            gutil::GetDefaultSurfacePool(), (common::SharedPtr<File> &)mem, NULL);
        rc = 2;
        if (tex.get()) {
            plane->SetSize((float)s_layout.width, (float)s_layout.height, 0.0f);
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
static int vn_show_once(ui::Widget *plane, const char *utf8, int px, int max_w, int max_h, int center, float *w, float *h)
{
    uint8_t *work, *png;
    int ok = 0;
    if (!plane || vjo_vn_layout(utf8, px, max_w, max_h, &s_layout) < 0)
        return 0;
    work = (uint8_t *)sce_paf_malloc((size_t)s_layout.width * (size_t)s_layout.line_h);
    if (!work) {
        vjo_log("text image %dx%d: work buffer failed", s_layout.width, s_layout.height);
        return 0;
    }
    for (int attempt = 0; attempt < 4 && !ok; attempt++) {
        int compressed = attempt < 2;
        size_t size = compressed ? vjo_vn_png_z(utf8, &s_layout, center, work, NULL, 0) : vjo_vn_png_size(&s_layout);
        size_t n = 0;
        int rc;
        if (!size)
            continue;
        png = (uint8_t *)sce_paf_malloc(size);
        if (!png) {
            vjo_log("text image %dx%d: %s png of %u bytes: no memory (try %d)", s_layout.width, s_layout.height,
                    compressed ? "compressed" : "plain", (unsigned)size, attempt + 1);
            continue;
        }
        n = compressed ? vjo_vn_png_z(utf8, &s_layout, center, work, png, size)
                       : vjo_vn_png(utf8, &s_layout, center, work, png, size);
        rc = n ? load_png(plane, png, n) : 3;
        sce_paf_free(png);
        if (rc == 0) {
            *w = (float)s_layout.width;
            *h = (float)s_layout.height;
            ok = 1;
            if (attempt)
                vjo_log("text image %dx%d: ok on try %d (%s, %u bytes)", s_layout.width, s_layout.height,
                        attempt + 1, compressed ? "compressed" : "plain", (unsigned)n);
        } else {
            vjo_log("text image %dx%d: %s png of %u bytes, step %d failed (try %d)", s_layout.width,
                    s_layout.height, compressed ? "compressed" : "plain", (unsigned)n, rc, attempt + 1);
        }
    }
    if (!ok)
        vjo_log("text image %dx%d failed", s_layout.width, s_layout.height);
    sce_paf_free(work);
    return ok;
}

/* A long text makes a big picture, and the paf heap / texture memory may not
 * give it. Rather than dropping the accents at once (the caller's fallback),
 * retry with a smaller picture: first a smaller font (the whole text, if it
 * then fits in less), then a lower picture (the text cut with "..." but still
 * with its accents). Only when all of that fails does the caller show the
 * unaccented text. */
int vjo_vn_show(ui::Widget *plane, const char *utf8, int px, int max_w, int max_h, int center, float *w, float *h)
{
    int cur_px = px, cur_h = max_h, tries = 0;
    while (tries++ < 8) {
        if (vn_show_once(plane, utf8, cur_px, max_w, cur_h, center, w, h)) {
            if (tries > 1)
                vjo_log("text image: ok after %d steps (px %d, max_h %d)", tries, cur_px, cur_h);
            return 1;
        }
        if (s_layout.px <= 0)
            return 0; /* the layout itself failed: nothing to shrink */
        if (tries <= 2 && s_layout.px > 18) {
            cur_px = s_layout.px - 4; /* next smaller embedded font (18/22/27/33) */
        } else {
            cur_h = cur_h * 3 / 4;
            if (cur_h < 4 * s_layout.line_h)
                return 0;
        }
    }
    return (int)s_vjo_pad[1]; /* 0: failed (the array is read only to keep it linked) */
}
