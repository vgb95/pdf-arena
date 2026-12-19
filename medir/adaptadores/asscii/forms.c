#include "ascii.h"
#include <mupdf/pdf.h>
#include <string.h>

/* A Form is a transparent character grid. The run processor's image
   operator supplies the current matrix, mask and blend mode at placement.
   No pixmap is produced, stored or requested. */
typedef struct {
    fz_image base;
    int id, ready, has_text;
    Cell *cells;
} Form;

typedef struct {
    pdf_document *doc;
    fz_cookie *cookie;
    Form *entries[64];
    int used, depth;
    Device *current;
    pdf_obj *resources;
    void (*ordinary)(fz_context *, pdf_processor *, const char *, pdf_obj *);
} Cache;

static void release(fz_context *ctx, fz_image *im) { fz_free(ctx, ((Form *)im)->cells); }
static size_t size_of(fz_context *ctx, fz_image *im)
{
    return sizeof(Form) + (size_t)im->w * im->h * sizeof(Cell);
}
static fz_pixmap *no_pixels(fz_context *ctx, fz_image *im, fz_irect *r, int w, int h, int *l)
{
    fz_throw(ctx, FZ_ERROR_UNSUPPORTED, "character group has no pixmap");
}

int place_form(fz_context *ctx, Device *d, fz_image *im, fz_matrix m, float alpha)
{
    if (im->get_pixmap != no_pixels)
        return 0;
    fz_matrix inv;
    fz_rect r = fz_intersect_rect(d->state.clip, fz_transform_rect(fz_unit_rect, m));
    if (fz_is_empty_rect(r))
        return 1;
    if (fz_try_invert_matrix(&inv, m))
        fail(ctx, d, "singular form");
    for (int y = (int)r.y0; y < r.y1; y++) {
        charge(ctx, d, 4 * (1 + (uint64_t)ceil(r.x1 - r.x0)));
        for (int x = (int)r.x0; x < r.x1; x++) {
            RGB rgb = {{0}};
            float a = 0;
            for (int i = 0; i < 4; i++) {
                fz_point q = fz_transform_point_xy(x + .25f + .5f * (i & 1), y + .25f + .5f * (i >> 1), inv);
                if (!(q.x >= 0 && q.x < 1 && q.y >= 0 && q.y < 1))
                    continue;
                size_t k = (size_t)((double)q.y * im->h) * im->w + (size_t)((double)q.x * im->w);
                Cell c = ((Form *)im)->cells[k];
                a += c.opacity;
                rgb = weighted(rgb, 1, c.rgb, c.opacity);
            }
            if (a > 0)
                paint(d, x, y, scaled(rgb, 1 / a), alpha * a * .25f, 0, 0);
        }
    }
    return 1;
}

/* Restrict reuse to containers that only position and composite objects.
   In particular no inherited font, color, line style or dash may vary.
   MuPDF tokenizes the stream and remains the sole operator interpreter. */
static int composition(fz_context *ctx, pdf_document *doc, pdf_obj *res, pdf_obj *contents)
{
    if (!contents || !pdf_dict_get(ctx, res, PDF_NAME(XObject)))
        return 0;
    pdf_obj *states = pdf_dict_get(ctx, res, PDF_NAME(ExtGState));
    for (int i = 0; i < pdf_dict_len(ctx, states); i++) {
        pdf_obj *gs = pdf_dict_get_val(ctx, states, i);
        for (int j = 0; j < pdf_dict_len(ctx, gs); j++) {
            pdf_obj *k = pdf_dict_get_key(ctx, gs, j);
            if (k != PDF_NAME(Type) && k != PDF_NAME(BM) && k != PDF_NAME(ca) && k != PDF_NAME(CA) &&
                k != PDF_NAME(SMask))
                return 0;
        }
    }
    fz_stream *in = pdf_open_contents_stream(ctx, doc, contents);
    pdf_lexbuf buf;
    int ok = 0;
    fz_var(ok);
    pdf_lexbuf_init(ctx, &buf, PDF_LEXBUF_SMALL);
    fz_try(ctx)
    {
        for (int i = 0; i < 16384; i++) {
            pdf_token t = pdf_lex(ctx, in, &buf);
            if (t == PDF_TOK_EOF) {
                ok = !in->error;
                break;
            }
            if (t == PDF_TOK_NAME || t == PDF_TOK_INT || t == PDF_TOK_REAL)
                continue;
            const char *s = buf.scratch;
            if (t != PDF_TOK_KEYWORD ||
                (strcmp(s, "cm") && strcmp(s, "q") && strcmp(s, "Q") && strcmp(s, "Do") && strcmp(s, "gs")))
                break;
        }
    }
    fz_always(ctx)
    {
        pdf_lexbuf_fin(ctx, &buf);
        fz_drop_stream(ctx, in);
    }
    fz_catch(ctx) fz_rethrow(ctx);
    return ok;
}

