#include "ascii.h"
#include <mupdf/pdf.h>
#include <string.h>

/* Each pushed state owns only the two buffers allocated at that depth.
   cells and mask may point into an ancestor. */
static size_t count(Device *d) { return (size_t)d->frame->w * d->frame->h; }

static void release(fz_context *ctx, State *s)
{
    fz_free(ctx, s->layer);
    fz_free(ctx, s->owned_mask);
}

static void drop(fz_context *ctx, fz_device *dev)
{
    Device *d = (Device *)dev;
    release(ctx, &d->state);
    while (d->depth)
        release(ctx, &d->stack[--d->depth]);
    for (int i = 0; i < d->cached; i++)
        fz_free(ctx, d->tiles[i].cells);
}

static void pop(fz_context *ctx, fz_device *dev)
{
    Device *d = (Device *)dev;
    if (!d->depth)
        fail(ctx, d, "unbalanced graphics state");
    release(ctx, &d->state);
    d->state = d->stack[--d->depth];
}

float *clip_mask(fz_context *ctx, Device *d)
{
    charge(ctx, d, count(d));
    d->state.owned_mask = fz_calloc(ctx, count(d), sizeof(float));
    d->state.mask = d->state.owned_mask;
    return d->state.mask;
}

static State *begin(fz_context *ctx, Device *d, fz_rect area)
{
    push(ctx, d, area);
    State *s = &d->state;
    charge(ctx, d, count(d));
    s->cells = s->layer = fz_calloc(ctx, count(d), sizeof(Cell));
    s->mask = NULL;
    return s;
}

static void group(fz_context *ctx, fz_device *dev, fz_rect area, fz_colorspace *cs, int isolated,
                  int knockout, int blend, float alpha)
{
    Device *d = (Device *)dev;
    if (knockout || (blend != FZ_BLEND_NORMAL && blend != FZ_BLEND_MULTIPLY && blend != FZ_BLEND_SCREEN &&
                     blend != FZ_BLEND_DIFFERENCE && blend != FZ_BLEND_HUE && blend != FZ_BLEND_LUMINOSITY))
        fail(ctx, d, "unsupported blend or knockout");
    State *s = begin(ctx, d, fz_transform_rect(area, d->state.map));
    s->alpha = alpha;
    s->blend = blend;
}

/* PDF Hue and Luminosity preserve the target luminance when clipping gamut. */
static RGB set_lum(RGB a, float target)
{
    float delta = target - luminance(a), scale = 1;
    for (int k = 0; k < 3; k++) {
        a.v[k] += delta;
        if (a.v[k] < 0)
            scale = fminf(scale, target / (target - a.v[k]));
        if (a.v[k] > 1)
            scale = fminf(scale, (1 - target) / (a.v[k] - target));
    }
    for (int k = 0; k < 3; k++)
        a.v[k] = target + (a.v[k] - target) * scale;
    return a;
}

static float saturation(RGB a)
{
    return fmaxf(a.v[0], fmaxf(a.v[1], a.v[2])) - fminf(a.v[0], fminf(a.v[1], a.v[2]));
}

static RGB composite(Cell src, Cell dst, int blend)
{
    RGB a = src.rgb, b = dst.rgb, mixed = a;
    if (blend == FZ_BLEND_NORMAL || !dst.opacity)
        return a;
    if (blend == FZ_BLEND_HUE) {
        float s = saturation(a);
        mixed = set_lum(scaled(a, s > 1e-6f ? saturation(b) / s : 0), luminance(b));
    } else if (blend == FZ_BLEND_LUMINOSITY)
        mixed = set_lum(b, luminance(a));
    else
        for (int k = 0; k < 3; k++) {
            float x = a.v[k], y = b.v[k];
            if (blend == FZ_BLEND_MULTIPLY)
                mixed.v[k] = x * y;
            else if (blend == FZ_BLEND_SCREEN)
                mixed.v[k] = x + y - x * y;
            else
                mixed.v[k] = fabsf(x - y);
        }
    return weighted(a, 1 - dst.opacity, mixed, dst.opacity);
}

static void finish_group(fz_context *ctx, fz_device *dev)
{
    Device *d = (Device *)dev;
    if (!d->depth || !d->state.layer)
        fail(ctx, d, "missing group");
    State s = d->state;
    d->state = d->stack[--d->depth];
    if (!fz_is_empty_rect(s.clip))
        for (int y = (int)s.clip.y0; y < s.clip.y1; y++)
            for (int x = (int)s.clip.x0; x < s.clip.x1; x++) {
                size_t k = (size_t)y * d->frame->w + x;
                Cell c = s.cells[k];
                if (c.opacity > 0) {
                    RGB ink = composite(c, d->state.cells[k], s.blend);
                    paint(d, x, y, ink, c.opacity * s.alpha, c.text ? c.ch : 0, c.text);
                }
            }
    release(ctx, &s);
}

