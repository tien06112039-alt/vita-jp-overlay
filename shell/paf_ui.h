/* Shared by the paf pages (overlay.cpp, strip.cpp): screen geometry and
 * paf::ui::Text helpers. paf layout: origin at the screen centre, y up. */
#ifndef VJO_PAF_UI_H
#define VJO_PAF_UI_H

#include <limits> /* before paf.h: its vector uses numeric_limits */
#include <paf.h>
#include <psp2/kernel/clib.h>

extern "C" {
#include "../core/styled.h"
#include "shell.h"
}

#define SCREEN_W 960
#define SCREEN_H 544
#define BOX_W 920.0f /* text width: the screen less the side margins */

/* paf::math::v2/v4 keep their floats private. */
static inline paf::math::v2 v2f(float x, float y)
{
    paf::math::v2 v;
    float f[2] = {x, y};
    sceClibMemcpy(&v, f, sizeof(f));
    return v;
}

static inline float v2_get(const paf::math::v2 &v, int k)
{
    float f[2];
    sceClibMemcpy(f, &v, sizeof(f));
    return f[k];
}

static inline paf::math::v4 rgba(uint32_t rgb)
{
    return paf::math::v4(((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, 1.0f);
}

static inline void text_set(paf::ui::Text *w, const VjoStyled *st)
{
    if (!w)
        return;
    w->SetString(paf::wstring((const wchar_t *)st->text, st->len));
    for (int i = 0; i < st->n_spans; i++) {
        const VjoSpan *sp = &st->spans[i];
        /* Point takes a v2 (glyph width, height), as in GrapheneCt's NetStream */
        w->SetStyleAttribute(paf::graph::TextStyleAttribute_Point, sp->start, sp->len,
                             v2f((float)sp->px, (float)sp->px));
        w->SetStyleAttribute(paf::graph::TextStyleAttribute_Color, sp->start, sp->len, rgba(sp->rgb));
    }
}

/* Laid-out size of a Text's content; 0 if not laid out yet. */
static inline float text_bound(paf::ui::Text *w, int k)
{
    paf::math::v2 b;
    if (!w || w->GetBounds(b) < 0)
        return 0.0f;
    return v2_get(b, k);
}

static inline float text_height(paf::ui::Text *w)
{
    return text_bound(w, 1);
}

static inline void font_px(int *ja, int *en)
{
    vjo_view_lock();
    *ja = vjo_font_px(g_view.font_size_ja);
    *en = vjo_font_px(g_view.font_size_en);
    vjo_view_unlock();
}

/* vnimage.cpp: draws utf8 as a picture on plane, sized to it (*w x *h).
 * Returns 0 if it can't (show unaccented text instead). */
int vjo_vn_show(paf::ui::Widget *plane, const char *utf8, int px, int max_w, int max_h, int center, float *w, float *h);

/* The system refuses a big picture, so a long text is drawn as several
 * pictures stacked on planes[0..n_planes). Returns 0 if it can't (show
 * unaccented text instead). *w x *h is the size of the whole stack; then
 * vjo_vn_tile_count() pictures are used and vjo_vn_tile_geom(i) gives the top
 * (from the stack's top) and height of picture i. */
#define VJO_VN_TILES 10
int vjo_vn_show_tiles(paf::ui::Widget **planes, int n_planes, const char *utf8, int px, int max_w, int max_h,
                      int center, float *w, float *h);
/* Frees the memory of the pictures on planes[0..n_planes) (hidden planes keep it). */
void vjo_vn_release(paf::ui::Widget **planes, int n_planes);
int vjo_vn_tile_count(void);
void vjo_vn_tile_geom(int i, float *top, float *h);

/* strip.cpp: the subtitles strip. One frame: the page is open while want
 * (closed otherwise) and rendered on a new strip_version. */
void vjo_strip_frame(paf::Plugin *plugin, int want, unsigned version);
int vjo_strip_is_open(void);

/* strip.cpp: the mode label in the top left corner, drawn from VjoView.toast_*. */
void vjo_toast_frame(paf::Plugin *plugin, int want, unsigned version, const char *text);
int vjo_toast_is_open(void);

#endif
