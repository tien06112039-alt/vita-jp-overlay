/* Vietnamese text as a picture on a ui::Plane (see core/vntext.h): the PNG is
 * built in memory and loaded as the plane's texture, as in
 * vitasdk-paf-component's image_to_texture sample. */
#include "paf_ui.h"

extern "C" {
#include "../core/vntext.h"
}

using namespace paf;

static VjoVnLayout s_layout; /* paf main thread only */

int vjo_vn_show(ui::Widget *plane, const char *utf8, int px, int max_w, int max_h, int center, float *w, float *h)
{
    uint8_t *work, *png;
    size_t size, n = 0;
    int ok = 0;
    if (!plane || vjo_vn_layout(utf8, px, max_w, max_h, &s_layout) < 0)
        return 0;
    size = vjo_vn_png_size(&s_layout);
    work = (uint8_t *)sce_paf_malloc((size_t)s_layout.width * (size_t)s_layout.line_h);
    png = (uint8_t *)sce_paf_malloc(size);
    if (work && png)
        n = vjo_vn_png(utf8, &s_layout, center, work, png, size);
    if (n) {
        int32_t err = 0;
        common::SharedPtr<MemFile> mem = MemFile::Open(png, n, &err);
        if (err >= 0) {
            intrusive_ptr<graph::Surface> tex = graph::Surface::Load(
                gutil::GetDefaultSurfacePool(), (common::SharedPtr<File> &)mem, NULL);
            if (tex.get()) {
                plane->SetSize((float)s_layout.width, (float)s_layout.height, 0.0f);
                plane->SetTexture(tex);
                *w = (float)s_layout.width;
                *h = (float)s_layout.height;
                ok = 1;
            }
            mem->Close();
        }
    }
    if (!ok)
        vjo_log("text image %dx%d failed", s_layout.width, s_layout.height);
    if (work)
        sce_paf_free(work);
    if (png)
        sce_paf_free(png);
    return ok;
}
