#include "ascii.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    double x, y;
} Point;
typedef struct {
    double x;
    int winding;
} Hit;
enum { SCANS = 8 };
typedef struct {
    Hit *hits;
    size_t len, cap;
} Bucket;
typedef struct {
    Device *d;
    fz_matrix m;
    Point start, last;
    int open, stroke;
    double radius;
    RGB ink;
    float alpha;
    Bucket rows[SCANS];
    double scan;
    int scans;
    const fz_stroke_state *dash;
    fz_matrix inverse;
    double period, duty, position;
} Walker;

static double dash_factor(Walker *w, double pos, double scale)
{
    if (w->period * scale < 1)
        return w->duty;
    const fz_stroke_state *s = w->dash;
    double p = fmod(pos + s->dash_phase, w->period);
    if (p < 0)
        p += w->period;
    int n = s->dash_len;
    for (int i = 0; i < n * (1 + n % 2); i++) {
        p -= s->dash_list[i % n];
        if (p < 0)
            return !(i % 2);
    }
    return 0;
}

static Point transform(fz_context *ctx, Walker *w, float x, float y)
{
    fz_point p = fz_transform_point_xy(x, y, w->m);
    if (!isfinite(p.x) || !isfinite(p.y))
        fail(ctx, w->d, "non-finite path");
    return (Point){p.x, p.y};
}

static void segment(fz_context *ctx, Walker *w, Point b)
{
    Point a = w->last;
    w->last = b;
    Device *d = w->d;
    charge(ctx, d, 1);
    double dx = b.x - a.x, dy = b.y - a.y;
    if (!w->stroke) {
        double low = fmin(a.y, b.y), high = fmax(a.y, b.y);
        if (high <= w->scan || low > w->scan + .5 * (w->scans - 1) || !dy)
            return;
        int first = (int)ceil(fmax(0, 2 * (low - w->scan)));
        for (int i = first; i < w->scans && w->scan + .5 * i < high; ++i) {
            Bucket *row = &w->rows[i];
            if (row->len == row->cap) {
                if (row->cap >= 524288)
                    fail(ctx, d, "too many scanline intersections");
                row->cap = row->cap ? row->cap * 2 : 16;
                row->hits = fz_realloc_array(ctx, row->hits, row->cap, Hit);
            }
            row->hits[row->len++] = (Hit){a.x + (w->scan + .5 * i - a.y) * dx / dy, dy > 0 ? 1 : -1};
        }
        return;
    }
    double radius = w->radius, len2 = dx * dx + dy * dy;
    if (!len2)
        return;
    double origin = w->position, length = 0, scale = 1;
    /* A minimum-width stroke for each subcell edge would turn a dense
       drawing into a solid rectangle. Integrate its projected area. */
    if (!w->dash && len2 < 1 && radius > 0 && radius < .05) {
        double x = a.x + dx * .5, y = a.y + dy * .5;
        if (x >= 0 && x < d->frame->w && y >= 0 && y < d->frame->h)
            paint(d, (int)x, (int)y, w->ink, w->alpha * 2 * radius * sqrt(len2), 0, 0);
        return;
    }
    if (radius == 0 || radius >= .05)
        radius = fmax(.32, radius);
    if (w->dash) {
        fz_matrix inv = w->inverse;
        length = hypot(dx * inv.a + dy * inv.c, dx * inv.b + dy * inv.d);
        if (!(length > 0 && isfinite(length)))
            fail(ctx, d, "invalid dash transform");
        scale = sqrt(len2) / length;
        w->position += length;
        double determinant = fabs((double)w->m.a * w->m.d - (double)w->m.b * w->m.c);
        if (w->dash->linewidth > 0)
            radius = .5 * w->dash->linewidth * determinant / scale;
    }
    /* A terminal row is twice as tall as a column. */
    char mark = fabs(dy) * 5 < fabs(dx) ? '-' : fabs(dx) * 1.25 < fabs(dy) ? '|' : dx * dy > 0 ? '\\' : '/';
    fz_rect clip = d->state.clip;
    double x0 = fmax(clip.x0, fmin(a.x, b.x) - radius - .5);
    double x1 = fmin(clip.x1, fmax(a.x, b.x) + radius + .5);
    double y0 = fmax(clip.y0, fmin(a.y, b.y) - radius - .5);
    double y1 = fmin(clip.y1, fmax(a.y, b.y) + radius + .5);
    if (x1 <= x0 || y1 <= y0)
        return;
    double extent = dy ? (radius + .5) * sqrt(len2) / fabs(dy) : 0;
    for (int y = (int)y0; y < y1; y++) {
        double left = x0, right = x1;
        if (dy && extent < x1 - x0 && fabs(a.x) < 1e12 && fabs(a.y) < 1e12) {
            double center = a.x + (y + .5 - a.y) * dx / dy;
            left = fmax(left, center - extent);
            right = fmin(right, center + extent);
            if (left >= right)
                continue;
        }
        charge(ctx, d, (uint64_t)ceil(right - left) + 1);
        for (int x = (int)left; x < right; x++) {
            double u = x + .5 - a.x, v = y + .5 - a.y;
            double t = fmax(0, fmin(1, (u * dx + v * dy) / len2));
            double ex = u - t * dx, ey = v - t * dy;
            double distance = sqrt(ex * ex + ey * ey);
            double coverage = fmin(fmin(1, 2 * radius), radius + .5 - distance);
            char glyph = radius >= 1 && distance > .55 ? 0 : mark;
            if (w->dash && coverage > 0) {
                coverage *= dash_factor(w, origin + t * length, scale);
                if (w->period * scale < 1)
                    glyph = 0;
            }
            if (coverage > 0)
                paint(d, x, y, w->ink, w->alpha * coverage, glyph, 0);
        }
    }
}

