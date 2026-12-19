#include "ascii.h"
#include <string.h>

void fail(fz_context *ctx, Device *d, const char *reason)
{
    d->failure = reason;
    fz_throw(ctx, FZ_ERROR_ABORT, "%s", reason);
}

void charge(fz_context *ctx, Device *d, uint64_t n)
{
    if (n > 150000000 - d->work)
        fail(ctx, d, "operation budget exceeded");
    d->work += n;
}

void push(fz_context *ctx, Device *d, fz_rect rect)
{
    if (d->depth >= 128)
        fail(ctx, d, "clip/group nesting limit");
    d->stack[d->depth++] = d->state;
    d->state.owned_mask = NULL;
    d->state.layer = NULL;
    d->state.clip = fz_intersect_rect(d->state.clip, rect);
}

RGB pigment(fz_context *ctx, fz_colorspace *cs, const float *color, fz_color_params params)
{
    RGB rgb;
    fz_convert_color(ctx, cs, color, fz_device_rgb(ctx), rgb.v, NULL, params);
    return rgb;
}

void paint(Device *d, int x, int y, RGB rgb, float alpha, char mark, int text)
{
    fz_rect r = d->state.clip;
    if (alpha <= 0 || x < 0 || y < 0 || x >= d->frame->w || y >= d->frame->h || x + .5 < r.x0 ||
        x + .5 >= r.x1 || y + .5 < r.y0 || y + .5 >= r.y1)
        return;
    size_t index = (size_t)y * d->frame->w + x;
    if (d->state.mask)
        alpha *= d->state.mask[index];
    if (!(alpha > 0))
        return;
    alpha = fminf(1, alpha);
    Cell *c = &d->state.cells[index];
    RGB old = c->rgb;
    float opacity = c->opacity;
    c->opacity += (1 - opacity) * alpha;
    float weight = alpha / c->opacity;
    c->rgb = weighted(old, 1 - weight, rgb, weight);
    if (text && !c->text && opacity >= .99f) {
        float difference = 0;
        for (int k = 0; k < 3; k++)
            difference = fmaxf(difference, fabsf(old.v[k] - rgb.v[k]));
        if (alpha * difference < .05f)
            return;
    }
    if (text && c->text) {
        mark = '?';
        text = 2;
    }
    if (!text && mark && !c->text && c->ch && strchr("-|/\\+", c->ch) && c->ch != mark)
        mark = '+';
    int drawn_mark = mark && alpha >= .1f && (text || luminance(rgb) < .92f);
    if (drawn_mark) {
        if (!c->text)
            for (int k = 0; k < 3; k++)
                c->bg[k] = channel(old.v[k] * opacity + 1 - opacity);
        c->ch = mark;
    } else if (alpha >= .5f || !c->text)
        /* Ascending ink counts in font.h, with '+' at half intensity. */
        c->ch = " .,:;=^(+txo$*X&@"[(int)(16 * fminf(1, fmaxf(0, 1 - luminance(c->rgb))) + .5f)];
    else
        return;
    c->stroke = !text && drawn_mark;
    c->text = text;
}

char transliterate(int u)
{
    if (u >= 32 && u <= 126)
        return (char)u;
    if (u >= 192 && u <= 255)
        return "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTs"
               "aaaaaaaceeeeiiiidnooooo/ouuuuyty"[u - 192];
    if (u >= 0x2010 && u <= 0x2015)
        return '-';
    if (u >= 0x2018 && u <= 0x201b)
        return '\'';
    if (u >= 0x201c && u <= 0x201f)
        return '"';
    return u == 160 ? ' ' : '?';
}

static fz_point origin(const fz_text_span *s, int i, fz_matrix m)
{
    return fz_transform_point_xy(s->items[i].x + .35f * s->trm.c, s->items[i].y + .35f * s->trm.d, m);
}

static void letters(fz_context *ctx, fz_device *dev, const fz_text *text, fz_matrix m, fz_colorspace *cs,
                    const float *color, float alpha, fz_color_params params)
{
    Device *d = (Device *)dev;
    m = fz_concat(m, d->state.map);
    if (fz_is_empty_rect(d->state.clip))
        return;
    d->saw_text = 1;
    RGB ink = pigment(ctx, cs, color, params);
    for (fz_text_span *s = text->head; s; s = s->next) {
        charge(ctx, d, s->len);
        float em = fz_matrix_expansion(fz_concat(s->trm, m));
        for (int i = 0; i < s->len; i++) {
            char c = transliterate(s->items[i].ucs);
            fz_point p = origin(s, i, m);
            if (c == ' ' || !(p.x >= 0 && p.y >= 0 && p.x < d->frame->w && p.y < d->frame->h))
                continue;
            int x = (int)(p.x + .0001), y = (int)(p.y + .0001);
            /* Several microscopic glyphs in one cell form a patch of ink.
               Keep isolated characters and ordinary collisions in layout mode. */
            int n = 1;
            while (em < .12f && i + 1 < s->len) {
                fz_point q = origin(s, i + 1, m);
                if (floor(q.x + .0001) != x || floor(q.y + .0001) != y)
                    break;
                n += transliterate(s->items[++i].ucs) != ' ';
            }
            if (n > 1)
                paint(d, x, y, ink, alpha * fminf(1, .2f * n * em * em), 0, 0);
            else
                paint(d, x, y, ink, alpha, c, 1);
        }
    }
}