static void mask(fz_context *ctx, fz_device *dev, fz_rect area, int luminosity, fz_colorspace *cs,
                 const float *bc, fz_color_params params)
{
    Device *d = (Device *)dev;
    State *s = begin(ctx, d, fz_transform_rect(area, d->state.map));
    s->luminosity = luminosity;
    if (luminosity && cs && bc) {
        RGB ink = pigment(ctx, cs, bc, params);
        for (size_t k = 0; k < count(d); k++)
            s->cells[k] = (Cell){.rgb = ink, .opacity = 1};
    }
}

static void finish_mask(fz_context *ctx, fz_device *dev, fz_function *fn)
{
    Device *d = (Device *)dev;
    State *s = &d->state;
    if (!d->depth || !s->layer)
        fail(ctx, d, "missing mask");
    State *parent = &d->stack[d->depth - 1];
    float *out = clip_mask(ctx, d);
    for (size_t k = 0; k < count(d); k++) {
        Cell c = s->cells[k];
        float v = c.opacity * (s->luminosity ? luminance(c.rgb) : 1), u = v;
        if (fn)
            fz_eval_function(ctx, fn, &v, 1, &u, 1);
        out[k] = fminf(1, fmaxf(0, u)) * (parent->mask ? parent->mask[k] : 1);
    }
    fz_free(ctx, s->layer);
    s->layer = NULL;
    s->cells = parent->cells;
}

/* Keep nested pattern matrices invertible. Re-enter the same interpreter
   with the colored pattern's stream and a well-conditioned local CTM.
   The caller still applies the placement, clip and opacity exactly once. */
static int local_pattern(fz_context *ctx, Device *d, fz_matrix ctm)
{
    State *s = &d->state;
    if (!s->pattern || !d->doc || d->doc->id != s->document)
        return 0;
    pdf_document *doc = pdf_specifics(ctx, d->doc);
    if (!doc)
        return 0;
    pdf_xref_entry *entry = pdf_get_xref_entry(ctx, doc, s->pattern);
    if (!entry || entry->type != 'n')
        return 0;
    pdf_obj *obj = pdf_new_indirect(ctx, doc, s->pattern, entry->gen);
    pdf_processor *proc = NULL;
    pdf_pattern *pat = NULL;
    fz_cookie cookie = {0};
    int done = 0, depth = d->depth;
    fz_var(proc);
    fz_var(pat);
    fz_var(done);
    fz_try(ctx)
    {
        pat = pdf_load_pattern(ctx, doc, obj);
        if (!pat->ismask && pat->resources && !pat->uses_blending) {
            s->map = fz_identity;
            proc =
                pdf_new_run_processor(ctx, doc, &d->base, ctm, -1, "View", NULL, NULL, &cookie, NULL, NULL);
            pdf_process_contents(ctx, proc, doc, pat->resources, pat->contents, &cookie, NULL);
            pdf_close_processor(ctx, proc);
            if (cookie.errors || cookie.incomplete || cookie.abort || d->depth != depth || d->failure)
                fail(ctx, d, "incomplete pattern");
            done = 1;
        }
    }
    fz_always(ctx)
    {
        pdf_drop_processor(ctx, proc);
        pdf_drop_pattern(ctx, pat);
        pdf_drop_obj(ctx, obj);
    }
    fz_catch(ctx) fz_rethrow(ctx);
    return done;
}

/* Interpret one tile in a local cell grid. Map the destination centres
   backwards through the pattern transform and wrap at the step. */