static void close_path(fz_context *ctx, void *arg)
{
    Walker *w = arg;
    if (w->open)
        segment(ctx, w, w->start);
    w->open = 0;
}

static void move(fz_context *ctx, void *arg, float x, float y)
{
    Walker *w = arg;
    if (!w->stroke)
        close_path(ctx, w);
    w->start = w->last = transform(ctx, w, x, y);
    w->position = 0;
    w->open = 1;
}

static void line(fz_context *ctx, void *arg, float x, float y)
{
    Walker *w = arg;
    w->open = 1;
    segment(ctx, w, transform(ctx, w, x, y));
}

static Point mid(Point a, Point b) { return (Point){(a.x + b.x) / 2, (a.y + b.y) / 2}; }

static void cubic(fz_context *ctx, Walker *w, Point a, Point b, Point c, Point e, int depth)
{
    if (!w->stroke) {
        /* The curve stays inside the convex hull of its controls. */
        double end = w->scan + .5 * (w->scans - 1);
        if ((a.y <= w->scan && b.y <= w->scan && c.y <= w->scan && e.y <= w->scan) ||
            (a.y > end && b.y > end && c.y > end && e.y > end)) {
            w->last = e;
            return;
        }
    }
    if (!w->dash && fabs(a.x - e.x) < .2 && fabs(a.y - e.y) < .2 && fabs(a.x - b.x) < .2 &&
        fabs(a.y - b.y) < .2 && fabs(a.x - c.x) < .2 && fabs(a.y - c.y) < .2) {
        segment(ctx, w, e);
        return;
    }
    if (depth == 12 || (hypot(a.x - 2 * b.x + c.x, a.y - 2 * b.y + c.y) < .25 &&
                        hypot(b.x - 2 * c.x + e.x, b.y - 2 * c.y + e.y) < .25)) {
        segment(ctx, w, e);
        return;
    }
    Point ab = mid(a, b), bc = mid(b, c), ce = mid(c, e);
    Point l = mid(ab, bc), r = mid(bc, ce), m = mid(l, r);
    cubic(ctx, w, a, ab, l, m, depth + 1);
    cubic(ctx, w, m, r, ce, e, depth + 1);
}

static void curve(fz_context *ctx, void *arg, float x, float y, float u, float v, float i, float j)
{
    Walker *w = arg;
    w->open = 1;
    cubic(ctx, w, w->last, transform(ctx, w, x, y), transform(ctx, w, u, v), transform(ctx, w, i, j), 0);
}

static const fz_path_walker callbacks = {
    .moveto = move, .lineto = line, .curveto = curve, .closepath = close_path};

static int compare(const void *a, const void *b)
{
    double x = ((const Hit *)a)->x, y = ((const Hit *)b)->x;
    return (x > y) - (x < y);
}

static void scanline(fz_context *ctx, Device *d, Bucket *w, int odd, float *row, double weight)
{
    if (w->len < 2)
        return;
    qsort(w->hits, w->len, sizeof(Hit), compare);
    int winding = 0;
    for (size_t i = 1; i < w->len; i++) {
        winding += w->hits[i - 1].winding;
        if (!(odd ? winding % 2 : winding))
            continue;
        double l = fmax(0, w->hits[i - 1].x), r = fmin(d->frame->w, w->hits[i].x);
        if (l >= r)
            continue;
        charge(ctx, d, (uint64_t)ceil(r - l) + 1);
        for (int x = (int)l; x < r; x++)
            row[x] += weight * (fmin(x + 1, r) - fmax(x, l));
    }
}