static void run(fz_context *, Cache *, Device *, fz_matrix, pdf_obj *, pdf_obj *);

static void ordinary(fz_context *ctx, pdf_processor *proc, const char *name, pdf_obj *obj)
{
    Cache *cache = fz_user_context(ctx);
    void (*saved)(fz_context *, pdf_processor *, const char *, pdf_obj *) = proc->op_Do_form;
    proc->op_Do_form = cache->ordinary;
    fz_try(ctx) cache->ordinary(ctx, proc, name, obj);
    fz_always(ctx) proc->op_Do_form = saved;
    fz_catch(ctx) fz_rethrow(ctx);
}

static void draw_form(fz_context *ctx, pdf_processor *proc, const char *name, pdf_obj *obj)
{
    Cache *cache = fz_user_context(ctx);
    Device *d = cache->current;
    int id = pdf_to_num(ctx, obj);
    Form *form = NULL;
    charge(ctx, d, 1);
    for (int i = 0; i < cache->used; i++)
        if (cache->entries[i]->id == id)
            form = cache->entries[i];
    pdf_obj *res = pdf_xobject_resources(ctx, obj);
    if (!proc->rstack || proc->rstack->next || proc->rstack->resources != cache->resources || !id ||
        !pdf_xobject_transparency(ctx, obj) || !pdf_xobject_isolated(ctx, obj) ||
        pdf_xobject_knockout(ctx, obj) || pdf_dict_get(ctx, obj, PDF_NAME(OC)) ||
        (!form && !composition(ctx, cache->doc, res, obj))) {
        ordinary(ctx, proc, name, obj);
        return;
    }
    fz_rect b = pdf_xobject_bbox(ctx, obj);
    float w = b.x1 - b.x0, h = b.y1 - b.y0;
    if (!(w > 0 && h > 0 && isfinite(w) && isfinite(h)))
        fail(ctx, d, "invalid form bounds");
    if (!form) {
        int cols = d->frame->w, rows = d->frame->h;
        size_t n = (size_t)cols * rows;
        if (cache->depth >= 24 || cache->used >= 64 || n * (cache->used + 1) > 4194304)
            fail(ctx, d, "form cache limit");
        charge(ctx, d, n);
        form = fz_new_derived_image(ctx, cols, rows, 8, fz_device_gray(ctx), 96, 96, 0, 0, NULL, NULL, NULL,
                                    Form, no_pixels, size_of, NULL, release);
        cache->entries[cache->used++] = form;
        form->id = id;
        form->cells = fz_calloc(ctx, n, sizeof(Cell));
        Frame local = {.w = cols, .h = rows, .cells = form->cells};
        Device *child = (Device *)new_ascii(ctx, &local);
        child->doc = d->doc;
        child->work = d->work;
        fz_matrix grid = {cols / w, 0, 0, -rows / h, -b.x0 * cols / w, b.y1 * rows / h};
        fz_try(ctx)
        {
            if (!isfinite(grid.a) || !isfinite(grid.d) || !isfinite(grid.e) || !isfinite(grid.f))
                fail(ctx, d, "invalid form grid");
            run(ctx, cache, child, grid, res, obj);
            fz_close_device(ctx, &child->base);
            d->work = child->work;
            if (child->depth || child->failure)
                fail(ctx, d, "incomplete form");
            form->has_text = child->saw_text;
            form->ready = 1;
        }
        fz_always(ctx) fz_drop_device(ctx, &child->base);
        fz_catch(ctx) fz_rethrow(ctx);
    }
    if (!form->ready)
        fail(ctx, d, "cyclic or incomplete form");
    /* Re-run labels in the original coordinates, including when zoomed. */
    if (form->has_text) {
        d->saw_text = 1;
        ordinary(ctx, proc, name, obj);
        return;
    }
    fz_matrix m = fz_concat(fz_make_matrix(w, 0, 0, h, b.x0, b.y0), pdf_xobject_matrix(ctx, obj));
    proc->op_q(ctx, proc);
    proc->op_cm(ctx, proc, m.a, m.b, m.c, m.d, m.e, m.f);
    proc->op_Do_image(ctx, proc, name, &form->base);
    proc->op_Q(ctx, proc);
}

