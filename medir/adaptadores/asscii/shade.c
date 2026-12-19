#include "ascii.h"

typedef struct {
    RGB rgb;
    float alpha;
} ShadeSample;

typedef struct {
    Device *d;
    fz_shade *shade;
    fz_color_params params;
    RGB table[256];
    float alpha[256];
    fz_rect clip;
    ShadeSample *samples;
} Mesh;

static void vertex(fz_context *ctx, void *arg, fz_vertex *v, const float *c)
{
    Mesh *mesh = arg;
    fz_shade *s = mesh->shade;
    if (!s->function_stride) {
        RGB rgb = pigment(ctx, s->colorspace, c, mesh->params);
        for (int k = 0; k < 3; k++)
            v->c[k] = rgb.v[k];
    } else if (s->type >= FZ_MESH_TYPE4) {
        float lo = s->u.m.c0[0], hi = s->u.m.c1[0];
        if (lo == hi)
            fail(ctx, mesh->d, "degenerate mesh domain");
        v->c[0] = (c[0] - lo) / (hi - lo);
    } else
        v->c[0] = c[0];
}

static void triangle(fz_context *ctx, void *arg, fz_vertex *a, fz_vertex *b, fz_vertex *c)
{
    Mesh *mesh = arg;
    Device *d = mesh->d;
    charge(ctx, d, 1);
    double ax = a->p.x, ay = a->p.y, bx = b->p.x - ax, by = b->p.y - ay, cx = c->p.x - ax, cy = c->p.y - ay;
    double det = bx * cy - by * cx;
    if (!isfinite(det))
        fail(ctx, d, "non-finite mesh");
    if (!det)
        return;
    fz_rect r = mesh->clip;
    int probes = mesh->shade->type >= FZ_MESH_TYPE4 ? 4 : 1;
    double margin = probes == 4 ? .25 : .5;
    double x0 = ceil(fmax(r.x0, fmin(ax, fmin(b->p.x, c->p.x))) - (1 - margin));
    double y0 = ceil(fmax(r.y0, fmin(ay, fmin(b->p.y, c->p.y))) - (1 - margin));
    double x1 = fmin(r.x1, fmax(ax, fmax(b->p.x, c->p.x))) - margin;
    double y1 = fmin(r.y1, fmax(ay, fmax(b->p.y, c->p.y))) - margin;
    if (x0 > x1 || y0 > y1)
        return;
    charge(ctx, d, (uint64_t)(x1 - x0 + 1) * (uint64_t)(y1 - y0 + 1) * probes);
    for (int y = (int)y0; y <= y1; y++)
        for (int x = (int)x0; x <= x1; x++) {
            ShadeSample *cell = mesh->samples + ((size_t)y * d->frame->w + x) * probes;
            for (int j = 0; j < probes; j++) {
                double u = x + margin + .5 * (j & 1) - ax, v = y + margin + .5 * (j >> 1) - ay;
                double s = (u * cy - v * cx) / det, t = (v * bx - u * by) / det;
                if (s < -1e-8 || t < -1e-8 || s + t > 1.00000001)
                    continue;
                float alpha = 1;
                RGB rgb;
                if (mesh->shade->function_stride) {
                    float f = (1 - s - t) * a->c[0] + s * b->c[0] + t * c->c[0];
                    int k = (int)(255 * fminf(1, fmaxf(0, f)) + .5f);
                    rgb = mesh->table[k];
                    alpha = mesh->alpha[k];
                } else
                    for (int k = 0; k < 3; k++)
                        rgb.v[k] = (1 - s - t) * a->c[k] + s * b->c[k] + t * c->c[k];
                /* Later triangles cover earlier folds at this sample. */
                cell[j] = (ShadeSample){rgb, alpha};
            }
        }
}

/* A type 1 shade already contains a regular grid sampled by MuPDF.
   Locate the single triangle under each cell centre instead of walking
   every triangle, using the same split as paint_quad in MuPDF 1.28. */
