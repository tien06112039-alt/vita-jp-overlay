/* Vietnamese text as a picture on a ui::Plane (see core/vntext.h): the PNG is
 * built in memory and loaded as the plane's texture, as in
 * vitasdk-paf-component's image_to_texture sample. */
#include "paf_ui.h"

extern "C" {
#include "../core/vntext.h"
}

using namespace paf;

static VjoVnLayout s_layout; /* paf main thread only */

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
int vjo_vn_show(ui::Widget *plane, const char *utf8, int px, int max_w, int max_h, int center, float *w, float *h)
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