static void run(fz_context *ctx, Cache *cache, Device *d, fz_matrix m, pdf_obj *res, pdf_obj *contents)
{
    Device *parent = cache->current;
    pdf_obj *prev = cache->resources;
    pdf_processor *proc = pdf_new_run_processor(ctx, cache->doc, &d->base, m, -1, "View", NULL, NULL,
                                                cache->cookie, NULL, NULL);
    cache->current = d;
    cache->resources = res;
    cache->depth++;
    cache->ordinary = proc->op_Do_form;
    proc->op_Do_form = draw_form;
    fz_try(ctx)
    {
        pdf_process_contents(ctx, proc, cache->doc, res, contents, cache->cookie, NULL);
        pdf_close_processor(ctx, proc);
        if (cache->cookie->errors || cache->cookie->incomplete || cache->cookie->abort)
            fail(ctx, d, "incomplete form interpretation");
    }
    fz_always(ctx)
    {
        cache->depth--;
        cache->current = parent;
        cache->resources = prev;
        pdf_drop_processor(ctx, proc);
    }
    fz_catch(ctx) fz_rethrow(ctx);
}

void run_page(fz_context *ctx, fz_page *page, fz_device *dev, fz_matrix m, fz_cookie *cookie)
{
    pdf_page *p = pdf_page_from_fz_page(ctx, page);
    if (!p || !p->transparency || p->annots || p->widgets || page->incomplete ||
        pdf_dict_get_inheritable(ctx, p->obj, PDF_NAME(CropBox)) ||
        !composition(ctx, p->doc, pdf_page_resources(ctx, p), pdf_page_contents(ctx, p))) {
        fz_run_page(ctx, page, dev, m, cookie);
        return;
    }
    fz_rect box;
    fz_matrix page_ctm;
    pdf_page_transform(ctx, p, &box, &page_ctm);
    m = fz_concat(page_ctm, m);
    Cache cache = {.doc = p->doc, .cookie = cookie};
    void *saved = fz_user_context(ctx);
    fz_var(cache);
    fz_set_user_context(ctx, &cache);
    fz_try(ctx)
    {
        fz_begin_group(ctx, dev, fz_transform_rect(box, m), NULL, 1, 0, FZ_BLEND_NORMAL, 1);
        run(ctx, &cache, (Device *)dev, m, pdf_page_resources(ctx, p), pdf_page_contents(ctx, p));
        fz_end_group(ctx, dev);
    }
    fz_always(ctx)
    {
        fz_set_user_context(ctx, saved);
        for (int i = 0; i < cache.used; i++)
            fz_drop_image(ctx, &cache.entries[i]->base);
    }
    fz_catch(ctx) fz_rethrow(ctx);
}