static int tile(fz_context *ctx, fz_device *dev, fz_rect area, fz_rect view, float x, float y, fz_matrix m,
                int id, int doc)
{
    Device *d = (Device *)dev;
    fz_matrix dest = fz_concat(m, d->state.map), inv, local;
    double w = (double)view.x1 - view.x0, h = (double)view.y1 - view.y0;
    if (!(w > 0 && h > 0 && x >= w * .99999 && y >= h * .99999 && isfinite(x) && isfinite(y)) ||
        fz_try_invert_matrix(&inv, dest) || fz_try_invert_matrix(&local, m))
        fail(ctx, d, "overlapping or singular tile");
    push(ctx, d, d->state.clip);
    State *s = &d->state;
    charge(ctx, d, count(d));
    /* A viewport inside the first repeat needs the original projection,
       not a grid scaled to fit the whole (possibly enormous) tile. */
    fz_rect visible = fz_transform_rect(s->clip, inv);
    if (!fz_is_empty_rect(visible) && visible.x0 >= view.x0 && visible.x1 <= view.x1 &&
        visible.y0 >= view.y0 && visible.y1 <= view.y1 && visible.x0 >= area.x0 && visible.x1 <= area.x1 &&
        visible.y0 >= area.y0 && visible.y1 <= area.y1) {
        s->tw = 0;
        return 0;
    }
    s->mask = NULL;
    s->inverse = inv;
    s->area = area;
    s->view = view;
    s->step_x = x;
    s->step_y = y;
    s->tw = (int)fmin(d->frame->w, fmax(1, ceil(w * hypot(dest.a, dest.b))));
    s->th = (int)fmin(d->frame->h, fmax(1, ceil(h * hypot(dest.c, dest.d))));
    s->map = fz_concat(local, fz_translate(-view.x0, -view.y0));
    s->map = fz_concat(s->map, fz_scale(s->tw / w, s->th / h));
    s->clip = (fz_rect){0, 0, s->tw, s->th};
    /* A nonzero MuPDF id identifies reusable pattern content. Only the
       uncomposited, local tile is cached; clip and placement stay per call. */
    s->pattern = id;
    s->document = doc;
    if (id && !(dev->flags & FZ_DEVFLAG_UNCACHEABLE)) {
        for (int i = 0; i < d->cached; i++) {
            Tile *t = &d->tiles[i];
            if (t->id == id && t->doc == doc && t->w == s->tw && t->h == s->th && t->xstep == x &&
                t->ystep == y && !memcmp(&t->view, &view, sizeof view)) {
                s->cells = t->cells;
                return 1;
            }
        }
    } else
        s->pattern = 0;
    s->cells = s->layer = fz_calloc(ctx, count(d), sizeof(Cell));
    if (fz_matrix_expansion(m) < .0001f) {
        fz_matrix normalized = fz_concat(fz_translate(-view.x0, -view.y0), fz_scale(s->tw / w, s->th / h));
        return local_pattern(ctx, d, normalized);
    }
    return 0;
}

static double wrap(double x, double step)
{
    double v = fmod(x, step);
    return v < 0 ? v + step : v;
}

static void finish_tile(fz_context *ctx, fz_device *dev)
{
    Device *d = (Device *)dev;
    if (!d->depth || !d->state.cells)
        fail(ctx, d, "missing tile");
    State *cur = &d->state;
    if (!cur->tw) {
        pop(ctx, dev);
        return;
    }
    size_t n = (size_t)cur->tw * cur->th;
    if (cur->layer && cur->pattern && !(dev->flags & FZ_DEVFLAG_UNCACHEABLE) && d->cached < 128 &&
        n <= 262144 - d->cached_cells) {
        Cell *copy = fz_malloc_no_throw(ctx, n * sizeof(Cell));
        if (copy) {
            for (int y = 0; y < cur->th; y++)
                memcpy(copy + (size_t)y * cur->tw, cur->cells + (size_t)y * d->frame->w,
                       cur->tw * sizeof(Cell));
            d->tiles[d->cached++] = (Tile){cur->pattern, cur->document, cur->tw,     cur->th,
                                           cur->view,    cur->step_x,   cur->step_y, copy};
            d->cached_cells += n;
        }
    }
    State s = d->state;
    d->state = d->stack[--d->depth];
    double w = (double)s.view.x1 - s.view.x0, h = (double)s.view.y1 - s.view.y0;
    fz_rect r = d->state.clip;
    if (!fz_is_empty_rect(r))
        for (int y = (int)r.y0; y < r.y1; y++)
            for (int x = (int)r.x0; x < r.x1; x++) {
                fz_point p = fz_transform_point_xy(x + .5f, y + .5f, s.inverse);
                if (!fz_is_point_inside_rect(p, s.area))
                    continue;
                double u = wrap((double)p.x - s.view.x0, s.step_x) * s.tw / w;
                double v = wrap((double)p.y - s.view.y0, s.step_y) * s.th / h;
                if (!(u >= 0 && v >= 0 && u < s.tw && v < s.th))
                    continue;
                Cell c = s.cells[(size_t)v * (s.layer ? d->frame->w : s.tw) + (size_t)u];
                paint(d, x, y, c.rgb, c.opacity, c.text ? c.ch : 0, c.text);
            }
    release(ctx, &s);
}

void layers(Device *d)
{
    d->base.drop_device = drop;
    d->base.pop_clip = pop;
    d->base.begin_group = group;
    d->base.end_group = finish_group;
    d->base.begin_mask = mask;
    d->base.end_mask = finish_mask;
    d->base.begin_tile = tile;
    d->base.end_tile = finish_tile;
}