static void function_shade(fz_context *ctx, Device *d, fz_shade *s, fz_matrix m, fz_rect r, float alpha,
                           fz_color_params params)
{
    int nx = s->u.f.xdivs, ny = s->u.f.ydivs, n = fz_colorspace_n(ctx, s->colorspace);
    float *lo = s->u.f.domain[0], *hi = s->u.f.domain[1];
    fz_matrix inverse;
    if (nx <= 0 || ny <= 0 || !s->u.f.fn_vals || n < 1 || !(hi[0] > lo[0] && hi[1] > lo[1]) ||
        fz_try_invert_matrix(&inverse, fz_concat(s->u.f.matrix, fz_concat(s->matrix, m))))
        fail(ctx, d, "invalid function shade");
    size_t stride = ((size_t)nx + 1) * n;
    for (int y = (int)r.y0; y + .5 <= r.y1; y++) {
        charge(ctx, d, 1 + (uint64_t)ceil(r.x1 - r.x0));
        for (int x = (int)r.x0; x + .5 <= r.x1; x++) {
            if (x + .5 < r.x0 || y + .5 < r.y0)
                continue;
            fz_point p = fz_transform_point_xy(x + .5f, y + .5f, inverse);
            double u = ((double)p.x - lo[0]) * nx / (hi[0] - lo[0]);
            double v = ((double)p.y - lo[1]) * ny / (hi[1] - lo[1]);
            if (!(u >= 0 && u <= nx && v >= 0 && v <= ny))
                continue;
            int i = u == nx ? nx - 1 : (int)u, j = v == ny ? ny - 1 : (int)v;
            const float *c = s->u.f.fn_vals + (size_t)j * stride + (size_t)i * n;
            u -= i;
            v -= j;
            RGB b = pigment(ctx, s->colorspace, c + n, params);
            RGB e = pigment(ctx, s->colorspace, c + stride, params);
            int upper = u + v > 1;
            RGB corner = pigment(ctx, s->colorspace, upper ? c + stride + n : c, params);
            RGB edge = weighted(b, upper ? 1 - v : u, e, upper ? 1 - u : v);
            RGB ink = weighted(edge, 1, corner, fabs(1 - u - v));
            paint(d, x, y, ink, alpha, 0, 0);
        }
    }
}

static void shade(fz_context *ctx, fz_device *dev, fz_shade *s, fz_matrix m, float alpha,
                  fz_color_params params)
{
    Device *d = (Device *)dev;
    m = fz_concat(m, d->state.map);
    fz_rect r = fz_intersect_rect(d->state.clip, fz_bound_shade(ctx, s, m));
    if (fz_is_empty_rect(r))
        return;
    if (s->type == FZ_FUNCTION_BASED) {
        function_shade(ctx, d, s, m, r, alpha, params);
        return;
    }
    Mesh mesh = {.d = d, .shade = s, .params = params, .clip = r};
    if (s->function_stride) {
        int n = fz_colorspace_n(ctx, s->colorspace);
        if (s->function_stride < n + 1)
            fail(ctx, d, "invalid shade table");
        for (int k = 0; k < 256; k++) {
            const float *c = s->function + (size_t)k * s->function_stride;
            mesh.table[k] = pigment(ctx, s->colorspace, c, params);
            mesh.alpha[k] = c[n];
        }
    }
    size_t cells = (size_t)d->frame->w * d->frame->h;
    charge(ctx, d, cells);
    int probes = s->type >= FZ_MESH_TYPE4 ? 4 : 1;
    ShadeSample *samples = fz_calloc(ctx, cells, probes * sizeof(ShadeSample));
    mesh.samples = samples;
    fz_try(ctx)
    {
        fz_process_shade(ctx, s, fz_concat(s->matrix, m), r, vertex, triangle, &mesh);
        for (size_t k = 0; k < cells; k++) {
            RGB sum = {{0}};
            float weight = 0;
            for (int j = 0; j < probes; j++) {
                ShadeSample a = samples[k * probes + j];
                sum = weighted(sum, 1, a.rgb, a.alpha);
                weight += a.alpha;
            }
            if (weight > 0)
                paint(d, k % d->frame->w, k / d->frame->w, scaled(sum, 1 / weight),
                      alpha * weight / probes, 0, 0);
        }
    }
    fz_always(ctx) fz_free(ctx, samples);
    fz_catch(ctx) fz_rethrow(ctx);
}

void shading(Device *d) { d->base.fill_shade = shade; }