static void coverage(fz_context *ctx, Device *d, const fz_path *path, int odd, fz_matrix m, RGB ink,
                     float alpha, float *mask)
{
    charge(ctx, d, 1);
    fz_rect r = fz_intersect_rect(d->state.clip, fz_bound_path(ctx, path, NULL, m));
    if (fz_is_empty_rect(r))
        return;
    float row[4096];
    Walker w = {.d = d, .m = m};
    fz_var(w);
    fz_try(ctx)
    {
        int x0 = (int)r.x0, x1 = (int)ceil(r.x1);
        /* A thin fill can fall entirely between the two standard sweeps. */
        int thin = r.y1 - r.y0 < .5 && (int)r.y0 + 1 >= r.y1;
        for (int base = (int)r.y0; base < r.y1; base += SCANS / 2) {
            w.scan = base + .25;
            w.scans = (int)fmin(SCANS, 2 * (ceil(r.y1) - base));
            if (thin) {
                w.scan = ((double)r.y0 + r.y1) / 2;
                w.scans = 1;
            }
            for (int i = 0; i < w.scans; i++)
                w.rows[i].len = 0;
            fz_walk_path(ctx, path, &callbacks, &w);
            close_path(ctx, &w);
            for (int i = 0; i < w.scans; i += 2) {
                int y = base + i / 2;
                charge(ctx, d, x1 - x0);
                memset(row, 0, d->frame->w * sizeof(float));
                scanline(ctx, d, &w.rows[i], odd, row, thin ? r.y1 - r.y0 : .5);
                if (!thin)
                    scanline(ctx, d, &w.rows[i + 1], odd, row, .5);
                for (int x = x0; x < x1; x++) {
                    if (mask) {
                        size_t k = (size_t)y * d->frame->w + x;
                        float *parent = d->stack[d->depth - 1].mask;
                        mask[k] = row[x] * (parent ? parent[k] : 1);
                    } else if (row[x] > 0)
                        paint(d, x, y, ink, alpha * row[x], 0, 0);
                }
            }
        }
    }
    fz_always(ctx)
    {
        for (int i = 0; i < SCANS; i++)
            fz_free(ctx, w.rows[i].hits);
    }
    fz_catch(ctx) fz_rethrow(ctx);
}

static void fill(fz_context *ctx, fz_device *dev, const fz_path *path, int odd, fz_matrix m,
                 fz_colorspace *cs, const float *color, float alpha, fz_color_params params)
{
    Device *d = (Device *)dev;
    coverage(ctx, d, path, odd, fz_concat(m, d->state.map), pigment(ctx, cs, color, params), alpha, NULL);
}

static void stroke(fz_context *ctx, fz_device *dev, const fz_path *path, const fz_stroke_state *st,
                   fz_matrix m, fz_colorspace *cs, const float *color, float alpha, fz_color_params params)
{
    Device *d = (Device *)dev;
    charge(ctx, d, 1);
    m = fz_concat(m, d->state.map);
    if (fz_is_empty_rect(d->state.clip))
        return;
    fz_rect bounds = fz_bound_path(ctx, path, st, m);
    if (fz_is_empty_rect(fz_intersect_rect(d->state.clip, fz_expand_rect(bounds, 1))))
        return;
    Walker w = {.d = d,
                .m = m,
                .stroke = 1,
                .alpha = alpha,
                .ink = pigment(ctx, cs, color, params),
                .radius = .5 * st->linewidth * fz_matrix_expansion(m)};
    if (st->dash_len) {
        if (st->dash_len > 512 || fz_try_invert_matrix(&w.inverse, m))
            fail(ctx, d, "invalid or excessive dash pattern");
        w.dash = st;
        for (int i = 0; i < st->dash_len; i++) {
            if (st->dash_list[i] < 0)
                fail(ctx, d, "negative dash");
            w.period += st->dash_list[i];
            if (!(i % 2))
                w.duty += st->dash_list[i];
        }
        if (!(w.period > 0 && isfinite(w.period)))
            fail(ctx, d, "invalid dash period");
        w.duty /= w.period;
        if (st->dash_len % 2) {
            w.duty = .5;
            w.period *= 2;
        }
    }
    fz_walk_path(ctx, path, &callbacks, &w);
}

static void clip(fz_context *ctx, fz_device *dev, const fz_path *path, int odd, fz_matrix m, fz_rect scissor)
{
    Device *d = (Device *)dev;
    m = fz_concat(m, d->state.map);
    fz_rect r = fz_bound_path(ctx, path, NULL, m);
    if (!fz_is_infinite_rect(scissor))
        r = fz_intersect_rect(r, fz_transform_rect(scissor, d->state.map));
    push(ctx, d, r);
    if (!fz_is_empty_rect(d->state.clip))
        coverage(ctx, d, path, odd, m, (RGB){{0}}, 0, clip_mask(ctx, d));
}

void geometry(Device *d)
{
    d->base.fill_path = fill;
    d->base.stroke_path = stroke;
    d->base.clip_path = clip;
}