static void outline(fz_context *ctx, fz_device *dev, const fz_text *text, const fz_stroke_state *st,
                    fz_matrix m, fz_colorspace *cs, const float *color, float alpha, fz_color_params params)
{
    letters(ctx, dev, text, m, cs, color, alpha, params);
}

#define REJECT(name, ...)                                                                                    \
    static void name(fz_context *ctx, fz_device *dev, __VA_ARGS__)                                           \
    {                                                                                                        \
        fail(ctx, (Device *)dev, "unsupported: " #name);                                                     \
    }
REJECT(clip_text, const fz_text *t, fz_matrix m, fz_rect r)
REJECT(clip_stroke_text, const fz_text *t, const fz_stroke_state *s, fz_matrix m, fz_rect r)
REJECT(clip_stroke_path, const fz_path *t, const fz_stroke_state *s, fz_matrix m, fz_rect r)
REJECT(clip_image_mask, fz_image *i, fz_matrix m, fz_rect r)

fz_device *new_ascii(fz_context *ctx, Frame *f)
{
    Device *d = fz_new_derived_device(ctx, Device);
    d->frame = f;
    d->state = (State){.clip = {0, 0, f->w, f->h}, .cells = f->cells, .map = fz_identity};
    d->base.fill_text = letters;
    d->base.stroke_text = outline;
    layers(d);
    shading(d);
    d->base.clip_text = clip_text;
    d->base.clip_stroke_text = clip_stroke_text;
    d->base.clip_stroke_path = clip_stroke_path;
    d->base.clip_image_mask = clip_image_mask;
    geometry(d);
    images(d);
    return &d->base;
}

void render(fz_context *ctx, fz_document *doc, Frame *f, int page, int cols, int rows, double zoom, double dx,
            double dy)
{
    fz_page *p = NULL;
    fz_device *dev = NULL;
    fz_cookie cookie = {0};
    fz_var(p);
    fz_var(dev);
    fz_try(ctx)
    {
        p = load_page(ctx, doc, page - 1);
        prepare_images(ctx, p);
        fz_rect r = fz_bound_page(ctx, p);
        f->width = (double)r.x1 - r.x0;
        f->height = (double)r.y1 - r.y0;
        if (!(f->width > 0 && f->width <= 1e15 && f->height > 0 && f->height <= 1e15))
            fz_throw(ctx, FZ_ERROR_LIMIT, "invalid page dimensions");
        double s = fmin(cols / f->width, 2. * rows / f->height);
        if (!isfinite(s) || s * zoom > 1e12 || cols < 1 || rows < 1 || cols > 4096 || rows > 4096)
            fz_throw(ctx, FZ_ERROR_LIMIT, "invalid scale or grid");
        f->w = (int)fmax(1, round(f->width * s));
        f->h = (int)fmax(1, round(f->height * s / 2));
        size_t n = (size_t)f->w * f->h;
        if (n > 1048576)
            fz_throw(ctx, FZ_ERROR_LIMIT, "grid too large");
        f->cells = fz_calloc(ctx, n, sizeof(Cell));
        for (size_t i = 0; i < n; i++)
            f->cells[i] = (Cell){.ch = ' ', .rgb = {{1,1,1}}, .opacity = 1};
        dev = new_ascii(ctx, f);
        ((Device *)dev)->doc = doc;
        s *= zoom;
        fz_matrix m = {s, 0, 0, s / 2, -r.x0 * s - dx, -r.y0 * s / 2 - dy};
        run_page(ctx, p, dev, m, &cookie);
        fz_close_device(ctx, dev);
        Device *d = (Device *)dev;
        if (d->failure || cookie.errors || cookie.incomplete || cookie.abort || d->depth)
            fz_throw(ctx, FZ_ERROR_FORMAT, "%s", d->failure ? d->failure : "incomplete page");
        finish_colors(f);
    }
    fz_always(ctx)
    {
        fz_drop_device(ctx, dev);
        fz_drop_page(ctx, p);
    }
    fz_catch(ctx) fz_rethrow(ctx);
}
